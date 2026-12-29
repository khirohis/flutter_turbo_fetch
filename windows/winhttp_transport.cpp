#include "winhttp_transport.h"

#include <algorithm>
#include <climits>
#include <condition_variable>
#include <exception>
#include <limits>
#include <memory>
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

void FinalizeBeforeArming(AsyncExecutionHooks& hooks,
                          TurboHttpResponse response) {
  if (hooks.on_unregister) {
    hooks.on_unregister();
  }
  auto on_complete = std::move(hooks.on_complete);
  auto on_finished = std::move(hooks.on_finished);
  if (on_complete) {
    on_complete(std::move(response));
  }
  on_complete = nullptr;
  if (on_finished) {
    on_finished(/*exit_callback_thread=*/false);
  }
}

// Per-request asynchronous WinHTTP state machine pinned via
// WINHTTP_OPTION_CONTEXT_VALUE until WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING.
struct AsyncRequestOperation
    : public std::enable_shared_from_this<AsyncRequestOperation> {
  AsyncRequestOperation(ValidatedWinHttpRequest req,
                        std::shared_ptr<RequestContext> request_ctx,
                        std::shared_ptr<ScopedWinHttpHandle> conn_handle,
                        AsyncExecutionHooks exec_hooks)
      : request(std::move(req)),
        ctx(std::move(request_ctx)),
        h_connect(std::move(conn_handle)),
        hooks(std::move(exec_hooks)) {}

  void SetTerminalResponseAndClose(TurboHttpResponse response) {
    {
      std::lock_guard<std::mutex> lock(op_mutex);
      if (!terminal_set) {
        terminal_set = true;
        final_response = std::move(response);
      }
    }
    ctx->CloseRequestHandle();
  }

  void StartSendAttempt() {
    phase = RequestPhase::kConnecting;
    DWORD body_err = ERROR_SUCCESS;
    const std::vector<uint8_t>* body_ptr =
        request.body.has_value() ? &(*request.body) : nullptr;
    if (!body_writer.Reset(body_ptr, &body_err)) {
      SetTerminalResponseAndClose(MakeWinHttpError(
          *ctx, RequestPhase::kConnecting, "WinHttpSendRequest", body_err));
      return;
    }

    const DWORD total_body_len =
        (body_ptr != nullptr) ? static_cast<DWORD>(body_ptr->size()) : 0;
    const LPCWSTR headers_ptr =
        (attempt == 0 && !request.formatted_headers.empty())
            ? request.formatted_headers.c_str()
            : WINHTTP_NO_ADDITIONAL_HEADERS;
    const DWORD headers_len =
        (attempt == 0) ? static_cast<DWORD>(request.formatted_headers.size())
                       : 0;

    BOOL send_ok = FALSE;
    DWORD send_err = ERROR_SUCCESS;
    if (!ctx->WithRequestHandle([&](HINTERNET h) {
          send_ok = WinHttpSendRequest(h, headers_ptr, headers_len,
                                       WINHTTP_NO_REQUEST_DATA, 0,
                                       total_body_len, context_value);
          if (!send_ok) {
            send_err = GetLastError();
          }
        })) {
      SetTerminalResponseAndClose(MakeCancelResponse());
      return;
    }
    if (!send_ok) {
      if (send_err == ERROR_WINHTTP_RESEND_REQUEST && !ctx->is_cancelled.load() &&
          attempt < kMaxResendAttempts) {
        ++attempt;
        StartSendAttempt();
        return;
      }
      SetTerminalResponseAndClose(MakeWinHttpError(
          *ctx, RequestPhase::kConnecting, "WinHttpSendRequest", send_err));
    }
  }

  void SubmitNextWrite() {
    if (ctx->is_cancelled.load()) {
      SetTerminalResponseAndClose(MakeCancelResponse());
      return;
    }

    const uint8_t* data = nullptr;
    DWORD len = 0;
    body_writer.NextChunk(&data, &len);

    BOOL write_ok = FALSE;
    DWORD write_err = ERROR_SUCCESS;
    if (!ctx->WithRequestHandle([&](HINTERNET h) {
          // Asynchronous WinHttpWriteData requires lpdwNumberOfBytesWritten=NULL.
          write_ok = WinHttpWriteData(h, data, len, nullptr);
          if (!write_ok) {
            write_err = GetLastError();
          }
        })) {
      SetTerminalResponseAndClose(MakeCancelResponse());
      return;
    }
    if (!write_ok) {
      SetTerminalResponseAndClose(MakeWinHttpError(
          *ctx, RequestPhase::kSendingBody, "WinHttpWriteData", write_err));
    }
  }

  void SubmitReceiveResponse() {
    if (ctx->is_cancelled.load()) {
      SetTerminalResponseAndClose(MakeCancelResponse());
      return;
    }

    phase = RequestPhase::kReceiving;
    BOOL recv_ok = FALSE;
    DWORD recv_err = ERROR_SUCCESS;
    if (!ctx->WithRequestHandle([&](HINTERNET h) {
          recv_ok = WinHttpReceiveResponse(h, nullptr);
          if (!recv_ok) {
            recv_err = GetLastError();
          }
        })) {
      SetTerminalResponseAndClose(MakeCancelResponse());
      return;
    }
    if (!recv_ok) {
      if (recv_err == ERROR_WINHTTP_RESEND_REQUEST &&
          !ctx->is_cancelled.load() && attempt < kMaxResendAttempts) {
        ++attempt;
        StartSendAttempt();
        return;
      }
      SetTerminalResponseAndClose(MakeWinHttpError(
          *ctx, RequestPhase::kReceiving, "WinHttpReceiveResponse", recv_err));
    }
  }

  void HandleHeadersAvailable() {
    if (ctx->is_cancelled.load()) {
      SetTerminalResponseAndClose(MakeCancelResponse());
      return;
    }

    DWORD queried_status_code = 0;
    DWORD status_code_size = sizeof(queried_status_code);
    BOOL status_ok = FALSE;
    DWORD status_err = ERROR_SUCCESS;
    if (!ctx->WithRequestHandle([&](HINTERNET h) {
          status_ok = WinHttpQueryHeaders(
              h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
              WINHTTP_HEADER_NAME_BY_INDEX, &queried_status_code,
              &status_code_size, WINHTTP_NO_HEADER_INDEX);
          if (!status_ok) {
            status_err = GetLastError();
          }
        })) {
      SetTerminalResponseAndClose(MakeCancelResponse());
      return;
    }
    if (!status_ok) {
      SetTerminalResponseAndClose(
          MakeWinHttpError(*ctx, RequestPhase::kReceiving,
                           "WinHttpQueryHeaders (status code)", status_err));
      return;
    }
    status_code = queried_status_code;

    wchar_t status_text_stack[kStatusTextStackChars];
    std::wstring status_text_heap;
    if (!ctx->WithRequestHandle([&](HINTERNET h) {
          status_message = WideToUtf8(QueryWinHttpHeaderString(
              h, WINHTTP_QUERY_STATUS_TEXT, status_text_stack,
              static_cast<DWORD>(sizeof(status_text_stack)),
              &status_text_heap));
        })) {
      SetTerminalResponseAndClose(MakeCancelResponse());
      return;
    }

    wchar_t raw_headers_stack[kRawHeadersStackChars];
    std::wstring raw_headers_heap;
    DWORD headers_err = ERROR_SUCCESS;
    std::wstring_view raw_headers_view;
    if (!ctx->WithRequestHandle([&](HINTERNET h) {
          raw_headers_view = QueryWinHttpHeaderString(
              h, WINHTTP_QUERY_RAW_HEADERS_CRLF, raw_headers_stack,
              static_cast<DWORD>(sizeof(raw_headers_stack)), &raw_headers_heap,
              &headers_err);
        })) {
      SetTerminalResponseAndClose(MakeCancelResponse());
      return;
    }
    if (headers_err != ERROR_SUCCESS) {
      SetTerminalResponseAndClose(
          MakeWinHttpError(*ctx, RequestPhase::kReceiving,
                           "WinHttpQueryHeaders (raw headers)", headers_err));
      return;
    }

    std::optional<int64_t> content_length;
    parsed_headers = ParseRawHttpHeaders(raw_headers_view, &content_length);

    // Exclude bodyless responses (HEAD / 1xx / 204 / 304) from stage-1
    // Content-Length pre-validation.
    const bool is_bodyless_response =
        request.method == "HEAD" ||
        (status_code >= 100 && status_code < 200) || status_code == 204 ||
        status_code == 304;
    const std::optional<int64_t> stage1_content_length =
        is_bodyless_response ? std::nullopt : content_length;

    std::string err_code;
    std::string err_msg;
    if (!body_reader.Initialize(stage1_content_length,
                                request.max_response_bytes, &err_code,
                                &err_msg)) {
      SetTerminalResponseAndClose(MakeErrorResponse(err_code, err_msg));
      return;
    }

    SubmitNextRead();
  }

  void SubmitNextRead() {
    if (ctx->is_cancelled.load()) {
      SetTerminalResponseAndClose(MakeCancelResponse());
      return;
    }

    uint8_t* dst = nullptr;
    DWORD to_read = 0;
    std::string err_code;
    std::string err_msg;
    if (!body_reader.PrepareNextRead(&dst, &to_read, &err_code, &err_msg)) {
      SetTerminalResponseAndClose(MakeErrorResponse(err_code, err_msg));
      return;
    }
    last_read_requested = to_read;

    BOOL read_ok = FALSE;
    DWORD read_err = ERROR_SUCCESS;
    if (!ctx->WithRequestHandle([&](HINTERNET h) {
          // Asynchronous WinHttpReadData requires lpdwNumberOfBytesRead=NULL.
          read_ok = WinHttpReadData(h, dst, to_read, nullptr);
          if (!read_ok) {
            read_err = GetLastError();
          }
        })) {
      SetTerminalResponseAndClose(MakeCancelResponse());
      return;
    }
    if (!read_ok) {
      SetTerminalResponseAndClose(MakeWinHttpError(
          *ctx, RequestPhase::kReceiving, "WinHttpReadData", read_err));
    }
  }

  void HandleReadComplete(DWORD bytes_read) {
    std::string err_code;
    std::string err_msg;
    const DirectBodyReader::StepStatus step = body_reader.OnReadComplete(
        last_read_requested, bytes_read, &err_code, &err_msg);
    if (step == DirectBodyReader::StepStatus::kError) {
      // maxResponseBytesExceeded takes precedence over cancel.
      SetTerminalResponseAndClose(MakeErrorResponse(err_code, err_msg));
      return;
    }
    if (ctx->is_cancelled.load()) {
      SetTerminalResponseAndClose(MakeCancelResponse());
      return;
    }
    if (step == DirectBodyReader::StepStatus::kCompleted) {
      TurboHttpResponse response;
      response.set_status_code(static_cast<int64_t>(status_code));
      response.set_status_message(std::move(status_message));
      response.set_headers(std::move(parsed_headers));
      response.set_body(body_reader.TakeBody());
      SetTerminalResponseAndClose(std::move(response));
      return;
    }
    SubmitNextRead();
  }

  void HandleRequestError(const WINHTTP_ASYNC_RESULT* async_res) {
    const DWORD dw_err =
        (async_res != nullptr) ? async_res->dwError : ERROR_INTERNAL_ERROR;
    const DWORD_PTR api_id = (async_res != nullptr) ? async_res->dwResult : 0;

    RequestPhase err_phase = phase;
    const char* api_label = "WinHttpAsyncRequest";
    switch (api_id) {
      case API_SEND_REQUEST:
        err_phase = RequestPhase::kConnecting;
        api_label = "WinHttpSendRequest";
        break;
      case API_WRITE_DATA:
        err_phase = RequestPhase::kSendingBody;
        api_label = "WinHttpWriteData";
        break;
      case API_RECEIVE_RESPONSE:
        err_phase = RequestPhase::kReceiving;
        api_label = "WinHttpReceiveResponse";
        break;
      case API_READ_DATA:
        err_phase = RequestPhase::kReceiving;
        api_label = "WinHttpReadData";
        break;
      default:
        break;
    }

    if (dw_err == ERROR_WINHTTP_RESEND_REQUEST && !ctx->is_cancelled.load() &&
        attempt < kMaxResendAttempts) {
      ++attempt;
      StartSendAttempt();
      return;
    }

    SetTerminalResponseAndClose(
        MakeWinHttpError(*ctx, err_phase, api_label, dw_err));
  }

  static void CALLBACK StatusCallback(HINTERNET /*h_internet*/,
                                      DWORD_PTR context,
                                      DWORD status,
                                      LPVOID status_info,
                                      DWORD status_info_len) {
    if (context == 0) {
      return;
    }

    auto* holder =
        reinterpret_cast<std::shared_ptr<AsyncRequestOperation>*>(context);
    std::shared_ptr<AsyncRequestOperation> op = *holder;

    if (op->hooks.on_callback_enter) {
      op->hooks.on_callback_enter();
    }
    struct CallbackExitGuard {
      std::function<void()> on_exit;
      ~CallbackExitGuard() {
        if (on_exit) {
          on_exit();
        }
      }
    } exit_guard{op->hooks.on_callback_exit};

    if (status == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING) {
      // HANDLE_CLOSING is guaranteed by WinHTTP to be the final callback on
      // this handle; release the pinned context holder now while local |op|
      // keeps state alive through completion delivery.
      delete holder;

      TurboHttpResponse response;
      {
        std::lock_guard<std::mutex> lock(op->op_mutex);
        if (op->terminal_set) {
          response = std::move(op->final_response);
        } else if (op->ctx->is_cancelled.load()) {
          response = MakeCancelResponse();
        } else {
          response = MakeErrorResponse(
              "unknown", "WinHTTP request handle closed unexpectedly.");
        }
      }

      // Release parent connection handle reference before delivering result.
      op->h_connect.reset();

      if (op->hooks.on_unregister) {
        op->hooks.on_unregister();
      }
      auto on_complete = std::move(op->hooks.on_complete);
      auto on_finished = std::move(op->hooks.on_finished);
      op->hooks.on_callback_enter = nullptr;
      op->hooks.on_callback_exit = nullptr;
      op->hooks.on_unregister = nullptr;

      if (on_complete) {
        try {
          on_complete(std::move(response));
        } catch (...) {
          // Never propagate C++ exceptions across the WinHTTP C callback ABI.
        }
      }
      on_complete = nullptr;

      // Disarm separate exit guard and atomically remove this callback thread
      // + signal teardown completion under the executor's mutex so Shutdown()
      // cannot destroy the executor before callback thread tracking finishes.
      exit_guard.on_exit = nullptr;
      if (on_finished) {
        on_finished(/*exit_callback_thread=*/true);
      }
      return;
    }

    try {
      switch (status) {
        case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
          if (op->ctx->is_cancelled.load()) {
            op->SetTerminalResponseAndClose(MakeCancelResponse());
          } else if (op->body_writer.HasRemaining()) {
            op->phase = RequestPhase::kSendingBody;
            op->SubmitNextWrite();
          } else {
            op->SubmitReceiveResponse();
          }
          break;

        case WINHTTP_CALLBACK_STATUS_WRITE_COMPLETE: {
          if (op->ctx->is_cancelled.load()) {
            op->SetTerminalResponseAndClose(MakeCancelResponse());
            break;
          }
          const DWORD bytes_written =
              (status_info != nullptr && status_info_len >= sizeof(DWORD))
                  ? *static_cast<const DWORD*>(status_info)
                  : 0;
          DWORD write_err = ERROR_SUCCESS;
          if (!op->body_writer.OnWriteComplete(bytes_written, &write_err)) {
            op->SetTerminalResponseAndClose(MakeWinHttpError(
                *op->ctx, RequestPhase::kSendingBody, "WinHttpWriteData",
                write_err));
          } else if (op->body_writer.HasRemaining()) {
            op->SubmitNextWrite();
          } else {
            op->SubmitReceiveResponse();
          }
          break;
        }

        case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
          op->HandleHeadersAvailable();
          break;

        case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
          op->HandleReadComplete(status_info_len);
          break;

        case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR:
          op->HandleRequestError(
              static_cast<const WINHTTP_ASYNC_RESULT*>(status_info));
          break;

        default:
          break;
      }
    } catch (const std::exception& e) {
      op->SetTerminalResponseAndClose(MakeErrorResponse("unknown", e.what()));
    } catch (...) {
      op->SetTerminalResponseAndClose(
          MakeErrorResponse("unknown", "Unexpected native runtime exception."));
    }
  }

  ValidatedWinHttpRequest request;
  std::shared_ptr<RequestContext> ctx;
  std::shared_ptr<ScopedWinHttpHandle> h_connect;
  AsyncExecutionHooks hooks;

  DWORD_PTR context_value = 0;
  RequestPhase phase = RequestPhase::kConnecting;
  int attempt = 0;

  DWORD status_code = 0;
  std::string status_message;
  flutter::EncodableMap parsed_headers;

  RequestBodyWriter body_writer;
  DirectBodyReader body_reader;
  DWORD last_read_requested = 0;

  std::mutex op_mutex;
  bool terminal_set = false;
  TurboHttpResponse final_response;
};

}  // namespace

// === RequestBodyWriter ===

bool RequestBodyWriter::Reset(const std::vector<uint8_t>* body,
                              DWORD* out_win32_error) {
  body_ = body;
  offset_ = 0;
  last_requested_ = 0;
  if (body_ != nullptr && body_->size() > static_cast<size_t>(MAXDWORD)) {
    if (out_win32_error != nullptr) {
      *out_win32_error = ERROR_INVALID_PARAMETER;
    }
    return false;
  }
  return true;
}

bool RequestBodyWriter::HasRemaining() const {
  return body_ != nullptr && offset_ < body_->size();
}

void RequestBodyWriter::NextChunk(const uint8_t** out_data, DWORD* out_len) {
  const DWORD remaining = static_cast<DWORD>(body_->size() - offset_);
  last_requested_ = remaining;
  *out_data = body_->data() + offset_;
  *out_len = remaining;
}

bool RequestBodyWriter::OnWriteComplete(DWORD bytes_written,
                                        DWORD* out_win32_error) {
  if (bytes_written == 0 || bytes_written > last_requested_) {
    if (out_win32_error != nullptr) {
      *out_win32_error = ERROR_WINHTTP_CONNECTION_ERROR;
    }
    return false;
  }
  offset_ += static_cast<size_t>(bytes_written);
  last_requested_ = 0;
  return true;
}

// === DirectBodyReader ===

bool DirectBodyReader::Initialize(std::optional<int64_t> content_length,
                                  std::optional<int64_t> max_response_bytes,
                                  std::string* out_error_code,
                                  std::string* out_error_message) {
  safe_max_ = max_response_bytes.has_value()
                  ? std::optional<int64_t>(
                        std::max<int64_t>(0, *max_response_bytes))
                  : std::nullopt;
  body_.clear();
  total_read_ = 0;

  // Step 1: Verify Content-Length before reading body.
  if (safe_max_.has_value() && content_length.has_value() &&
      *content_length > *safe_max_) {
    *out_error_code = "maxResponseBytesExceeded";
    *out_error_message = "Response Content-Length (" +
                         std::to_string(*content_length) +
                         " bytes) exceeded maxResponseBytes limit (" +
                         std::to_string(*safe_max_) + " bytes)";
    return false;
  }

  // Reserve initial capacity bounded by a small chunk ceiling so an untrusted
  // Content-Length header cannot force megabytes of upfront allocation.
  int64_t reserve_size = kInitialUnknownBodyBytes;
  if (content_length.has_value() && *content_length > 0) {
    reserve_size = std::min<int64_t>(*content_length, kMaxInitialReserveBytes);
  }
  if (safe_max_.has_value()) {
    const int64_t capped_max =
        (*safe_max_ < (std::numeric_limits<int64_t>::max)()) ? (*safe_max_ + 1)
                                                             : *safe_max_;
    reserve_size = std::min<int64_t>(reserve_size, capped_max);
  }
  body_.reserve(static_cast<size_t>(std::max<int64_t>(1, reserve_size)));
  return true;
}

bool DirectBodyReader::PrepareNextRead(uint8_t** out_dst,
                                       DWORD* out_to_read,
                                       std::string* out_error_code,
                                       std::string* out_error_message) {
  if (total_read_ == body_.capacity()) {
    const size_t grown = ComputeNextBufferSize(body_.capacity(), safe_max_);
    if (grown <= body_.capacity()) {
      *out_error_code = "unknown";
      *out_error_message = "Response buffer size limit exceeded.";
      return false;
    }
    body_.reserve(grown);
  }

  DWORD to_read = static_cast<DWORD>(
      std::min<size_t>(body_.capacity() - total_read_,
                       static_cast<size_t>(kReadBufferSizeBytes)));
  if (safe_max_.has_value()) {
    const int64_t remaining_allowed =
        *safe_max_ - static_cast<int64_t>(total_read_);
    if (remaining_allowed < static_cast<int64_t>(to_read)) {
      to_read = static_cast<DWORD>(remaining_allowed + 1);
    }
  }

  body_.resize(total_read_ + static_cast<size_t>(to_read));
  *out_dst = body_.data() + total_read_;
  *out_to_read = to_read;
  return true;
}

DirectBodyReader::StepStatus DirectBodyReader::OnReadComplete(
    DWORD requested_len,
    DWORD bytes_read,
    std::string* out_error_code,
    std::string* out_error_message) {
  if (bytes_read > requested_len) {
    *out_error_code = "unknown";
    *out_error_message = "Read callback reported more bytes than requested.";
    return StepStatus::kError;
  }
  if (bytes_read == 0) {
    body_.resize(total_read_);
    return StepStatus::kCompleted;
  }

  total_read_ += static_cast<size_t>(bytes_read);
  if (safe_max_.has_value() && static_cast<int64_t>(total_read_) > *safe_max_) {
    *out_error_code = "maxResponseBytesExceeded";
    *out_error_message = "Response body (" + std::to_string(total_read_) +
                         " bytes) exceeded maxResponseBytes limit (" +
                         std::to_string(*safe_max_) + " bytes)";
    return StepStatus::kError;
  }
  return StepStatus::kContinue;
}

// === WinHttpTransport ===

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
  //    WINHTTP_OPTION_DISABLE_FEATURE is set-only and replaces the full mask.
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

void WinHttpTransport::StartRequest(ValidatedWinHttpRequest request,
                                    std::shared_ptr<RequestContext> ctx,
                                    AsyncExecutionHooks hooks) {
  HINTERNET raw_request = nullptr;
  bool armed = false;
  try {
    // Check cancellation BEFORE acquiring session/connection so pre-cancelled
    // requests do not trigger SessionConfigurator or lock registration.
    if (ctx->is_cancelled.load()) {
      FinalizeBeforeArming(hooks, MakeCancelResponse());
      return;
    }

    std::string session_configurator_error;
    DWORD connect_win32_error = ERROR_SUCCESS;
    auto h_connect = session_manager_.AcquireConnection(
        request.parsed_url.host, request.parsed_url.port,
        &session_configurator_error, &connect_win32_error);
    if (h_connect == nullptr || h_connect->handle == nullptr) {
      if (ctx->is_cancelled.load()) {
        FinalizeBeforeArming(hooks, MakeCancelResponse());
      } else if (!session_configurator_error.empty()) {
        FinalizeBeforeArming(
            hooks, MakeErrorResponse("unknown", session_configurator_error));
      } else {
        FinalizeBeforeArming(
            hooks, MakeWinHttpError(*ctx, RequestPhase::kConnecting,
                                    "WinHttpConnect", connect_win32_error));
      }
      return;
    }

    if (ctx->is_cancelled.load()) {
      FinalizeBeforeArming(hooks, MakeCancelResponse());
      return;
    }

    std::wstring custom_method_w;
    const LPCWSTR method_w =
        ResolveMethodWide(request.method, &custom_method_w);
    const DWORD open_flags =
        request.parsed_url.is_https ? WINHTTP_FLAG_SECURE : 0;
    raw_request = WinHttpOpenRequest(
        h_connect->handle, method_w, request.parsed_url.path_and_query.c_str(),
        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, open_flags);
    if (raw_request == nullptr) {
      FinalizeBeforeArming(
          hooks, MakeWinHttpError(*ctx, RequestPhase::kConnecting,
                                  "WinHttpOpenRequest", GetLastError()));
      return;
    }

    if (ctx->is_cancelled.load()) {
      WinHttpCloseHandle(raw_request);
      raw_request = nullptr;
      FinalizeBeforeArming(hooks, MakeCancelResponse());
      return;
    }

    // Configure request handle (including user RequestConfigurator) BEFORE
    // arming the internal async callback / context and registering the handle.
    const ConfigureRequestOutcome prep =
        PrepareRequestHandle(raw_request, request, method_w);
    if (!prep.ok) {
      WinHttpCloseHandle(raw_request);
      raw_request = nullptr;
      if (ctx->is_cancelled.load()) {
        FinalizeBeforeArming(hooks, MakeCancelResponse());
      } else if (prep.configurator_failed) {
        FinalizeBeforeArming(hooks,
                             MakeErrorResponse("unknown", prep.error_message));
      } else {
        FinalizeBeforeArming(
            hooks, MakeWinHttpError(*ctx, RequestPhase::kConnecting,
                                    prep.failed_api, prep.win32_error));
      }
      return;
    }

    // Re-check cancellation after RequestConfigurator returns so pre-arming
    // cancels close raw_request directly without waiting for HANDLE_CLOSING.
    if (ctx->is_cancelled.load()) {
      WinHttpCloseHandle(raw_request);
      raw_request = nullptr;
      FinalizeBeforeArming(hooks, MakeCancelResponse());
      return;
    }

    auto op = std::make_shared<AsyncRequestOperation>(
        std::move(request), std::move(ctx), std::move(h_connect),
        AsyncExecutionHooks{});
    auto pinned = std::make_unique<std::shared_ptr<AsyncRequestOperation>>(op);
    const DWORD_PTR ctx_val = reinterpret_cast<DWORD_PTR>(pinned.get());
    op->context_value = ctx_val;

    // Enforce internal context value and asynchronous status callback AFTER
    // RequestConfigurator so host hooks cannot break plugin callback ownership.
    if (!WinHttpSetOption(raw_request, WINHTTP_OPTION_CONTEXT_VALUE,
                          const_cast<DWORD_PTR*>(&ctx_val), sizeof(ctx_val))) {
      const DWORD err = GetLastError();
      WinHttpCloseHandle(raw_request);
      raw_request = nullptr;
      FinalizeBeforeArming(
          hooks, MakeWinHttpError(*op->ctx, RequestPhase::kConnecting,
                                  "WinHttpSetOption (context value)", err));
      return;
    }

    if (WinHttpSetStatusCallback(raw_request,
                                 &AsyncRequestOperation::StatusCallback,
                                 WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS |
                                     WINHTTP_CALLBACK_FLAG_HANDLES,
                                 0) == WINHTTP_INVALID_STATUS_CALLBACK) {
      const DWORD err = GetLastError();
      WinHttpCloseHandle(raw_request);
      raw_request = nullptr;
      FinalizeBeforeArming(
          hooks, MakeWinHttpError(*op->ctx, RequestPhase::kConnecting,
                                  "WinHttpSetStatusCallback", err));
      return;
    }

    // Move hooks into |op| only after callback registration succeeds so any
    // pre-arming exception still has intact |hooks| in the catch handler.
    op->hooks = std::move(hooks);
    pinned.release();
    armed = true;

    // Register handle for safe cross-thread cancellation. If Cancel() raced in
    // right before registration, SetRequestHandle closes raw_request and
    // HANDLE_CLOSING will deliver the one-shot cancel response.
    HINTERNET to_register = raw_request;
    raw_request = nullptr;
    if (!op->ctx->SetRequestHandle(to_register)) {
      return;
    }

    op->StartSendAttempt();
  } catch (const std::exception& e) {
    if (!armed) {
      if (raw_request != nullptr) {
        WinHttpCloseHandle(raw_request);
      }
      FinalizeBeforeArming(hooks, MakeErrorResponse("unknown", e.what()));
    }
  } catch (...) {
    if (!armed) {
      if (raw_request != nullptr) {
        WinHttpCloseHandle(raw_request);
      }
      FinalizeBeforeArming(
          hooks,
          MakeErrorResponse("unknown", "Unexpected native runtime exception."));
    }
  }
}

TurboHttpResponse WinHttpTransport::Execute(
    const ValidatedWinHttpRequest& request,
    RequestContext& ctx) {
  std::mutex mtx;
  std::condition_variable cv;
  bool finished = false;
  std::optional<TurboHttpResponse> result_opt;

  // Non-owning shared_ptr is safe because Execute waits until on_finished runs.
  std::shared_ptr<RequestContext> non_owning_ctx(&ctx, [](RequestContext*) {});
  AsyncExecutionHooks hooks;
  hooks.on_complete = [&](TurboHttpResponse response) {
    std::lock_guard<std::mutex> lock(mtx);
    result_opt = std::move(response);
  };
  hooks.on_finished = [&](bool /*exit_callback_thread*/) {
    std::lock_guard<std::mutex> lock(mtx);
    finished = true;
    cv.notify_all();
  };

  StartRequest(request, std::move(non_owning_ctx), std::move(hooks));

  std::unique_lock<std::mutex> lock(mtx);
  cv.wait(lock, [&] { return finished; });
  return result_opt.has_value()
             ? std::move(*result_opt)
             : MakeErrorResponse("unknown", "Missing async response.");
}

// static
bool WinHttpTransport::WriteAllRequestBody(const std::vector<uint8_t>& body,
                                           const RequestContext& ctx,
                                           const WriteDataFn& write_fn,
                                           DWORD* out_win32_error) {
  RequestBodyWriter writer;
  if (!writer.Reset(&body, out_win32_error)) {
    return false;
  }

  while (writer.HasRemaining()) {
    if (ctx.is_cancelled.load()) {
      if (out_win32_error != nullptr) {
        *out_win32_error = ERROR_WINHTTP_OPERATION_CANCELLED;
      }
      return false;
    }

    const uint8_t* data = nullptr;
    DWORD len = 0;
    writer.NextChunk(&data, &len);

    DWORD bytes_written = 0;
    if (!write_fn(data, len, &bytes_written)) {
      return false;
    }
    if (!writer.OnWriteComplete(bytes_written, out_win32_error)) {
      return false;
    }
  }

  return true;
}

// static
ReadBodyResult WinHttpTransport::ReadResponseBodyDirect(
    std::optional<int64_t> content_length,
    std::optional<int64_t> max_response_bytes,
    const RequestContext& ctx,
    const ReadDataFn& read_fn) {
  DirectBodyReader reader;
  std::string err_code;
  std::string err_msg;
  if (!reader.Initialize(content_length, max_response_bytes, &err_code,
                         &err_msg)) {
    return MakeReadError(err_code, err_msg);
  }

  for (;;) {
    if (ctx.is_cancelled.load()) {
      return MakeReadError("cancel", "Request was cancelled.");
    }

    uint8_t* dst = nullptr;
    DWORD to_read = 0;
    if (!reader.PrepareNextRead(&dst, &to_read, &err_code, &err_msg)) {
      return MakeReadError(err_code, err_msg);
    }

    DWORD bytes_read = 0;
    if (!read_fn(dst, to_read, &bytes_read)) {
      return ReadBodyResult{};
    }

    const DirectBodyReader::StepStatus step =
        reader.OnReadComplete(to_read, bytes_read, &err_code, &err_msg);
    if (step == DirectBodyReader::StepStatus::kError) {
      return MakeReadError(err_code, err_msg);
    }
    if (step == DirectBodyReader::StepStatus::kCompleted) {
      break;
    }
  }

  if (ctx.is_cancelled.load()) {
    return MakeReadError("cancel", "Request was cancelled.");
  }

  ReadBodyResult result;
  result.ok = true;
  result.body = reader.TakeBody();
  return result;
}

}  // namespace flutter_turbo_fetch
