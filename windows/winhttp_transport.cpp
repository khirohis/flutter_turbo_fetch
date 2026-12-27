#include "winhttp_transport.h"

#include <algorithm>
#include <climits>
#include <exception>
#include <limits>
#include <string_view>
#include <utility>

#include "winhttp_configurator_registry.h"

namespace flutter_turbo_fetch {

namespace {

constexpr DWORD kInitialUnknownBodyBytes = 8 * 1024;
constexpr DWORD kReadBufferSizeBytes = 64 * 1024;
constexpr int64_t kMaxInitialReserveBytes = kReadBufferSizeBytes;
constexpr size_t kStatusTextStackChars = 64;
constexpr size_t kRawHeadersStackChars = 2048;
constexpr int kMaxResendAttempts = 10;

LPCWSTR ResolveMethodWide(std::string_view method,
                          std::wstring* custom_storage) {
  if (method == "GET") return L"GET";
  if (method == "POST") return L"POST";
  if (method == "PUT") return L"PUT";
  if (method == "DELETE") return L"DELETE";
  if (method == "PATCH") return L"PATCH";
  if (method == "HEAD") return L"HEAD";
  if (method == "OPTIONS") return L"OPTIONS";
  *custom_storage = Utf8ToWide(method);
  return custom_storage->c_str();
}

DWORD ClampTimeoutMsToDword(int64_t val) {
  if (val <= 0) {
    return 0;
  }
  if (val > static_cast<int64_t>(INT_MAX)) {
    return static_cast<DWORD>(INT_MAX);
  }
  return static_cast<DWORD>(val);
}

bool SetRequestDwordOption(HINTERNET raw_request,
                           DWORD option,
                           DWORD value,
                           const char* api_label,
                           ConfigureRequestOutcome* outcome) {
  if (!WinHttpSetOption(raw_request, option, &value, sizeof(value))) {
    outcome->failed_api = api_label;
    outcome->win32_error = GetLastError();
    return false;
  }
  return true;
}

std::wstring_view TrimTrailingNulls(const wchar_t* data,
                                    size_t max_chars,
                                    DWORD bytes) {
  size_t chars = bytes / sizeof(wchar_t);
  if (chars > max_chars) {
    chars = max_chars;
  }
  while (chars > 0 && data[chars - 1] == L'\0') {
    --chars;
  }
  return std::wstring_view(data, chars);
}

std::wstring_view QueryWinHttpHeaderString(HINTERNET h_request,
                                           DWORD info_level,
                                           wchar_t* stack_buf,
                                           DWORD stack_buf_bytes,
                                           std::wstring* heap_fallback,
                                           DWORD* out_win32_error = nullptr) {
  if (out_win32_error != nullptr) {
    *out_win32_error = ERROR_SUCCESS;
  }

  DWORD bytes = stack_buf_bytes;
  if (WinHttpQueryHeaders(h_request, info_level, WINHTTP_HEADER_NAME_BY_INDEX,
                          stack_buf, &bytes, WINHTTP_NO_HEADER_INDEX)) {
    return TrimTrailingNulls(stack_buf, stack_buf_bytes / sizeof(wchar_t),
                             bytes);
  }

  DWORD err = GetLastError();
  if (err == ERROR_INSUFFICIENT_BUFFER && bytes > 0) {
    heap_fallback->resize((bytes + sizeof(wchar_t) - 1) / sizeof(wchar_t),
                          L'\0');
    if (WinHttpQueryHeaders(h_request, info_level, WINHTTP_HEADER_NAME_BY_INDEX,
                            heap_fallback->data(), &bytes,
                            WINHTTP_NO_HEADER_INDEX)) {
      return TrimTrailingNulls(heap_fallback->data(), heap_fallback->size(),
                               bytes);
    }
    err = GetLastError();
  }

  if (out_win32_error != nullptr) {
    *out_win32_error = err;
  }
  return std::wstring_view();
}

TurboHttpResponse MakeWinHttpError(const RequestContext& ctx,
                                   RequestPhase phase,
                                   const char* api_name,
                                   DWORD err) {
  return MakeErrorResponse(
      ClassifyWinHttpError(ctx.is_cancelled.load(), err, phase),
      std::string(api_name) + " failed (error " + std::to_string(err) + ").");
}

ReadBodyResult MakeReadError(std::string_view code, std::string_view message) {
  ReadBodyResult result;
  result.error_code = std::string(code);
  result.error_message = std::string(message);
  return result;
}

size_t ComputeNextBufferSize(size_t current,
                             std::optional<int64_t> safe_max) {
  const size_t max_size_t = (std::numeric_limits<size_t>::max)();
  const size_t doubled =
      (current <= max_size_t / 2) ? (current * 2) : max_size_t;
  const size_t plus_chunk =
      (current <= max_size_t - static_cast<size_t>(kReadBufferSizeBytes))
          ? (current + static_cast<size_t>(kReadBufferSizeBytes))
          : max_size_t;
  size_t grown = std::max<size_t>(doubled, plus_chunk);
  if (safe_max.has_value() &&
      *safe_max < (std::numeric_limits<int64_t>::max)()) {
    grown = std::min<size_t>(grown, static_cast<size_t>(*safe_max + 1));
  }
  return grown;
}

}  // namespace

// static
ConfigureRequestOutcome WinHttpTransport::PrepareRequestHandle(
    HINTERNET raw_request,
    const ValidatedWinHttpRequest& request,
    LPCWSTR method_w) {
  ConfigureRequestOutcome outcome;

  // 1. Apply stateless default autologon policy BEFORE the request configurator
  //    so ambient Windows intranet credentials are not sent implicitly unless
  //    the host explicitly opts in via RequestConfigurator.
  if (!SetRequestDwordOption(raw_request, WINHTTP_OPTION_AUTOLOGON_POLICY,
                             WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH,
                             "WinHttpSetOption (autologon policy)", &outcome)) {
    return outcome;
  }

  // 2. Run registered per-request configurator before enforcing mandatory
  //    plugin per-request constraints.
  const auto req_entry = WinHttpConfiguratorRegistry::GetRequestConfigurator();
  if (req_entry.fn != nullptr) {
    TurboWinHttpRequestInfo info{};
    info.struct_size = sizeof(TurboWinHttpRequestInfo);
    info.host = request.parsed_url.host.c_str();
    info.port = request.parsed_url.port;
    info.is_https = request.parsed_url.is_https;
    info.method = method_w;
    info.path_and_query = request.parsed_url.path_and_query.c_str();

    bool hook_ok = false;
    try {
      hook_ok = req_entry.fn(raw_request, &info, req_entry.user_data);
      if (!hook_ok) {
        outcome.error_message =
            "WinHTTP request configurator returned false before sending "
            "request.";
      }
    } catch (const std::exception& e) {
      hook_ok = false;
      outcome.error_message =
          std::string("WinHTTP request configurator threw an exception: ") +
          e.what();
    } catch (...) {
      hook_ok = false;
      outcome.error_message =
          "WinHTTP request configurator threw an unknown exception.";
    }

    if (!hook_ok) {
      outcome.configurator_failed = true;
      return outcome;
    }
  }

  // 3. Enforce stateless cookie handling (and non-redirect when requested).
  DWORD disable_features = WINHTTP_DISABLE_COOKIES;
  if (!request.follow_redirects) {
    disable_features |= WINHTTP_DISABLE_REDIRECTS;
  }
  if (!SetRequestDwordOption(raw_request, WINHTTP_OPTION_DISABLE_FEATURE,
                             disable_features,
                             "WinHttpSetOption (disable features)", &outcome)) {
    return outcome;
  }

  // 4. Override only timeout phases explicitly specified on the Dio request
  //    so unset phases inherit session-level defaults.
  //    WINHTTP_OPTION_RECEIVE_RESPONSE_TIMEOUT (header total deadline, default
  //    90s) is intentionally left to OS defaults / configurator hooks.
  if (request.connect_timeout_ms.has_value()) {
    const DWORD connect_ms =
        ClampTimeoutMsToDword(*request.connect_timeout_ms);
    if (!SetRequestDwordOption(raw_request, WINHTTP_OPTION_RESOLVE_TIMEOUT,
                               connect_ms,
                               "WinHttpSetOption (resolve timeout)",
                               &outcome) ||
        !SetRequestDwordOption(raw_request, WINHTTP_OPTION_CONNECT_TIMEOUT,
                               connect_ms,
                               "WinHttpSetOption (connect timeout)",
                               &outcome)) {
      return outcome;
    }
  }
  if (request.send_timeout_ms.has_value()) {
    const DWORD send_ms = ClampTimeoutMsToDword(*request.send_timeout_ms);
    if (!SetRequestDwordOption(raw_request, WINHTTP_OPTION_SEND_TIMEOUT,
                               send_ms, "WinHttpSetOption (send timeout)",
                               &outcome)) {
      return outcome;
    }
  }
  if (request.receive_timeout_ms.has_value()) {
    const DWORD receive_ms =
        ClampTimeoutMsToDword(*request.receive_timeout_ms);
    if (!SetRequestDwordOption(raw_request, WINHTTP_OPTION_RECEIVE_TIMEOUT,
                               receive_ms,
                               "WinHttpSetOption (receive timeout)",
                               &outcome)) {
      return outcome;
    }
  }

  if (request.allow_bad_certificates && request.parsed_url.is_https) {
    const DWORD sec_flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA |
                            SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                            SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                            SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
    if (!SetRequestDwordOption(raw_request, WINHTTP_OPTION_SECURITY_FLAGS,
                               sec_flags, "WinHttpSetOption (security flags)",
                               &outcome)) {
      return outcome;
    }
  }

  outcome.ok = true;
  return outcome;
}

void WinHttpTransport::Shutdown() { session_manager_.Shutdown(); }

TurboHttpResponse WinHttpTransport::Execute(
    const ValidatedWinHttpRequest& request,
    RequestContext& ctx) {
  // Check cancellation BEFORE acquiring session/connection so pre-cancelled
  // requests do not trigger SessionConfigurator or lock registration.
  if (ctx.is_cancelled.load()) {
    return MakeCancelResponse();
  }

  std::string session_configurator_error;
  DWORD connect_win32_error = ERROR_SUCCESS;
  auto h_connect = session_manager_.AcquireConnection(
      request.parsed_url.host, request.parsed_url.port,
      &session_configurator_error, &connect_win32_error);
  if (h_connect == nullptr || h_connect->handle == nullptr) {
    if (ctx.is_cancelled.load()) {
      return MakeCancelResponse();
    }
    if (!session_configurator_error.empty()) {
      return MakeErrorResponse("unknown", session_configurator_error);
    }
    return MakeWinHttpError(ctx, RequestPhase::kConnecting, "WinHttpConnect",
                            connect_win32_error);
  }

  if (ctx.is_cancelled.load()) {
    return MakeCancelResponse();
  }

  std::wstring custom_method_w;
  const LPCWSTR method_w = ResolveMethodWide(request.method, &custom_method_w);
  const DWORD open_flags =
      request.parsed_url.is_https ? WINHTTP_FLAG_SECURE : 0;
  HINTERNET raw_request = WinHttpOpenRequest(
      h_connect->handle, method_w, request.parsed_url.path_and_query.c_str(),
      nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, open_flags);
  if (raw_request == nullptr) {
    return MakeWinHttpError(ctx, RequestPhase::kConnecting,
                            "WinHttpOpenRequest", GetLastError());
  }

  if (ctx.is_cancelled.load()) {
    WinHttpCloseHandle(raw_request);
    return MakeCancelResponse();
  }

  // Configure request handle (including user request configurator) BEFORE
  // registering it on RequestContext so concurrent Cancel() cannot close
  // raw_request out from under the callback.
  const ConfigureRequestOutcome prep =
      PrepareRequestHandle(raw_request, request, method_w);
  if (!prep.ok) {
    WinHttpCloseHandle(raw_request);
    if (ctx.is_cancelled.load()) {
      return MakeCancelResponse();
    }
    if (prep.configurator_failed) {
      return MakeErrorResponse("unknown", prep.error_message);
    }
    return MakeWinHttpError(ctx, RequestPhase::kConnecting, prep.failed_api,
                            prep.win32_error);
  }

  if (!ctx.SetRequestHandle(raw_request)) {
    return MakeCancelResponse();
  }
  // Never reference raw_request directly after registration; all WinHTTP calls
  // borrow the handle through ctx.WithRequestHandle to prevent ABA/UAC.
  raw_request = nullptr;

  const DWORD total_body_len =
      request.body.has_value() ? static_cast<DWORD>(request.body->size()) : 0;

  // Send -> WriteBody -> ReceiveResponse loop supporting 307/308 body resend
  // via ERROR_WINHTTP_RESEND_REQUEST.
  RequestPhase phase = RequestPhase::kConnecting;
  for (int attempt = 0;; ++attempt) {
    // Phase 1: Connect & send request headers
    phase = RequestPhase::kConnecting;
    const LPCWSTR headers_ptr =
        (attempt == 0 && !request.formatted_headers.empty())
            ? request.formatted_headers.c_str()
            : WINHTTP_NO_ADDITIONAL_HEADERS;
    const DWORD headers_len =
        (attempt == 0) ? static_cast<DWORD>(request.formatted_headers.size())
                       : 0;
    BOOL send_ok = FALSE;
    DWORD send_err = ERROR_SUCCESS;
    if (!ctx.WithRequestHandle([&](HINTERNET h) {
          send_ok = WinHttpSendRequest(h, headers_ptr, headers_len,
                                       WINHTTP_NO_REQUEST_DATA, 0,
                                       total_body_len, 0);
          if (!send_ok) {
            send_err = GetLastError();
          }
        })) {
      return MakeCancelResponse();
    }
    if (!send_ok) {
      return MakeWinHttpError(ctx, phase, "WinHttpSendRequest", send_err);
    }

    // Phase 2: Send request body (handling partial writes safely)
    if (total_body_len > 0) {
      phase = RequestPhase::kSendingBody;
      DWORD write_err = ERROR_SUCCESS;
      if (!WriteAllRequestBody(
              *request.body, ctx,
              [&ctx, &write_err](const uint8_t* data, DWORD len,
                                 DWORD* bytes_written) -> bool {
                BOOL write_ok = FALSE;
                if (!ctx.WithRequestHandle([&](HINTERNET h) {
                      write_ok = WinHttpWriteData(h, data, len, bytes_written);
                      if (!write_ok) {
                        write_err = GetLastError();
                      }
                    })) {
                  write_err = ERROR_WINHTTP_OPERATION_CANCELLED;
                  return false;
                }
                return write_ok != FALSE;
              },
              &write_err)) {
        return MakeWinHttpError(ctx, phase, "WinHttpWriteData", write_err);
      }
    }

    // Phase 3: Receive response headers
    phase = RequestPhase::kReceiving;
    BOOL recv_ok = FALSE;
    DWORD recv_err = ERROR_SUCCESS;
    if (!ctx.WithRequestHandle([&](HINTERNET h) {
          recv_ok = WinHttpReceiveResponse(h, nullptr);
          if (!recv_ok) {
            recv_err = GetLastError();
          }
        })) {
      return MakeCancelResponse();
    }
    if (recv_ok) {
      break;
    }
    if (recv_err == ERROR_WINHTTP_RESEND_REQUEST && !ctx.is_cancelled.load() &&
        attempt < kMaxResendAttempts) {
      continue;
    }
    return MakeWinHttpError(ctx, phase, "WinHttpReceiveResponse", recv_err);
  }

  DWORD status_code = 0;
  DWORD status_code_size = sizeof(status_code);
  BOOL status_ok = FALSE;
  DWORD status_err = ERROR_SUCCESS;
  if (!ctx.WithRequestHandle([&](HINTERNET h) {
        status_ok = WinHttpQueryHeaders(
            h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &status_code_size,
            WINHTTP_NO_HEADER_INDEX);
        if (!status_ok) {
          status_err = GetLastError();
        }
      })) {
    return MakeCancelResponse();
  }
  if (!status_ok) {
    return MakeWinHttpError(ctx, phase, "WinHttpQueryHeaders (status code)",
                            status_err);
  }

  wchar_t status_text_stack[kStatusTextStackChars];
  std::wstring status_text_heap;
  std::string status_message;
  if (!ctx.WithRequestHandle([&](HINTERNET h) {
        status_message = WideToUtf8(QueryWinHttpHeaderString(
            h, WINHTTP_QUERY_STATUS_TEXT, status_text_stack,
            static_cast<DWORD>(sizeof(status_text_stack)), &status_text_heap));
      })) {
    return MakeCancelResponse();
  }

  wchar_t raw_headers_stack[kRawHeadersStackChars];
  std::wstring raw_headers_heap;
  DWORD headers_err = ERROR_SUCCESS;
  std::wstring_view raw_headers_view;
  if (!ctx.WithRequestHandle([&](HINTERNET h) {
        raw_headers_view = QueryWinHttpHeaderString(
            h, WINHTTP_QUERY_RAW_HEADERS_CRLF, raw_headers_stack,
            static_cast<DWORD>(sizeof(raw_headers_stack)), &raw_headers_heap,
            &headers_err);
      })) {
    return MakeCancelResponse();
  }
  if (headers_err != ERROR_SUCCESS) {
    return MakeWinHttpError(ctx, phase, "WinHttpQueryHeaders (raw headers)",
                            headers_err);
  }

  std::optional<int64_t> content_length;
  flutter::EncodableMap parsed_headers =
      ParseRawHttpHeaders(raw_headers_view, &content_length);

  // Exclude bodyless responses (HEAD / 1xx / 204 / 304) from stage-1
  // Content-Length pre-validation.
  const bool is_bodyless_response =
      request.method == "HEAD" ||
      (status_code >= 100 && status_code < 200) || status_code == 204 ||
      status_code == 304;
  const std::optional<int64_t> stage1_content_length =
      is_bodyless_response ? std::nullopt : content_length;

  // Phase 4: Read response body directly without intermediate chunk copies
  DWORD read_win32_err = ERROR_SUCCESS;
  ReadBodyResult read_result = ReadResponseBodyDirect(
      stage1_content_length, request.max_response_bytes, ctx,
      [&ctx, &read_win32_err](uint8_t* dst, DWORD max_len,
                              DWORD* bytes_read) -> bool {
        BOOL read_ok = FALSE;
        if (!ctx.WithRequestHandle([&](HINTERNET h) {
              read_ok = WinHttpReadData(h, dst, max_len, bytes_read);
              if (!read_ok) {
                read_win32_err = GetLastError();
              }
            })) {
          read_win32_err = ERROR_WINHTTP_OPERATION_CANCELLED;
          return false;
        }
        return read_ok != FALSE;
      });

  if (!read_result.ok) {
    if (!read_result.error_code.empty()) {
      return MakeErrorResponse(read_result.error_code,
                               read_result.error_message);
    }
    return MakeWinHttpError(ctx, phase, "WinHttpReadData", read_win32_err);
  }

  TurboHttpResponse response;
  response.set_status_code(static_cast<int64_t>(status_code));
  response.set_status_message(status_message);
  response.set_headers(parsed_headers);
  response.set_body(read_result.body);
  return response;
}

// static
bool WinHttpTransport::WriteAllRequestBody(const std::vector<uint8_t>& body,
                                           const RequestContext& ctx,
                                           const WriteDataFn& write_fn,
                                           DWORD* out_win32_error) {
  if (body.size() > static_cast<size_t>(MAXDWORD)) {
    if (out_win32_error != nullptr) {
      *out_win32_error = ERROR_INVALID_PARAMETER;
    }
    return false;
  }

  size_t offset = 0;
  while (offset < body.size()) {
    if (ctx.is_cancelled.load()) {
      if (out_win32_error != nullptr) {
        *out_win32_error = ERROR_WINHTTP_OPERATION_CANCELLED;
      }
      return false;
    }

    const DWORD remaining = static_cast<DWORD>(body.size() - offset);
    DWORD bytes_written = 0;
    if (!write_fn(body.data() + offset, remaining, &bytes_written)) {
      return false;
    }
    if (bytes_written == 0 || bytes_written > remaining) {
      if (out_win32_error != nullptr) {
        *out_win32_error = ERROR_WINHTTP_CONNECTION_ERROR;
      }
      return false;
    }
    offset += bytes_written;
  }

  return true;
}

// static
ReadBodyResult WinHttpTransport::ReadResponseBodyDirect(
    std::optional<int64_t> content_length,
    std::optional<int64_t> max_response_bytes,
    const RequestContext& ctx,
    const ReadDataFn& read_fn) {
  ReadBodyResult result;

  const std::optional<int64_t> safe_max =
      max_response_bytes.has_value()
          ? std::optional<int64_t>(std::max<int64_t>(0, *max_response_bytes))
          : std::nullopt;

  // Step 1: Verify Content-Length before reading body
  if (safe_max.has_value() && content_length.has_value() &&
      *content_length > *safe_max) {
    return MakeReadError(
        "maxResponseBytesExceeded",
        "Response Content-Length (" + std::to_string(*content_length) +
            " bytes) exceeded maxResponseBytes limit (" +
            std::to_string(*safe_max) + " bytes)");
  }

  // Reserve initial capacity bounded by a small chunk ceiling so an untrusted
  // Content-Length header cannot force megabytes of upfront allocation.
  int64_t reserve_size = kInitialUnknownBodyBytes;
  if (content_length.has_value() && *content_length > 0) {
    reserve_size = std::min<int64_t>(*content_length, kMaxInitialReserveBytes);
  }
  if (safe_max.has_value()) {
    const int64_t capped_max =
        (*safe_max < (std::numeric_limits<int64_t>::max)()) ? (*safe_max + 1)
                                                            : *safe_max;
    reserve_size = std::min<int64_t>(reserve_size, capped_max);
  }
  result.body.reserve(static_cast<size_t>(std::max<int64_t>(1, reserve_size)));

  size_t total_read = 0;
  for (;;) {
    if (ctx.is_cancelled.load()) {
      return MakeReadError("cancel", "Request was cancelled.");
    }

    if (total_read == result.body.capacity()) {
      const size_t grown =
          ComputeNextBufferSize(result.body.capacity(), safe_max);
      if (grown <= result.body.capacity()) {
        return MakeReadError("unknown", "Response buffer size limit exceeded.");
      }
      result.body.reserve(grown);
    }

    DWORD to_read = static_cast<DWORD>(
        std::min<size_t>(result.body.capacity() - total_read,
                         static_cast<size_t>(kReadBufferSizeBytes)));
    if (safe_max.has_value()) {
      const int64_t remaining_allowed =
          *safe_max - static_cast<int64_t>(total_read);
      if (remaining_allowed < static_cast<int64_t>(to_read)) {
        to_read = static_cast<DWORD>(remaining_allowed + 1);
      }
    }

    result.body.resize(total_read + static_cast<size_t>(to_read));

    DWORD bytes_read = 0;
    if (!read_fn(result.body.data() + total_read, to_read, &bytes_read)) {
      return ReadBodyResult{};
    }
    if (bytes_read > to_read) {
      return MakeReadError("unknown",
                           "Read callback reported more bytes than requested.");
    }
    if (bytes_read == 0) {
      break;
    }

    total_read += static_cast<size_t>(bytes_read);
    if (safe_max.has_value() && static_cast<int64_t>(total_read) > *safe_max) {
      return MakeReadError(
          "maxResponseBytesExceeded",
          "Response body (" + std::to_string(total_read) +
              " bytes) exceeded maxResponseBytes limit (" +
              std::to_string(*safe_max) + " bytes)");
    }
  }

  if (ctx.is_cancelled.load()) {
    return MakeReadError("cancel", "Request was cancelled.");
  }

  result.body.resize(total_read);
  result.ok = true;
  return result;
}

}  // namespace flutter_turbo_fetch
