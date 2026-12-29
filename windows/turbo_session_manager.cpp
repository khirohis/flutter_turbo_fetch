#include "turbo_session_manager.h"

#include <exception>
#include <utility>

#include "winhttp_configurator_registry.h"

namespace flutter_turbo_fetch {

TurboSessionManager::TurboSessionManager() = default;

TurboSessionManager::~TurboSessionManager() { Shutdown(); }

// static
std::wstring TurboSessionManager::NormalizeAsciiHostLower(
    std::wstring_view host) {
  std::wstring normalized;
  normalized.reserve(host.size());
  for (wchar_t wc : host) {
    if (wc >= L'A' && wc <= L'Z') {
      normalized.push_back(static_cast<wchar_t>(wc + (L'a' - L'A')));
    } else {
      normalized.push_back(wc);
    }
  }
  return normalized;
}

HINTERNET TurboSessionManager::EnsureSession(
    std::string* out_configurator_error,
    DWORD* out_win32_error) {
  if (out_configurator_error != nullptr) {
    out_configurator_error->clear();
  }
  if (out_win32_error != nullptr) {
    *out_win32_error = ERROR_SUCCESS;
  }

  uint64_t start_shutdown_epoch = 0;
  std::shared_ptr<InitAttempt> current_attempt;
  {
    std::unique_lock<std::mutex> lock(mutex_);
    if (session_handle_ != nullptr) {
      return session_handle_;
    }

    if (active_init_ != nullptr) {
      if (init_thread_id_ == std::this_thread::get_id()) {
        if (out_configurator_error != nullptr) {
          *out_configurator_error =
              "Reentrant WinHTTP session acquisition from inside session "
              "configurator is not supported.";
        }
        return nullptr;
      }

      std::shared_ptr<InitAttempt> awaited = active_init_;
      ++init_waiter_count_;
      struct WaiterCountGuard {
        size_t* count;
        ~WaiterCountGuard() { --(*count); }
      } waiter_guard{&init_waiter_count_};

      init_cv_.wait(lock, [&] { return awaited->done; });
      if (awaited->succeeded) {
        if (session_handle_ != nullptr) {
          return session_handle_;
        }
        // Session was shut down after the awaited attempt succeeded.
        if (out_win32_error != nullptr) {
          *out_win32_error = ERROR_WINHTTP_SHUTDOWN;
        }
        SetLastError(ERROR_WINHTTP_SHUTDOWN);
        return nullptr;
      }
      if (out_configurator_error != nullptr) {
        *out_configurator_error = awaited->configurator_error;
      }
      if (out_win32_error != nullptr) {
        *out_win32_error = awaited->win32_error;
      }
      if (awaited->win32_error != ERROR_SUCCESS) {
        SetLastError(awaited->win32_error);
      }
      return nullptr;
    }

    current_attempt = std::make_shared<InitAttempt>();
    active_init_ = current_attempt;
    init_thread_id_ = std::this_thread::get_id();
    start_shutdown_epoch = shutdown_epoch_;
  }

  // Perform WinHTTP session creation and SessionConfigurator outside mutex_
  // so reentrant calls (registration, Shutdown, or acquisition) never deadlock.
  // Keep init_scope alive across the final epoch check so the registry only
  // locks irreversibly once a usable session is published (and ~init_scope
  // still runs outside mutex_ to preserve lock ordering).
  HINTERNET candidate = nullptr;
  HINTERNET discarded_candidate = nullptr;
  HINTERNET result_session = nullptr;
  DWORD win32_error = ERROR_SUCCESS;
  std::string configurator_error;
  bool init_succeeded = false;

  struct AttemptAbortGuard {
    TurboSessionManager* self;
    std::shared_ptr<InitAttempt> attempt;
    HINTERNET* candidate_ptr;
    bool committed = false;

    ~AttemptAbortGuard() {
      if (committed) {
        return;
      }
      if (candidate_ptr != nullptr && *candidate_ptr != nullptr) {
        WinHttpCloseHandle(*candidate_ptr);
        *candidate_ptr = nullptr;
      }
      std::lock_guard<std::mutex> lock(self->mutex_);
      attempt->succeeded = false;
      attempt->win32_error = ERROR_NOT_ENOUGH_MEMORY;
      attempt->done = true;
      if (self->active_init_ == attempt) {
        self->active_init_.reset();
        self->init_thread_id_ = std::thread::id{};
      }
      self->init_cv_.notify_all();
    }
  } abort_guard{this, current_attempt, &candidate, false};

  {
    WinHttpConfiguratorRegistry::SessionInitializationScope init_scope;

    candidate = WinHttpOpen(L"flutter_turbo_fetch/1.0",
                            WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS,
                            WINHTTP_FLAG_ASYNC);
    if (candidate == nullptr) {
      candidate = WinHttpOpen(L"flutter_turbo_fetch/1.0",
                              WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS,
                              WINHTTP_FLAG_ASYNC);
    }

    if (candidate == nullptr) {
      win32_error = GetLastError();
      configurator_error = "WinHttpOpen failed (error " +
                           std::to_string(win32_error) + ").";
    } else {
      // HTTP/2 is best-effort (allows automatic fallback to HTTP/1.1).
      DWORD http2_flag = WINHTTP_PROTOCOL_FLAG_HTTP2;
      WinHttpSetOption(candidate, WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL,
                       &http2_flag, sizeof(http2_flag));

      DWORD decompress_flags =
          WINHTTP_DECOMPRESSION_FLAG_GZIP | WINHTTP_DECOMPRESSION_FLAG_DEFLATE;
      bool options_ok = true;
      if (!WinHttpSetOption(candidate, WINHTTP_OPTION_DECOMPRESSION,
                            &decompress_flags, sizeof(decompress_flags))) {
        win32_error = GetLastError();
        configurator_error =
            "Failed to configure WinHTTP transparent decompression.";
        options_ok = false;
      } else if (!WinHttpSetTimeouts(candidate, 60000, 60000, 30000, 30000)) {
        win32_error = GetLastError();
        configurator_error =
            "Failed to configure WinHTTP default session timeouts.";
        options_ok = false;
      }

      if (!options_ok) {
        WinHttpCloseHandle(candidate);
        candidate = nullptr;
      } else {
        const auto& entry = init_scope.entry();
        bool hook_ok = true;
        if (entry.fn != nullptr) {
          try {
            hook_ok = entry.fn(candidate, entry.user_data);
            if (!hook_ok) {
              configurator_error =
                  "WinHTTP session configurator returned false during session "
                  "initialization.";
            }
          } catch (const std::exception& e) {
            hook_ok = false;
            configurator_error =
                std::string(
                    "WinHTTP session configurator threw an exception: ") +
                e.what();
          } catch (...) {
            hook_ok = false;
            configurator_error =
                "WinHTTP session configurator threw an unknown exception.";
          }
        }

        if (!hook_ok) {
          WinHttpCloseHandle(candidate);
          candidate = nullptr;
        } else {
          init_succeeded = true;
        }
      }
    }

    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (init_succeeded && candidate != nullptr) {
        if (shutdown_epoch_ != start_shutdown_epoch) {
          // Shutdown occurred concurrently/reentrantly during initialization;
          // discard candidate without locking the configurator registry.
          discarded_candidate = candidate;
          candidate = nullptr;
          init_succeeded = false;
          win32_error = ERROR_WINHTTP_SHUTDOWN;
        } else {
          session_handle_ = candidate;
          candidate = nullptr;
          result_session = session_handle_;
          init_scope.MarkSucceeded();
        }
      }

      current_attempt->succeeded = init_succeeded;
      current_attempt->win32_error = win32_error;
      current_attempt->configurator_error = configurator_error;
      current_attempt->done = true;

      if (active_init_ == current_attempt) {
        active_init_.reset();
        init_thread_id_ = std::thread::id{};
      }
      abort_guard.committed = true;
      init_cv_.notify_all();
    }
  }  // ~SessionInitializationScope commits lock state outside mutex_.

  if (discarded_candidate != nullptr) {
    WinHttpCloseHandle(discarded_candidate);
  }

  if (result_session != nullptr) {
    return result_session;
  }

  if (out_configurator_error != nullptr) {
    *out_configurator_error = std::move(configurator_error);
  }
  if (out_win32_error != nullptr) {
    *out_win32_error = win32_error;
  }
  if (win32_error != ERROR_SUCCESS) {
    SetLastError(win32_error);
  }
  return nullptr;
}

HINTERNET TurboSessionManager::AcquireSession(
    std::string* out_configurator_error,
    DWORD* out_win32_error) {
  return EnsureSession(out_configurator_error, out_win32_error);
}

std::shared_ptr<ScopedWinHttpHandle> TurboSessionManager::AcquireConnection(
    std::wstring_view host,
    INTERNET_PORT port,
    std::string* out_configurator_error,
    DWORD* out_win32_error) {
  if (out_configurator_error != nullptr) {
    out_configurator_error->clear();
  }
  if (out_win32_error != nullptr) {
    *out_win32_error = ERROR_SUCCESS;
  }

  HINTERNET session = EnsureSession(out_configurator_error, out_win32_error);
  if (session == nullptr) {
    return nullptr;
  }

  std::wstring normalized_host = NormalizeAsciiHostLower(host);
  DWORD connect_error = ERROR_SUCCESS;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (session_handle_ == nullptr) {
      connect_error = ERROR_WINHTTP_SHUTDOWN;
    } else {
      auto it =
          connection_cache_.find(ConnectionKeyView{normalized_host, port});
      if (it != connection_cache_.end()) {
        return it->second;
      }

      HINTERNET h_connect =
          WinHttpConnect(session_handle_, normalized_host.c_str(), port, 0);
      if (h_connect == nullptr) {
        connect_error = GetLastError();
      } else {
        // Wrap handle in RAII immediately so allocation failures never leak.
        auto owned = std::make_unique<ScopedWinHttpHandle>(h_connect);
        std::shared_ptr<ScopedWinHttpHandle> handle(std::move(owned));
        ConnectionKey key{std::move(normalized_host), port};
        connection_order_.push_back(key);
        try {
          connection_cache_.emplace(std::move(key), handle);
        } catch (...) {
          connection_order_.pop_back();
          throw;
        }
        while (connection_cache_.size() > kMaxCachedConnections &&
               !connection_order_.empty()) {
          connection_cache_.erase(connection_order_.front());
          connection_order_.pop_front();
        }
        return handle;
      }
    }
  }

  if (out_win32_error != nullptr) {
    *out_win32_error = connect_error;
  }
  SetLastError(connect_error);
  return nullptr;
}

void TurboSessionManager::Shutdown() {
  std::lock_guard<std::mutex> lock(mutex_);
  ++shutdown_epoch_;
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

size_t TurboSessionManager::InitWaiterCount() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return init_waiter_count_;
}

}  // namespace flutter_turbo_fetch
