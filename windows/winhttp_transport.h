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
  int active_calls = 0;
  std::atomic<bool> is_cancelled{false};

  bool SetRequestHandle(HINTERNET handle) {
    bool rejected = false;
    {
      std::lock_guard<std::mutex> lock(handle_mutex);
      if (is_cancelled.load()) {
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

  template <typename Fn>
  bool WithRequestHandle(Fn&& fn) {
    HINTERNET handle = nullptr;
    {
      std::lock_guard<std::mutex> lock(handle_mutex);
      if (is_cancelled.load() || h_request == nullptr) {
        return false;
      }
      handle = h_request;
      ++active_calls;
    }
    struct ActiveCallGuard {
      RequestContext* ctx;
      ~ActiveCallGuard() {
        std::lock_guard<std::mutex> lock(ctx->handle_mutex);
        --ctx->active_calls;
      }
    } guard{this};

    fn(handle);
    return true;
  }

  void CloseRequestHandle() {
    HINTERNET to_close = nullptr;
    {
      std::lock_guard<std::mutex> lock(handle_mutex);
      to_close = h_request;
      h_request = nullptr;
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
      to_close = h_request;
      h_request = nullptr;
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

  // Executes a single validated HTTP request synchronously via WinHTTP.
  TurboHttpResponse Execute(const ValidatedWinHttpRequest& request,
                            RequestContext& ctx);

  // Shuts down cached connections and the shared WinHTTP session handle.
  void Shutdown();

  // Writes the entire request body via write_fn, handling partial writes and
  // cancellation between chunks.
  static bool WriteAllRequestBody(const std::vector<uint8_t>& body,
                                  const RequestContext& ctx,
                                  const WriteDataFn& write_fn,
                                  DWORD* out_win32_error);

  // Reads the response body directly into the result buffer without
  // intermediate chunk copies, enforcing maxResponseBytes and cancellation.
  static ReadBodyResult ReadResponseBodyDirect(
      std::optional<int64_t> content_length,
      std::optional<int64_t> max_response_bytes,
      const RequestContext& ctx,
      const ReadDataFn& read_fn);

  // Applies default stateless autologon policy, the registered request
  // configurator, and mandatory plugin request constraints (cookie disable,
  // explicit per-phase timeouts, followRedirects=false, deprecated
  // allowBadCertificates=true) to raw_request before handle registration.
  static ConfigureRequestOutcome PrepareRequestHandle(
      HINTERNET raw_request,
      const ValidatedWinHttpRequest& request,
      LPCWSTR method_w);

 private:
  TurboSessionManager session_manager_;
};

}  // namespace flutter_turbo_fetch

#endif  // FLUTTER_PLUGIN_WINHTTP_TRANSPORT_H_
