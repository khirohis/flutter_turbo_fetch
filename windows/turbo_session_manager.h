#ifndef FLUTTER_PLUGIN_TURBO_SESSION_MANAGER_H_
#define FLUTTER_PLUGIN_TURBO_SESSION_MANAGER_H_

#include <windows.h>
#include <winhttp.h>

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace flutter_turbo_fetch {

struct ScopedWinHttpHandle {
  explicit ScopedWinHttpHandle(HINTERNET h = nullptr) : handle(h) {}
  ~ScopedWinHttpHandle() {
    if (handle != nullptr) {
      WinHttpCloseHandle(handle);
    }
  }
  ScopedWinHttpHandle(const ScopedWinHttpHandle&) = delete;
  ScopedWinHttpHandle& operator=(const ScopedWinHttpHandle&) = delete;

  HINTERNET handle = nullptr;
};

class TurboSessionManager {
 public:
  static constexpr size_t kMaxCachedConnections = 64;

  TurboSessionManager();
  ~TurboSessionManager();

  TurboSessionManager(const TurboSessionManager&) = delete;
  TurboSessionManager& operator=(const TurboSessionManager&) = delete;

  // Acquires the shared asynchronous WinHTTP session handle
  // (WINHTTP_FLAG_ASYNC) configured with HTTP/2 multiplexing and OS default
  // connection limits.
  // Concurrent callers share a single-flight initialization attempt; the
  // registered SessionConfigurator runs outside the internal mutex.
  // Automatically recreates the session if previously shut down.
  HINTERNET AcquireSession(std::string* out_configurator_error = nullptr,
                           DWORD* out_win32_error = nullptr);

  // Acquires a cached WinHttpConnect handle for the given (host, port) origin
  // (ASCII hostname case-normalized), creating and caching a new one if absent.
  // Populates out_configurator_error or out_win32_error on failure.
  std::shared_ptr<ScopedWinHttpHandle> AcquireConnection(
      std::wstring_view host,
      INTERNET_PORT port,
      std::string* out_configurator_error = nullptr,
      DWORD* out_win32_error = nullptr);

  // Closes cached connection handles and the shared WinHTTP session handle.
  void Shutdown();

  bool IsShutdown() const;
  size_t CachedConnectionCount() const;
  size_t InitWaiterCount() const;

 private:
  struct ConnectionKey {
    std::wstring host;
    INTERNET_PORT port = 0;
  };

  struct ConnectionKeyView {
    std::wstring_view host;
    INTERNET_PORT port = 0;
  };

  struct ConnectionKeyLess {
    using is_transparent = void;

    static bool Compare(std::wstring_view lhs_host,
                        INTERNET_PORT lhs_port,
                        std::wstring_view rhs_host,
                        INTERNET_PORT rhs_port) {
      if (lhs_port != rhs_port) {
        return lhs_port < rhs_port;
      }
      return lhs_host < rhs_host;
    }

    bool operator()(const ConnectionKey& a, const ConnectionKey& b) const {
      return Compare(a.host, a.port, b.host, b.port);
    }
    bool operator()(const ConnectionKey& a, const ConnectionKeyView& b) const {
      return Compare(a.host, a.port, b.host, b.port);
    }
    bool operator()(const ConnectionKeyView& a, const ConnectionKey& b) const {
      return Compare(a.host, a.port, b.host, b.port);
    }
  };

  struct InitAttempt {
    bool done = false;
    bool succeeded = false;
    DWORD win32_error = ERROR_SUCCESS;
    std::string configurator_error;
  };

  static std::wstring NormalizeAsciiHostLower(std::wstring_view host);

  HINTERNET EnsureSession(std::string* out_configurator_error,
                          DWORD* out_win32_error);

  mutable std::mutex mutex_;
  std::condition_variable init_cv_;
  HINTERNET session_handle_ = nullptr;
  std::shared_ptr<InitAttempt> active_init_;
  std::thread::id init_thread_id_{};
  size_t init_waiter_count_ = 0;
  uint64_t shutdown_epoch_ = 0;

  std::map<ConnectionKey,
           std::shared_ptr<ScopedWinHttpHandle>,
           ConnectionKeyLess>
      connection_cache_;
  std::deque<ConnectionKey> connection_order_;
};

}  // namespace flutter_turbo_fetch

#endif  // FLUTTER_PLUGIN_TURBO_SESSION_MANAGER_H_
