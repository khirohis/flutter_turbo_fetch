#include "winhttp_helpers.h"

#include <cctype>
#include <charconv>
#include <climits>

namespace flutter_turbo_fetch {

namespace {

bool IsAsciiSpace(wchar_t wc) {
  return wc <= 0x7F && std::isspace(static_cast<unsigned char>(wc)) != 0;
}

bool IsAsciiDigit(char ch) { return ch >= '0' && ch <= '9'; }

bool IsAsciiHexDigit(char ch) {
  return IsAsciiDigit(ch) || (ch >= 'a' && ch <= 'f') ||
         (ch >= 'A' && ch <= 'F');
}

char ToUpperAscii(char ch) {
  return (ch >= 'a' && ch <= 'z') ? static_cast<char>(ch - ('a' - 'A')) : ch;
}

std::wstring_view TrimAsciiWideView(std::wstring_view s) {
  size_t first = 0;
  while (first < s.size() && IsAsciiSpace(s[first])) {
    ++first;
  }
  size_t last = s.size();
  while (last > first && IsAsciiSpace(s[last - 1])) {
    --last;
  }
  return s.substr(first, last - first);
}

// RFC 9110 tchar: visible ASCII (0x21..0x7E) excluding delimiters.
bool IsValidTchar(unsigned char c) {
  constexpr std::string_view kDelimiters = "()<>@,;:\\\"/[]?={}";
  return c > 0x20 && c < 0x7F &&
         kDelimiters.find(static_cast<char>(c)) == std::string_view::npos;
}

bool IsValidHttpToken(std::string_view token) {
  if (token.empty()) {
    return false;
  }
  for (unsigned char c : token) {
    if (!IsValidTchar(c)) {
      return false;
    }
  }
  return true;
}

// Header values allow printable ASCII (0x20..0x7E) and HTAB (0x09) only.
bool IsValidHeaderValue(std::string_view value) {
  for (unsigned char c : value) {
    if (c != 0x09 && (c < 0x20 || c > 0x7E)) {
      return false;
    }
  }
  return true;
}

void AssignLowerAsciiFromWide(std::wstring_view src, std::string* dst) {
  dst->clear();
  dst->reserve(src.size());
  bool is_ascii = true;
  for (wchar_t wc : src) {
    if (wc == L'\0') {
      continue;
    }
    const uint16_t code = static_cast<uint16_t>(wc);
    if (code >= 0x80) {
      is_ascii = false;
      break;
    }
    const char ch = (code >= 'A' && code <= 'Z')
                        ? static_cast<char>(code + ('a' - 'A'))
                        : static_cast<char>(code);
    dst->push_back(ch);
  }
  if (!is_ascii) {
    *dst = WideToUtf8(src);
    for (char& ch : *dst) {
      const unsigned char c = static_cast<unsigned char>(ch);
      if (c >= 'A' && c <= 'Z') {
        ch = static_cast<char>(c + ('a' - 'A'));
      }
    }
  }
}

bool IsStrictDecimalIpv4(std::string_view host) {
  int octets = 0;
  size_t pos = 0;
  while (pos < host.size()) {
    size_t dot = host.find('.', pos);
    const size_t end = (dot == std::string_view::npos) ? host.size() : dot;
    const std::string_view label = host.substr(pos, end - pos);
    if (label.empty() || label.size() > 3) {
      return false;
    }
    if (label.size() > 1 && label[0] == '0') {
      return false;
    }
    int value = 0;
    for (char ch : label) {
      if (!IsAsciiDigit(ch)) {
        return false;
      }
      value = value * 10 + (ch - '0');
    }
    if (value > 255) {
      return false;
    }
    ++octets;
    if (dot == std::string_view::npos) {
      break;
    }
    pos = dot + 1;
    if (pos == host.size()) {
      return false;  // Trailing dot is not a canonical dotted-quad IPv4.
    }
  }
  return octets == 4;
}

bool IsNumericIpv4Label(std::string_view label) {
  if (label.empty()) {
    return false;
  }
  if (label.size() >= 2 && label[0] == '0' &&
      (label[1] == 'x' || label[1] == 'X')) {
    if (label.size() == 2) {
      return false;
    }
    for (size_t i = 2; i < label.size(); ++i) {
      if (!IsAsciiHexDigit(label[i])) {
        return false;
      }
    }
    return true;
  }
  for (char ch : label) {
    if (!IsAsciiDigit(ch)) {
      return false;
    }
  }
  return true;
}

// Detects hosts whose last non-empty label is numeric (decimal/octal/hex),
// which URL parsers treat as IPv4 addresses (including 127.1, 0177.0.0.1,
// 0x7f.0.0.1, single integer, 999.999.999.999).
bool LooksLikeIpv4Host(std::string_view host) {
  std::string_view trimmed = host;
  if (!trimmed.empty() && trimmed.back() == '.') {
    trimmed.remove_suffix(1);
  }
  if (trimmed.empty()) {
    return false;
  }
  const size_t last_dot = trimmed.rfind('.');
  const std::string_view last_label =
      (last_dot == std::string_view::npos) ? trimmed
                                           : trimmed.substr(last_dot + 1);
  return IsNumericIpv4Label(last_label);
}

bool IsValidIpv6Literal(std::string_view inner) {
  if (inner.empty()) {
    return false;
  }

  // Optional RFC 6874 zone ID (%25<zone>).
  const size_t pct = inner.find('%');
  std::string_view addr = inner;
  if (pct != std::string_view::npos) {
    if (pct + 3 >= inner.size() || inner[pct + 1] != '2' ||
        inner[pct + 2] != '5') {
      return false;
    }
    const std::string_view zone = inner.substr(pct + 3);
    if (zone.empty()) {
      return false;
    }
    for (unsigned char c : zone) {
      if (c <= 0x20 || c >= 0x7F || c == '[' || c == ']') {
        return false;
      }
    }
    addr = inner.substr(0, pct);
    if (addr.empty()) {
      return false;
    }
  }

  bool seen_double_colon = false;
  int groups = 0;
  size_t pos = 0;

  if (addr.size() >= 2 && addr[0] == ':' && addr[1] == ':') {
    seen_double_colon = true;
    pos = 2;
    if (pos == addr.size()) {
      return true;  // "::"
    }
  } else if (addr[0] == ':') {
    return false;  // Single leading ':' is invalid.
  }

  while (pos < addr.size()) {
    size_t colon = addr.find(':', pos);
    const std::string_view token =
        (colon == std::string_view::npos) ? addr.substr(pos)
                                          : addr.substr(pos, colon - pos);

    // Embedded IPv4 tail is allowed only as the final component.
    if (token.find('.') != std::string_view::npos) {
      if (colon != std::string_view::npos || !IsStrictDecimalIpv4(token)) {
        return false;
      }
      groups += 2;
      break;
    }

    if (token.empty() || token.size() > 4) {
      return false;
    }
    for (char ch : token) {
      if (!IsAsciiHexDigit(ch)) {
        return false;
      }
    }
    ++groups;

    if (colon == std::string_view::npos) {
      break;
    }
    pos = colon + 1;
    if (pos == addr.size()) {
      return false;  // Single trailing ':' is invalid.
    }
    if (addr[pos] == ':') {
      if (seen_double_colon) {
        return false;
      }
      seen_double_colon = true;
      ++pos;
      if (pos == addr.size()) {
        break;  // Trailing "::"
      }
      if (addr[pos] == ':') {
        return false;  // ":::"
      }
    }
  }

  return seen_double_colon ? (groups < 8) : (groups == 8);
}

bool IsValidRegNameHost(std::string_view host) {
  constexpr std::string_view kForbiddenHostChars =
      "\\/?#@:;\"'<>[]{}|^`,!$&*()+=~";
  if (host.empty() || host.front() == '.') {
    return false;
  }
  bool prev_dot = false;
  for (unsigned char c : host) {
    if (c <= 0x20 || c >= 0x7F) {
      return false;
    }
    if (kForbiddenHostChars.find(static_cast<char>(c)) !=
        std::string_view::npos) {
      return false;
    }
    if (c == '.') {
      if (prev_dot) {
        return false;  // Empty label ("a..b").
      }
      prev_dot = true;
    } else {
      prev_dot = false;
    }
  }
  return true;
}

bool ParsePort(std::string_view port_str, INTERNET_PORT* out_port) {
  if (port_str.empty() || port_str.size() > 5) {
    return false;
  }
  uint32_t value = 0;
  for (char ch : port_str) {
    if (!IsAsciiDigit(ch)) {
      return false;
    }
    value = value * 10u + static_cast<uint32_t>(ch - '0');
  }
  if (value == 0 || value > 65535u) {
    return false;
  }
  *out_port = static_cast<INTERNET_PORT>(value);
  return true;
}

bool ParseRequestUrl(std::string_view url,
                     ParsedUrl* out_parsed,
                     std::string* out_error_message) {
  if (url.empty()) {
    *out_error_message = "Invalid or empty URL.";
    return false;
  }

  // Reject control characters and spaces (<= 0x20 or 0x7F) across the entire
  // input URL, including any fragment portion.
  for (unsigned char c : url) {
    if (c <= 0x20 || c == 0x7F) {
      *out_error_message =
          "URL contains forbidden control or whitespace characters.";
      return false;
    }
  }

  // Strip #fragment before parsing authority/path/query.
  const size_t hash_pos = url.find('#');
  const std::string_view without_fragment =
      (hash_pos == std::string_view::npos) ? url : url.substr(0, hash_pos);

  const size_t scheme_end = without_fragment.find("://");
  if (scheme_end == std::string_view::npos || scheme_end == 0) {
    *out_error_message = "Invalid URL scheme.";
    return false;
  }

  const std::string_view scheme = without_fragment.substr(0, scheme_end);
  bool is_https = false;
  if (scheme.size() == 4 && ToUpperAscii(scheme[0]) == 'H' &&
      ToUpperAscii(scheme[1]) == 'T' && ToUpperAscii(scheme[2]) == 'T' &&
      ToUpperAscii(scheme[3]) == 'P') {
    is_https = false;
  } else if (scheme.size() == 5 && ToUpperAscii(scheme[0]) == 'H' &&
             ToUpperAscii(scheme[1]) == 'T' && ToUpperAscii(scheme[2]) == 'T' &&
             ToUpperAscii(scheme[3]) == 'P' && ToUpperAscii(scheme[4]) == 'S') {
    is_https = true;
  } else {
    *out_error_message = "Unsupported URL scheme (only http/https allowed).";
    return false;
  }

  const std::string_view after_scheme =
      without_fragment.substr(scheme_end + 3);
  const size_t path_pos = after_scheme.find_first_of("/?");
  const std::string_view authority =
      (path_pos == std::string_view::npos) ? after_scheme
                                           : after_scheme.substr(0, path_pos);
  if (authority.empty()) {
    *out_error_message = "URL host must not be empty.";
    return false;
  }

  // Reject userinfo (@) without leaking raw URL/credentials in error messages.
  if (authority.find('@') != std::string_view::npos) {
    *out_error_message = "URL must not contain userinfo credentials.";
    return false;
  }

  std::string_view host_view;
  INTERNET_PORT port =
      is_https ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT;

  if (authority.front() == '[') {
    const size_t close_bracket = authority.find(']');
    if (close_bracket == std::string_view::npos) {
      *out_error_message = "Malformed IPv6 literal in URL.";
      return false;
    }
    const std::string_view inner_ipv6 =
        authority.substr(1, close_bracket - 1);
    if (!IsValidIpv6Literal(inner_ipv6)) {
      *out_error_message = "Invalid IPv6 address literal in URL.";
      return false;
    }
    // Keep brackets for WinHttpConnect and TurboWinHttpRequestInfo.
    host_view = authority.substr(0, close_bracket + 1);

    const std::string_view rest = authority.substr(close_bracket + 1);
    if (!rest.empty()) {
      if (rest.front() != ':' || !ParsePort(rest.substr(1), &port)) {
        *out_error_message = "Invalid port in URL.";
        return false;
      }
    }
  } else {
    if (authority.find('[') != std::string_view::npos ||
        authority.find(']') != std::string_view::npos) {
      *out_error_message = "Invalid brackets in URL host.";
      return false;
    }
    const size_t colon = authority.find(':');
    if (colon != std::string_view::npos) {
      if (authority.find(':', colon + 1) != std::string_view::npos) {
        *out_error_message = "Invalid host or port in URL.";
        return false;
      }
      host_view = authority.substr(0, colon);
      if (!ParsePort(authority.substr(colon + 1), &port)) {
        *out_error_message = "Invalid port in URL.";
        return false;
      }
    } else {
      host_view = authority;
    }

    if (host_view.empty()) {
      *out_error_message = "URL host must not be empty.";
      return false;
    }
    if (LooksLikeIpv4Host(host_view)) {
      if (!IsStrictDecimalIpv4(host_view)) {
        *out_error_message = "Invalid or non-canonical IPv4 address in URL.";
        return false;
      }
    } else if (!IsValidRegNameHost(host_view)) {
      *out_error_message = "Invalid host characters in URL.";
      return false;
    }
  }

  std::string path_and_query_utf8;
  if (path_pos == std::string_view::npos) {
    path_and_query_utf8 = "/";
  } else {
    const std::string_view tail = after_scheme.substr(path_pos);
    if (tail.empty()) {
      path_and_query_utf8 = "/";
    } else if (tail.front() == '?') {
      path_and_query_utf8.reserve(tail.size() + 1);
      path_and_query_utf8.push_back('/');
      path_and_query_utf8.append(tail);
    } else {
      path_and_query_utf8.assign(tail);
    }
  }

  std::wstring host_w = Utf8ToWide(host_view);
  std::wstring path_and_query_w = Utf8ToWide(path_and_query_utf8);
  if (host_w.empty() || path_and_query_w.empty() ||
      host_w.size() > static_cast<size_t>(MAXDWORD) ||
      path_and_query_w.size() > static_cast<size_t>(MAXDWORD)) {
    *out_error_message = "Failed to encode URL components.";
    return false;
  }

  out_parsed->is_https = is_https;
  out_parsed->port = port;
  out_parsed->host = std::move(host_w);
  out_parsed->path_and_query = std::move(path_and_query_w);
  return true;
}

bool FormatAndValidateHeaders(const flutter::EncodableMap& headers,
                              std::wstring* out_formatted) {
  if (headers.empty()) {
    out_formatted->clear();
    return true;
  }

  std::wstring formatted;
  formatted.reserve(headers.size() * 48);
  for (const auto& kv : headers) {
    if (!std::holds_alternative<std::string>(kv.first) ||
        !std::holds_alternative<std::string>(kv.second)) {
      continue;
    }
    const auto& key = std::get<std::string>(kv.first);
    const auto& val = std::get<std::string>(kv.second);
    if (!IsValidHttpToken(key) || !IsValidHeaderValue(val)) {
      return false;
    }

    for (unsigned char c : key) {
      formatted.push_back(static_cast<wchar_t>(c));
    }
    formatted.append(L": ");
    for (unsigned char c : val) {
      formatted.push_back(static_cast<wchar_t>(c));
    }
    formatted.append(L"\r\n");
  }

  *out_formatted = std::move(formatted);
  return true;
}

bool ParseStrictContentLength(std::string_view value, int64_t* out_len) {
  if (value.empty()) {
    return false;
  }
  for (char ch : value) {
    if (!IsAsciiDigit(ch)) {
      return false;
    }
  }
  int64_t parsed_len = 0;
  const char* begin = value.data();
  const char* finish = begin + value.size();
  auto [ptr, ec] = std::from_chars(begin, finish, parsed_len);
  if (ec != std::errc() || ptr != finish || parsed_len < 0) {
    return false;
  }
  *out_len = parsed_len;
  return true;
}

}  // namespace

std::wstring Utf8ToWide(std::string_view str) {
  if (str.empty() || str.size() > static_cast<size_t>(INT_MAX)) {
    return std::wstring();
  }

  std::wstring result(str.size(), L'\0');
  bool is_ascii = true;
  for (size_t i = 0; i < str.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(str[i]);
    if (c >= 0x80) {
      is_ascii = false;
      break;
    }
    result[i] = static_cast<wchar_t>(c);
  }
  if (is_ascii) {
    return result;
  }

  int len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, str.data(),
                                static_cast<int>(str.size()), nullptr, 0);
  if (len <= 0) {
    return std::wstring();
  }
  result.resize(static_cast<size_t>(len));
  MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, str.data(),
                      static_cast<int>(str.size()), result.data(), len);
  return result;
}

std::string WideToUtf8(std::wstring_view wstr) {
  if (wstr.empty() || wstr.size() > static_cast<size_t>(INT_MAX)) {
    return std::string();
  }

  // Strip embedded NULs while checking for pure ASCII fast path.
  std::string result;
  result.reserve(wstr.size());
  bool is_ascii = true;
  bool has_nul = false;
  for (wchar_t wc : wstr) {
    if (wc == L'\0') {
      has_nul = true;
      continue;
    }
    const uint16_t code = static_cast<uint16_t>(wc);
    if (code >= 0x80) {
      is_ascii = false;
      break;
    }
    result.push_back(static_cast<char>(code));
  }
  if (is_ascii) {
    return result;
  }

  // For non-ASCII inputs, strip any embedded NULs before UTF-8 conversion
  // (WideCharToMultiByte with flags=0 replaces unpaired surrogates with U+FFFD).
  std::wstring cleaned;
  std::wstring_view src = wstr;
  if (has_nul || wstr.find(L'\0') != std::wstring_view::npos) {
    cleaned.reserve(wstr.size());
    for (wchar_t wc : wstr) {
      if (wc != L'\0') {
        cleaned.push_back(wc);
      }
    }
    if (cleaned.empty()) {
      return std::string();
    }
    src = cleaned;
  }

  int len = WideCharToMultiByte(CP_UTF8, 0, src.data(),
                                static_cast<int>(src.size()), nullptr, 0,
                                nullptr, nullptr);
  if (len <= 0) {
    return std::string();
  }
  result.resize(static_cast<size_t>(len));
  WideCharToMultiByte(CP_UTF8, 0, src.data(), static_cast<int>(src.size()),
                      result.data(), len, nullptr, nullptr);
  return result;
}

bool ValidateWinHttpRequest(const TurboHttpRequest& request,
                            ValidatedWinHttpRequest* out_validated,
                            std::string* out_error_message) {
  if (request.request_id().empty()) {
    *out_error_message = "Request ID must not be empty.";
    return false;
  }

  if (!IsValidHttpToken(request.method())) {
    *out_error_message = "Invalid HTTP method.";
    return false;
  }

  std::string normalized_method = request.method();
  for (char& ch : normalized_method) {
    ch = ToUpperAscii(ch);
  }

  if ((normalized_method == "GET" || normalized_method == "HEAD") &&
      request.body() != nullptr && !request.body()->empty()) {
    *out_error_message =
        "GET and HEAD requests must not contain a non-empty request body.";
    return false;
  }

  ParsedUrl parsed_url;
  if (!ParseRequestUrl(request.url(), &parsed_url, out_error_message)) {
    return false;
  }

  std::wstring formatted_headers;
  if (!FormatAndValidateHeaders(request.headers(), &formatted_headers)) {
    *out_error_message = "Invalid characters in request header.";
    return false;
  }
  if (formatted_headers.size() > static_cast<size_t>(MAXDWORD)) {
    *out_error_message = "Request headers exceed WinHTTP DWORD size limit.";
    return false;
  }
  if (request.body() != nullptr &&
      request.body()->size() > static_cast<size_t>(MAXDWORD)) {
    *out_error_message = "Request body exceeds WinHTTP DWORD size limit.";
    return false;
  }

  ValidatedWinHttpRequest validated;
  validated.request_id = request.request_id();
  validated.method = std::move(normalized_method);
  validated.parsed_url = std::move(parsed_url);
  validated.formatted_headers = std::move(formatted_headers);
  if (request.body() != nullptr) {
    validated.body = *request.body();
  }
  if (request.connect_timeout_ms() != nullptr) {
    validated.connect_timeout_ms = *request.connect_timeout_ms();
  }
  if (request.send_timeout_ms() != nullptr) {
    validated.send_timeout_ms = *request.send_timeout_ms();
  }
  if (request.receive_timeout_ms() != nullptr) {
    validated.receive_timeout_ms = *request.receive_timeout_ms();
  }
  if (request.max_response_bytes() != nullptr) {
    validated.max_response_bytes = *request.max_response_bytes();
  }
  validated.follow_redirects = request.follow_redirects();
  validated.allow_bad_certificates = request.allow_bad_certificates();

  *out_validated = std::move(validated);
  return true;
}

std::string ClassifyWinHttpError(bool is_cancelled,
                                 DWORD win32_error,
                                 RequestPhase phase) {
  if (is_cancelled || win32_error == ERROR_WINHTTP_OPERATION_CANCELLED) {
    return "cancel";
  }

  if (win32_error == ERROR_WINHTTP_TIMEOUT) {
    switch (phase) {
      case RequestPhase::kConnecting:
        return "connectionTimeout";
      case RequestPhase::kSendingBody:
        return "sendTimeout";
      case RequestPhase::kReceiving:
        return "receiveTimeout";
    }
  }

  switch (win32_error) {
    case ERROR_WINHTTP_SECURE_FAILURE:
    case ERROR_WINHTTP_CLIENT_AUTH_CERT_NEEDED:
    case ERROR_WINHTTP_SECURE_CERT_DATE_INVALID:
    case ERROR_WINHTTP_SECURE_CERT_CN_INVALID:
    case ERROR_WINHTTP_SECURE_INVALID_CA:
    case ERROR_WINHTTP_SECURE_CERT_REV_FAILED:
    case ERROR_WINHTTP_SECURE_CHANNEL_ERROR:
    case ERROR_WINHTTP_SECURE_INVALID_CERT:
    case ERROR_WINHTTP_SECURE_CERT_REVOKED:
    case ERROR_WINHTTP_SECURE_CERT_WRONG_USAGE:
    case static_cast<DWORD>(SEC_E_UNTRUSTED_ROOT):
    case static_cast<DWORD>(SEC_E_CERT_EXPIRED):
    case static_cast<DWORD>(SEC_E_WRONG_PRINCIPAL):
    case static_cast<DWORD>(SEC_E_ILLEGAL_MESSAGE):
    case static_cast<DWORD>(SEC_E_INVALID_TOKEN):
      return "badCertificate";

    case ERROR_WINHTTP_NAME_NOT_RESOLVED:
    case ERROR_WINHTTP_CANNOT_CONNECT:
    case ERROR_WINHTTP_CONNECTION_ERROR:
    case ERROR_WINHTTP_INVALID_URL:
    case ERROR_WINHTTP_UNRECOGNIZED_SCHEME:
    case ERROR_WINHTTP_REDIRECT_FAILED:
    case ERROR_WINHTTP_INVALID_SERVER_RESPONSE:
    case ERROR_WINHTTP_HEADER_NOT_FOUND:
    case ERROR_WINHTTP_RESEND_REQUEST:
    case ERROR_WINHTTP_SHUTDOWN:
    case ERROR_WINHTTP_AUTO_PROXY_SERVICE_ERROR:
    case ERROR_WINHTTP_AUTODETECTION_FAILED:
    case ERROR_WINHTTP_UNABLE_TO_DOWNLOAD_SCRIPT:
    case ERROR_WINHTTP_BAD_AUTO_PROXY_SCRIPT:
      return "connectionError";

    default:
      return "unknown";
  }
}

flutter::EncodableMap ParseRawHttpHeaders(
    std::wstring_view raw_headers,
    std::optional<int64_t>* out_content_length) {
  if (out_content_length != nullptr) {
    *out_content_length = std::nullopt;
  }

  flutter::EncodableMap result;
  std::string key_buf;
  key_buf.reserve(32);

  std::optional<int64_t> parsed_content_length;
  bool content_length_invalid = false;

  size_t pos = 0;
  bool is_first_line = true;
  while (pos < raw_headers.size()) {
    size_t end = raw_headers.find(L"\r\n", pos);
    if (end == std::wstring_view::npos) {
      end = raw_headers.size();
    }
    std::wstring_view line = raw_headers.substr(pos, end - pos);
    pos = (end < raw_headers.size()) ? end + 2 : raw_headers.size();

    if (line.empty()) {
      continue;
    }
    if (is_first_line && line.size() >= 5 && line.substr(0, 5) == L"HTTP/") {
      is_first_line = false;
      continue;
    }
    is_first_line = false;

    size_t colon = line.find(L':');
    if (colon == std::wstring_view::npos || colon == 0) {
      continue;
    }

    std::wstring_view key_view = TrimAsciiWideView(line.substr(0, colon));
    if (key_view.empty()) {
      continue;
    }
    std::wstring_view value_view = TrimAsciiWideView(line.substr(colon + 1));

    AssignLowerAsciiFromWide(key_view, &key_buf);
    if (key_buf.empty()) {
      continue;
    }
    std::string value_utf8 = WideToUtf8(value_view);

    if (out_content_length != nullptr && key_buf == "content-length") {
      int64_t parsed_len = 0;
      if (!ParseStrictContentLength(value_utf8, &parsed_len)) {
        content_length_invalid = true;
        parsed_content_length.reset();
      } else if (!content_length_invalid) {
        if (!parsed_content_length.has_value()) {
          parsed_content_length = parsed_len;
        } else if (*parsed_content_length != parsed_len) {
          content_length_invalid = true;
          parsed_content_length.reset();
        }
      }
    }

    auto [it, inserted] = result.try_emplace(
        flutter::EncodableValue(key_buf),
        flutter::EncodableValue(flutter::EncodableList{}));
    std::get<flutter::EncodableList>(it->second)
        .emplace_back(std::move(value_utf8));
  }

  if (out_content_length != nullptr && !content_length_invalid) {
    *out_content_length = parsed_content_length;
  }

  return result;
}

TurboHttpResponse MakeErrorResponse(std::string_view code,
                                    std::string_view message) {
  TurboHttpResponse res;
  res.set_error_code(code);
  res.set_error_message(message);
  return res;
}

TurboHttpResponse MakeCancelResponse() {
  return MakeErrorResponse("cancel", "Request was cancelled.");
}

}  // namespace flutter_turbo_fetch
