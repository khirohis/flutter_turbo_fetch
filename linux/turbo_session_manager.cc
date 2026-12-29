#include "turbo_session_manager.h"

#include <mutex>

#include "curl_configurator_registry.h"

namespace flutter_turbo_fetch {

namespace {

// Process-lifetime one-shot libcurl global initialization.
// curl_global_cleanup() is intentionally never called on plugin teardown
// because libcurl forbids calling it while any other thread in the process is
// running (e.g., Flutter Engine / GTK / Dart VM / host app threads).
struct GlobalCurlInitState {
  std::mutex mutex;
  bool initialized = false;
};

GlobalCurlInitState& GetGlobalCurlInitState() {
  static GlobalCurlInitState* state = new GlobalCurlInitState();
  return *state;
}

bool EnsureCurlGlobalInit() {
  GlobalCurlInitState& state = GetGlobalCurlInitState();
  std::lock_guard<std::mutex> lock(state.mutex);
  if (state.initialized) {
    return true;
  }
  if (curl_global_init(CURL_GLOBAL_ALL) != CURLE_OK) {
    return false;
  }
  state.initialized = true;
  return true;
}

}  // namespace

TurboSessionManager::TurboSessionManager() = default;

TurboSessionManager::~TurboSessionManager() { Shutdown(); }

void TurboSessionManager::InitializeMultiHandleLocked() {
  if (multi_handle_ != nullptr) {
    return;
  }

  CurlConfiguratorRegistry::MultiInitializationScope init_scope;
  if (!EnsureCurlGlobalInit()) {
    return;
  }

  CURLM* candidate = curl_multi_init();
  if (candidate == nullptr) {
    return;
  }

  // Enable HTTP/2 stream multiplexing and bound the idle connection cache on
  // the single event-loop multi handle.
  curl_multi_setopt(candidate, CURLMOPT_PIPELINING, CURLPIPE_MULTIPLEX);
  curl_multi_setopt(candidate, CURLMOPT_MAXCONNECTS, kMaxCachedConnections);
  multi_handle_ = candidate;
  is_shutdown_ = false;
  init_scope.MarkSucceeded();
}

CURLM* TurboSessionManager::AcquireMultiHandle() {
  std::lock_guard<std::mutex> lock(mutex_);

  if (multi_handle_ == nullptr || is_shutdown_) {
    InitializeMultiHandleLocked();
  }

  return multi_handle_;
}

void TurboSessionManager::Wakeup() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (multi_handle_ != nullptr && !is_shutdown_) {
    curl_multi_wakeup(multi_handle_);
  }
}

void TurboSessionManager::Shutdown() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (multi_handle_ != nullptr) {
    curl_multi_cleanup(multi_handle_);
    multi_handle_ = nullptr;
  }
  is_shutdown_ = true;
}

bool TurboSessionManager::IsShutdown() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return is_shutdown_;
}

}  // namespace flutter_turbo_fetch
