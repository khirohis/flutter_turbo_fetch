#ifndef FLUTTER_PLUGIN_WINHTTP_TRANSPORT_H_
#define FLUTTER_PLUGIN_WINHTTP_TRANSPORT_H_

#include <windows.h>
#include <winhttp.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "messages.g.h"
#include "turbo_session_manager.h"
#include "winhttp_helpers.h"

namespace flutter_turbo_fetch {

struct RequestContext {
  std::mutex handle_mutex;
  HINTERNET h_request = nullptr;
  int active_api_calls = 0;
  bool close_requested = false;
  std::atomic<bool> is_cancelled{false};

  bool SetRequestHandle(HINTERNET handle) {
    bool rejected = false;
    {
      std::lock_guard<std::mutex> lock(handle_mutex);
      if (is_cancelled.load() || close_requested) {
        rejected = true;
      } else {
        h_request = handle;
      }
    }
    if (rejected) {
      if (handle != nullptr) {
        WinHttpCloseHandle(handle);
      }
      return false;
    }
    return true;
  }

  // Borrows h_request for a non-blocking WinHTTP API submission while
  // preventing concurrent WinHttpCloseHandle (ABA / Use-After-Close).
  // If Cancel() or CloseRequestHandle() arrived during fn(handle), the
  // deferred WinHttpCloseHandle executes outside handle_mutex on scope exit.
  template <typename Fn>
  bool WithRequestHandle(Fn&& fn) {
    HINTERNET handle = nullptr;
    {
      std::lock_guard<std::mutex> lock(handle_mutex);
      if (is_cancelled.load() || close_requested || h_request == nullptr) {
        return false;
      }
      handle = h_request;
      ++active_api_calls;
    }
    struct ActiveCallGuard {
      RequestContext* ctx;
      ~ActiveCallGuard() {
        HINTERNET to_close = nullptr;
        {
          std::lock_guard<std::mutex> lock(ctx->handle_mutex);
          --ctx->active_api_calls;
          if (ctx->active_api_calls == 0 && ctx->close_requested &&
              ctx->h_request != nullptr) {
            to_close = ctx->h_request;
            ctx->h_request = nullptr;
          }
        }
        if (to_close != nullptr) {
          WinHttpCloseHandle(to_close);
        }
      }
    } guard{this};

    fn(handle);
    return true;
  }

  void CloseRequestHandle() {
    HINTERNET to_close = nullptr;
    {
      std::lock_guard<std::mutex> lock(handle_mutex);
      close_requested = true;
      if (active_api_calls == 0 && h_request != nullptr) {
        to_close = h_request;
        h_request = nullptr;
      }
    }
    if (to_close != nullptr) {
      WinHttpCloseHandle(to_close);
    }
  }

  void Cancel() {
    HINTERNET to_close = nullptr;
    {
      std::lock_guard<std::mutex> lock(handle_mutex);
      is_cancelled.store(true);
      close_requested = true;
      if (active_api_calls == 0 && h_request != nullptr) {
        to_close = h_request;
        h_request = nullptr;
      }
    }
    if (to_close != nullptr) {
      WinHttpCloseHandle(to_close);
    }
  }
};

struct ReadBodyResult {
  bool ok = false;
  std::vector<uint8_t> body;
  std::string error_code;
  std::string error_message;
};

struct ConfigureRequestOutcome {
  bool ok = false;
  bool configurator_failed = false;
  const char* failed_api = nullptr;
  DWORD win32_error = ERROR_SUCCESS;
  std::string error_message;
};

struct AsyncExecutionHooks {
  // Invoked when entering / exiting a WinHTTP status callback thread so the
  // executor can track callback threads for reentrant Shutdown() safety.
  std::function<void()> on_callback_enter;
  std::function<void()> on_callback_exit;
  // Invoked once before user completion to unregister the request context.
  std::function<void()> on_unregister;
  // Invoked once outside internal locks with the final TurboHttpResponse.
  std::function<void(TurboHttpResponse)> on_complete;
  // Invoked once after HANDLE_CLOSING (or immediate pre-arming failure) once
  // user completion has finished. If |exit_callback_thread| is true, also
  // decrements the callback thread count atomically before notifying Shutdown.
  std::function<void(bool exit_callback_thread)> on_finished;
};

// Shared incremental request body writer used by both the asynchronous WinHTTP
// state machine and unit tests.
class RequestBodyWriter {
 public:
  bool Reset(const std::vector<uint8_t>* body, DWORD* out_win32_error);
  bool HasRemaining() const;
  void NextChunk(const uint8_t** out_data, DWORD* out_len);
  bool OnWriteComplete(DWORD bytes_written, DWORD* out_win32_error);

 private:
  const std::vector<uint8_t>* body_ = nullptr;
  size_t offset_ = 0;
  DWORD last_requested_ = 0;
};

// Shared direct-to-buffer response body accumulator enforcing bounded upfront
// reservation and two-stage maxResponseBytes validation. Used by both the
// asynchronous WinHTTP state machine and unit tests.
class DirectBodyReader {
 public:
  enum class StepStatus {
    kContinue,
    kCompleted,
    kError,
  };

  bool Initialize(std::optional<int64_t> content_length,
                  std::optional<int64_t> max_response_bytes,
                  std::string* out_error_code,
                  std::string* out_error_message);

  bool PrepareNextRead(uint8_t** out_dst,
                       DWORD* out_to_read,
                       std::string* out_error_code,
                       std::string* out_error_message);

  StepStatus OnReadComplete(DWORD requested_len,
                            DWORD bytes_read,
                            std::string* out_error_code,
                            std::string* out_error_message);

  std::vector<uint8_t> TakeBody() { return std::move(body_); }

 private:
  std::optional<int64_t> safe_max_;
  std::vector<uint8_t> body_;
  size_t total_read_ = 0;
};

class WinHttpTransport {
 public:
  using WriteDataFn =
      std::function<bool(const uint8_t* data, DWORD len, DWORD* bytes_written)>;
  using ReadDataFn =
      std::function<bool(uint8_t* dst, DWORD max_len, DWORD* bytes_read)>;

  WinHttpTransport() = default;
  ~WinHttpTransport() = default;

  WinHttpTransport(const WinHttpTransport&) = delete;
  WinHttpTransport& operator=(const WinHttpTransport&) = delete;

  // Starts a validated HTTP request asynchronously via WINHTTP_FLAG_ASYNC.
  // Acquires session/connection and prepares the handle on the calling worker
  // thread, then drives all network I/O via WinHTTP's status callback.
  void StartRequest(ValidatedWinHttpRequest request,
                    std::shared_ptr<RequestContext> ctx,
                    AsyncExecutionHooks hooks);

  // Synchronous test convenience wrapper around StartRequest().
  TurboHttpResponse Execute(const ValidatedWinHttpRequest& request,
                            RequestContext& ctx);

  // Shuts down cached connections and the shared WinHTTP session handle.
  void Shutdown();

  // Drives RequestBodyWriter synchronously via write_fn for unit testing.
  static bool WriteAllRequestBody(const std::vector<uint8_t>& body,
                                  const RequestContext& ctx,
                                  const WriteDataFn& write_fn,
                                  DWORD* out_win32_error);

  // Drives DirectBodyReader synchronously via read_fn for unit testing.
  static ReadBodyResult ReadResponseBodyDirect(
      std::optional<int64_t> content_length,
      std::optional<int64_t> max_response_bytes,
      const RequestContext& ctx,
      const ReadDataFn& read_fn);

  // Applies default stateless autologon policy, the registered request
  // configurator, and mandatory plugin request constraints (cookie disable,
  // explicit per-phase timeouts, followRedirects=false, deprecated
  // allowBadCertificates=true) to raw_request before callback/handle arming.
  static ConfigureRequestOutcome PrepareRequestHandle(
      HINTERNET raw_request,
      const ValidatedWinHttpRequest& request,
      LPCWSTR method_w);

 private:
  TurboSessionManager session_manager_;
};

}  // namespace flutter_turbo_fetch

#endif  // FLUTTER_PLUGIN_WINHTTP_TRANSPORT_H_
