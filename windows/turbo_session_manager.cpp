#include "turbo_session_manager.h"

#include <exception>
#include <utility>

#include "winhttp_configurator_registry.h"

namespace flutter_turbo_fetch {

TurboSessionManager::TurboSessionManager() = default;

TurboSessionManager::~TurboSessionManager() { Shutdown(); }

HINTERNET TurboSessionManager::EnsureSessionLocked(
    std::string* out_configurator_error) {
  if (out_configurator_error != nullptr) {
    out_configurator_error->clear();
  }
  if (session_handle_ != nullptr) {
    return session_handle_;
  }

  DWORD winhttp_open_error = ERROR_SUCCESS;
  {
    WinHttpConfiguratorRegistry::SessionInitializationScope init_scope;

    HINTERNET candidate = WinHttpOpen(
        L"flutter_turbo_fetch/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (candidate == nullptr) {
      candidate = WinHttpOpen(
          L"flutter_turbo_fetch/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
          WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (candidate == nullptr) {
      winhttp_open_error = GetLastError();
    } else {
      DWORD http2_flag = WINHTTP_PROTOCOL_FLAG_HTTP2;
      WinHttpSetOption(candidate, WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL,
                       &http2_flag, sizeof(http2_flag));

      DWORD decompress_flags =
          WINHTTP_DECOMPRESSION_FLAG_GZIP | WINHTTP_DECOMPRESSION_FLAG_DEFLATE;
      WinHttpSetOption(candidate, WINHTTP_OPTION_DECOMPRESSION,
                       &decompress_flags, sizeof(decompress_flags));

      // Apply legacy default timeouts (60s resolve/connect, 30s send/receive)
      // before invoking the session configurator so unset per-request timeouts
      // preserve backward-compatible defaults while remaining overridable.
      WinHttpSetTimeouts(candidate, 60000, 60000, 30000, 30000);

      const auto& entry = init_scope.entry();
      bool hook_ok = true;
      std::string hook_error;
      if (entry.fn != nullptr) {
        try {
          hook_ok = entry.fn(candidate, entry.user_data);
          if (!hook_ok) {
            hook_error =
                "WinHTTP session configurator returned false during session "
                "initialization.";
          }
        } catch (const std::exception& e) {
          hook_ok = false;
          hook_error =
              std::string("WinHTTP session configurator threw an exception: ") +
              e.what();
        } catch (...) {
          hook_ok = false;
          hook_error =
              "WinHTTP session configurator threw an unknown exception.";
        }
      }

      if (!hook_ok) {
        WinHttpCloseHandle(candidate);
        if (out_configurator_error != nullptr) {
          *out_configurator_error = std::move(hook_error);
        }
        return nullptr;
      }

      session_handle_ = candidate;
      init_scope.MarkSucceeded();
      return session_handle_;
    }
  }

  SetLastError(winhttp_open_error);
  return nullptr;
}

HINTERNET TurboSessionManager::AcquireSession(
    std::string* out_configurator_error) {
  std::lock_guard<std::mutex> lock(mutex_);
  return EnsureSessionLocked(out_configurator_error);
}

std::shared_ptr<ScopedWinHttpHandle> TurboSessionManager::AcquireConnection(
    std::wstring_view host,
    INTERNET_PORT port,
    std::string* out_configurator_error) {
  std::lock_guard<std::mutex> lock(mutex_);

  HINTERNET session = EnsureSessionLocked(out_configurator_error);
  if (session == nullptr) {
    return nullptr;
  }

  auto it = connection_cache_.find(ConnectionKeyView{host, port});
  if (it != connection_cache_.end()) {
    return it->second;
  }

  ConnectionKey key{std::wstring(host), port};
  HINTERNET h_connect = WinHttpConnect(session, key.host.c_str(), port, 0);
  if (h_connect == nullptr) {
    return nullptr;
  }

  if (connection_cache_.size() >= kMaxCachedConnections &&
      !connection_order_.empty()) {
    connection_cache_.erase(connection_order_.front());
    connection_order_.pop_front();
  }

  auto handle = std::make_shared<ScopedWinHttpHandle>(h_connect);
  connection_order_.push_back(key);
  connection_cache_.emplace(std::move(key), handle);
  return handle;
}

void TurboSessionManager::Shutdown() {
  std::lock_guard<std::mutex> lock(mutex_);
  connection_cache_.clear();
  connection_order_.clear();
  if (session_handle_ != nullptr) {
    WinHttpCloseHandle(session_handle_);
    session_handle_ = nullptr;
  }
}

bool TurboSessionManager::IsShutdown() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return session_handle_ == nullptr;
}

size_t TurboSessionManager::CachedConnectionCount() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return connection_cache_.size();
}

}  // namespace flutter_turbo_fetch
