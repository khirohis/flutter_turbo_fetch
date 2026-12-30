#include "curl_helpers.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <climits>

namespace flutter_turbo_fetch {

namespace {

constexpr std::string_view kUtf8Replacement = "\xEF\xBF\xBD";

bool IsAsciiSpace(char ch) {
  const unsigned char c = static_cast<unsigned char>(ch);
  return c <= 0x7f && std::isspace(c) != 0;
}

bool IsAsciiDigit(char ch) { return ch >= '0' && ch <= '9'; }

bool IsAsciiHexDigit(char ch) {
  return IsAsciiDigit(ch) || (ch >= 'a' && ch <= 'f') ||
         (ch >= 'A' && ch <= 'F');
}

char ToUpperAsciiChar(char ch) {
  return (ch >= 'a' && ch <= 'z') ? static_cast<char>(ch - ('a' - 'A')) : ch;
}

// RFC 9110 tchar: visible ASCII (0x21..0x7E) excluding delimiters.
bool IsValidTchar(unsigned char c) {
  constexpr std::string_view kDelimiters = "()<>@,;:\\\"/[]?={}";
  return c > 0x20 && c < 0x7f &&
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
    if (c != 0x09 && (c < 0x20 || c > 0x7e)) {
      return false;
    }
  }
  return true;
}

bool IsStrictDecimalIpv4(std::string_view host) {
  int octets = 0;
  size_t pos = 0;
  while (pos < host.size()) {
    const size_t dot = host.find('.', pos);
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
      if (c <= 0x20 || c >= 0x7f || c == '[' || c == ']') {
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
    const size_t colon = addr.find(':', pos);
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
    if (c <= 0x20 || c >= 0x7f) {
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

bool ParseValidPort(std::string_view port_str, uint16_t* out_port) {
  if (port_str.empty() || port_str.size() > 5) {
    return false;
  }
  uint32_t port = 0;
  for (char c : port_str) {
    if (!IsAsciiDigit(c)) {
      return false;
    }
    port = port * 10u + static_cast<uint32_t>(c - '0');
  }
  if (port < 1u || port > 65535u) {
    return false;
  }
  if (out_port != nullptr) {
    *out_port = static_cast<uint16_t>(port);
  }
  return true;
}

bool ValidateHttpUrl(std::string_view url,
                     CurlUrlMetadata* out_meta,
                     size_t* out_normalized_length,
                     std::string* out_error_message) {
  if (url.empty()) {
    *out_error_message = "Invalid or empty URL.";
    return false;
  }

  // Reject control characters and spaces (<= 0x20 or 0x7F) across the entire
  // input URL, including any fragment portion.
  for (unsigned char c : url) {
    if (c <= 0x20 || c == 0x7f) {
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
    *out_error_message = "Invalid URL: missing scheme.";
    return false;
  }

  const std::string_view scheme = without_fragment.substr(0, scheme_end);
  const bool is_https = EqualsIgnoreCaseAscii(scheme, "https");
  if (!is_https && !EqualsIgnoreCaseAscii(scheme, "http")) {
    *out_error_message = "Unsupported URL scheme (only http/https allowed).";
    return false;
  }

  const size_t rest_offset = scheme_end + 3;
  const std::string_view rest = without_fragment.substr(rest_offset);
  const size_t authority_end = rest.find_first_of("/?");
  const std::string_view authority = (authority_end == std::string_view::npos)
                                         ? rest
                                         : rest.substr(0, authority_end);
  if (authority.empty()) {
    *out_error_message = "Invalid URL: missing host.";
    return false;
  }

  // Reject userinfo (@) without leaking raw URL/credentials in error messages.
  if (authority.find('@') != std::string_view::npos) {
    *out_error_message = "URL must not contain userinfo credentials.";
    return false;
  }

  size_t host_offset = rest_offset;
  size_t host_length = 0;
  uint16_t port = is_https ? 443 : 80;

  if (authority.front() == '[') {
    const size_t close_bracket = authority.find(']');
    if (close_bracket == std::string_view::npos) {
      *out_error_message = "Invalid URL: malformed IPv6 host.";
      return false;
    }
    const std::string_view inner_ipv6 = authority.substr(1, close_bracket - 1);
    if (!IsValidIpv6Literal(inner_ipv6)) {
      *out_error_message = "Invalid URL: invalid IPv6 literal.";
      return false;
    }
    host_length = close_bracket + 1;
    const std::string_view suffix = authority.substr(close_bracket + 1);
    if (!suffix.empty()) {
      if (suffix.front() != ':' || !ParseValidPort(suffix.substr(1), &port)) {
        *out_error_message = "Invalid URL: invalid port after IPv6 host.";
        return false;
      }
    }
  } else {
    if (authority.find('[') != std::string_view::npos ||
        authority.find(']') != std::string_view::npos) {
      *out_error_message = "Invalid URL: unexpected brackets in host.";
      return false;
    }
    const size_t colon_pos = authority.find(':');
    std::string_view host;
    if (colon_pos != std::string_view::npos) {
      if (authority.find(':', colon_pos + 1) != std::string_view::npos) {
        *out_error_message = "Invalid URL: invalid host or port.";
        return false;
      }
      host = authority.substr(0, colon_pos);
      if (!ParseValidPort(authority.substr(colon_pos + 1), &port)) {
        *out_error_message = "Invalid URL: invalid port number.";
        return false;
      }
    } else {
      host = authority;
    }

    if (host.empty()) {
      *out_error_message = "Invalid URL: missing host.";
      return false;
    }
    if (LooksLikeIpv4Host(host)) {
      if (!IsStrictDecimalIpv4(host)) {
        *out_error_message =
            "Invalid URL: invalid or non-canonical IPv4 address.";
        return false;
      }
    } else if (!IsValidRegNameHost(host)) {
      *out_error_message = "Invalid URL: invalid host characters.";
      return false;
    }
    host_length = host.size();
  }

  size_t path_and_query_offset = without_fragment.size();
  size_t path_and_query_length = 0;
  if (authority_end != std::string_view::npos) {
    path_and_query_offset = rest_offset + authority_end;
    path_and_query_length = without_fragment.size() - path_and_query_offset;
  }

  if (out_meta != nullptr) {
    out_meta->host_offset = host_offset;
    out_meta->host_length = host_length;
    out_meta->port = port;
    out_meta->is_https = is_https;
    out_meta->path_and_query_offset = path_and_query_offset;
    out_meta->path_and_query_length = path_and_query_length;
  }
  if (out_normalized_length != nullptr) {
    *out_normalized_length = without_fragment.size();
  }
  return true;
}

bool ValidateCommonFields(const TurboHttpRequest& request,
                          ValidatedCurlRequest* validated,
                          size_t* out_normalized_url_len,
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
    ch = ToUpperAsciiChar(ch);
  }

  if ((normalized_method == "GET" || normalized_method == "HEAD") &&
      request.body() != nullptr && !request.body()->empty()) {
    *out_error_message =
        "GET and HEAD requests must not contain a non-empty request body.";
    return false;
  }

  if (!ValidateHttpUrl(request.url(), &validated->url_meta,
                       out_normalized_url_len, out_error_message)) {
    return false;
  }

  validated->headers.reserve(request.headers().size());
  for (const auto& [key, val] : request.headers()) {
    if (!IsValidHttpToken(key)) {
      *out_error_message = "Invalid characters in request header name.";
      return false;
    }
    if (!IsValidHeaderValue(val)) {
      *out_error_message = "Invalid characters in request header value.";
      return false;
    }
    if (EqualsIgnoreCaseAscii(key, "accept-encoding")) {
      validated->has_accept_encoding_header = true;
    } else if (EqualsIgnoreCaseAscii(key, "expect")) {
      validated->has_expect_header = true;
    }
    validated->headers.emplace_back(key, val);
  }

  validated->method = std::move(normalized_method);

  if (request.connect_timeout_ms() != nullptr) {
    validated->connect_timeout_ms = *request.connect_timeout_ms();
  }
  if (request.send_timeout_ms() != nullptr) {
    validated->send_timeout_ms = *request.send_timeout_ms();
  }
  if (request.receive_timeout_ms() != nullptr) {
    validated->receive_timeout_ms = *request.receive_timeout_ms();
  }
  if (request.max_response_bytes() != nullptr) {
    validated->max_response_bytes =
        std::max<int64_t>(0, *request.max_response_bytes());
  }
  validated->follow_redirects = request.follow_redirects();
  validated->allow_bad_certificates = request.allow_bad_certificates();
  return true;
}

// Validates a UTF-8 sequence starting at |data[pos]|. Returns the sequence
// length (1..4) if valid and non-NUL, or 0 if invalid or NUL.
size_t ValidUtf8SequenceLen(std::string_view input, size_t pos) {
  const unsigned char b0 = static_cast<unsigned char>(input[pos]);
  if (b0 == 0x00) {
    return 0;
  }
  if (b0 <= 0x7f) {
    return 1;
  }
  if (b0 >= 0xc2 && b0 <= 0xdf) {
    if (pos + 1 < input.size()) {
      const unsigned char b1 = static_cast<unsigned char>(input[pos + 1]);
      if ((b1 & 0xc0) == 0x80) {
        return 2;
      }
    }
    return 0;
  }
  if (b0 >= 0xe0 && b0 <= 0xef) {
    if (pos + 2 < input.size()) {
      const unsigned char b1 = static_cast<unsigned char>(input[pos + 1]);
      const unsigned char b2 = static_cast<unsigned char>(input[pos + 2]);
      if ((b1 & 0xc0) == 0x80 && (b2 & 0xc0) == 0x80) {
        if (b0 == 0xe0 && b1 < 0xa0) return 0;  // Overlong
        if (b0 == 0xed && b1 >= 0xa0) return 0;  // UTF-16 surrogate
        return 3;
      }
    }
    return 0;
  }
  if (b0 >= 0xf0 && b0 <= 0xf4) {
    if (pos + 3 < input.size()) {
      const unsigned char b1 = static_cast<unsigned char>(input[pos + 1]);
      const unsigned char b2 = static_cast<unsigned char>(input[pos + 2]);
      const unsigned char b3 = static_cast<unsigned char>(input[pos + 3]);
      if ((b1 & 0xc0) == 0x80 && (b2 & 0xc0) == 0x80 &&
          (b3 & 0xc0) == 0x80) {
        if (b0 == 0xf0 && b1 < 0x90) return 0;  // Overlong
        if (b0 == 0xf4 && b1 > 0x8f) return 0;  // > U+10FFFF
        return 4;
      }
    }
    return 0;
  }
  return 0;
}

}  // namespace

std::string_view TrimAsciiView(std::string_view str) {
  size_t first = 0;
  while (first < str.size() && IsAsciiSpace(str[first])) {
    ++first;
  }
  size_t last = str.size();
  while (last > first && IsAsciiSpace(str[last - 1])) {
    --last;
  }
  return str.substr(first, last - first);
}

std::string ToLowerAscii(std::string_view str) {
  std::string out(str.size(), '\0');
  for (size_t i = 0; i < str.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(str[i]);
    out[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A'))
                                    : static_cast<char>(c);
  }
  return out;
}

bool EqualsIgnoreCaseAscii(std::string_view lhs, std::string_view rhs) {
  if (lhs.size() != rhs.size()) {
    return false;
  }
  for (size_t i = 0; i < lhs.size(); ++i) {
    unsigned char a = static_cast<unsigned char>(lhs[i]);
    unsigned char b = static_cast<unsigned char>(rhs[i]);
    if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a + ('a' - 'A'));
    if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b + ('a' - 'A'));
    if (a != b) {
      return false;
    }
  }
  return true;
}

std::string SanitizeUtf8Text(std::string_view input) {
  // Fast path: check if input is already valid NUL-free UTF-8.
  size_t pos = 0;
  while (pos < input.size()) {
    const size_t seq_len = ValidUtf8SequenceLen(input, pos);
    if (seq_len == 0) {
      break;
    }
    pos += seq_len;
  }
  if (pos == input.size()) {
    return std::string(input);
  }

  std::string out;
  out.reserve(input.size() + 8);
  out.append(input.data(), pos);

  while (pos < input.size()) {
    const size_t seq_len = ValidUtf8SequenceLen(input, pos);
    if (seq_len > 0) {
      out.append(input.data() + pos, seq_len);
      pos += seq_len;
    } else {
      out.append(kUtf8Replacement);
      ++pos;
    }
  }
  return out;
}

bool ValidateCurlRequest(const TurboHttpRequest& request,
                         ValidatedCurlRequest* out_validated,
                         std::string* out_error_message) {
  ValidatedCurlRequest validated;
  size_t normalized_url_len = 0;
  if (!ValidateCommonFields(request, &validated, &normalized_url_len,
                            out_error_message)) {
    return false;
  }

  validated.request_id = request.request_id();
  validated.url.assign(request.url().data(), normalized_url_len);
  if (request.body() != nullptr) {
    validated.body = *request.body();
  }

  *out_validated = std::move(validated);
  return true;
}

bool ValidateCurlRequest(TurboHttpRequest&& request,
                         ValidatedCurlRequest* out_validated,
                         std::string* out_error_message) {
  ValidatedCurlRequest validated;
  size_t normalized_url_len = 0;
  if (!ValidateCommonFields(request, &validated, &normalized_url_len,
                            out_error_message)) {
    return false;
  }

  validated.request_id = std::move(request.request_id_);
  validated.url = std::move(request.url_);
  validated.url.resize(normalized_url_len);
  validated.body = std::move(request.body_);

  *out_validated = std::move(validated);
  return true;
}

long ClampCurlTimeoutMs(int64_t timeout_ms) {
  if (timeout_ms <= 0) {
    return 0L;
  }
  if (timeout_ms > static_cast<int64_t>(INT_MAX)) {
    return static_cast<long>(INT_MAX);
  }
  return static_cast<long>(timeout_ms);
}

std::pair<std::string, std::string> ClassifyCurlError(
    CURLcode curl_code,
    bool is_canceled,
    ExecutionPhase phase,
    const char* timed_out_error_code) {
  if (timed_out_error_code != nullptr) {
    return {timed_out_error_code, "Operation timed out during transfer."};
  }

  if (is_canceled || curl_code == CURLE_ABORTED_BY_CALLBACK) {
    return {TurboErrorCodes::kCancel, "Request was canceled."};
  }

  if (curl_code == CURLE_OPERATION_TIMEDOUT) {
    switch (phase) {
      case ExecutionPhase::kConnecting:
        return {TurboErrorCodes::kConnectionTimeout, "Connection timed out."};
      case ExecutionPhase::kSendingBody:
        return {TurboErrorCodes::kSendTimeout, "Send request body timed out."};
      case ExecutionPhase::kReceiving:
      default:
        return {TurboErrorCodes::kReceiveTimeout,
                "Receive response timed out."};
    }
  }

  switch (curl_code) {
    case CURLE_PEER_FAILED_VERIFICATION:
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_SSL_CERTPROBLEM:
    case CURLE_SSL_CIPHER:
    case CURLE_SSL_CACERT_BADFILE:
    case CURLE_SSL_SHUTDOWN_FAILED:
    case CURLE_SSL_CRL_BADFILE:
    case CURLE_SSL_ISSUER_ERROR:
    case CURLE_SSL_PINNEDPUBKEYNOTMATCH:
    case CURLE_SSL_INVALIDCERTSTATUS:
#if LIBCURL_VERSION_NUM >= 0x074D00
    case CURLE_SSL_CLIENTCERT:
#endif
      return {TurboErrorCodes::kBadCertificate, curl_easy_strerror(curl_code)};

    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_RESOLVE_PROXY:
    case CURLE_COULDNT_CONNECT:
#if LIBCURL_VERSION_NUM >= 0x074900
    case CURLE_PROXY:
#endif
#if LIBCURL_VERSION_NUM >= 0x074500
    case CURLE_QUIC_CONNECT_ERROR:
#endif
    case CURLE_GOT_NOTHING:
    case CURLE_RECV_ERROR:
    case CURLE_SEND_ERROR:
    case CURLE_PARTIAL_FILE:
    case CURLE_WEIRD_SERVER_REPLY:
    case CURLE_BAD_CONTENT_ENCODING:
    case CURLE_SEND_FAIL_REWIND:
    case CURLE_INTERFACE_FAILED:
    case CURLE_HTTP2:
    case CURLE_HTTP2_STREAM:
    case CURLE_UNSUPPORTED_PROTOCOL:
    case CURLE_TOO_MANY_REDIRECTS:
    case CURLE_URL_MALFORMAT:
      return {TurboErrorCodes::kConnectionError, curl_easy_strerror(curl_code)};

    default:
      return {TurboErrorCodes::kUnknown, curl_easy_strerror(curl_code)};
  }
}

bool ParseStatusLine(std::string_view line, ParsedStatusLine* out_status) {
  while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
    line.remove_suffix(1);
  }
  // Shortest valid status line is "HTTP/2 200" (10 bytes).
  if (line.size() < 10 || line.substr(0, 5) != "HTTP/") {
    return false;
  }

  // Strictly validate HTTP version token: <digits>[.<digits>] followed by a
  // single SP so malformed/trailer lines (e.g. "HTTP/foo: 200") never reset
  // response state.
  size_t pos = 5;
  const size_t major_start = pos;
  while (pos < line.size() && IsAsciiDigit(line[pos])) {
    ++pos;
  }
  if (pos == major_start || pos >= line.size()) {
    return false;
  }
  if (line[pos] == '.') {
    ++pos;
    const size_t minor_start = pos;
    while (pos < line.size() && IsAsciiDigit(line[pos])) {
      ++pos;
    }
    if (pos == minor_start || pos >= line.size()) {
      return false;
    }
  }
  if (line[pos] != ' ') {
    return false;
  }
  ++pos;  // Require a single SP separating version and 3-digit status code.
  if (pos + 3 > line.size()) {
    return false;
  }

  const size_t code_end = line.find(' ', pos);
  const std::string_view code_view =
      (code_end == std::string_view::npos)
          ? line.substr(pos)
          : line.substr(pos, code_end - pos);
  if (code_view.size() != 3 || !IsAsciiDigit(code_view[0]) ||
      !IsAsciiDigit(code_view[1]) || !IsAsciiDigit(code_view[2])) {
    return false;
  }

  int parsed_code = 0;
  const char* begin = code_view.data();
  const char* finish = begin + code_view.size();
  auto [ptr, ec] = std::from_chars(begin, finish, parsed_code);
  if (ec != std::errc() || ptr != finish || parsed_code < 100 ||
      parsed_code > 599) {
    return false;
  }

  std::string message;
  if (code_end != std::string_view::npos) {
    const std::string_view reason_view = TrimAsciiView(line.substr(code_end + 1));
    message = SanitizeUtf8Text(reason_view);
  }

  if (out_status != nullptr) {
    out_status->status_code = parsed_code;
    out_status->status_message = std::move(message);
  }
  return true;
}

bool ParseHeaderLine(std::string_view line,
                     std::string* out_lower_key,
                     std::string_view* out_value) {
  while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
    line.remove_suffix(1);
  }
  if (line.empty()) {
    return false;
  }

  const size_t colon_pos = line.find(':');
  if (colon_pos == std::string_view::npos || colon_pos == 0) {
    return false;
  }

  const std::string_view key_view = TrimAsciiView(line.substr(0, colon_pos));
  if (key_view.empty()) {
    return false;
  }

  *out_lower_key = ToLowerAscii(SanitizeUtf8Text(key_view));
  *out_value = TrimAsciiView(line.substr(colon_pos + 1));
  return true;
}

std::optional<int64_t> ParseContentLength(std::string_view value) {
  const std::string_view trimmed = TrimAsciiView(value);
  if (trimmed.empty()) {
    return std::nullopt;
  }
  for (char ch : trimmed) {
    if (!IsAsciiDigit(ch)) {
      return std::nullopt;
    }
  }
  int64_t parsed = 0;
  const char* begin = trimmed.data();
  const char* finish = begin + trimmed.size();
  auto [ptr, ec] = std::from_chars(begin, finish, parsed);
  if (ec != std::errc() || ptr != finish || parsed < 0) {
    return std::nullopt;
  }
  return parsed;
}

TurboHttpResponse MakeErrorResponse(std::string_view code,
                                    std::string_view message) {
  const int64_t zero_status = 0;
  const std::string err_code(code);
  const std::string err_msg = SanitizeUtf8Text(message);
  return TurboHttpResponse(&zero_status, nullptr, nullptr, nullptr, &err_code,
                           &err_msg);
}

TurboHttpResponse MakeCancelResponse() {
  return MakeErrorResponse(TurboErrorCodes::kCancel, "Request was canceled.");
}

TurboHttpResponse MakeMaxResponseBytesExceededResponse(
    int64_t limit,
    std::optional<int64_t> observed_bytes) {
  std::string message;
  if (observed_bytes.has_value()) {
    message = "Response size (" + std::to_string(*observed_bytes) +
              " bytes) exceeded maxResponseBytes limit (" +
              std::to_string(limit) + " bytes).";
  } else {
    message = "Response payload exceeded maxResponseBytes limit (" +
              std::to_string(limit) + " bytes).";
  }
  return MakeErrorResponse(TurboErrorCodes::kMaxResponseBytesExceeded, message);
}

}  // namespace flutter_turbo_fetch
