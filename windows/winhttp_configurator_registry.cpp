#include "winhttp_configurator_registry.h"

#include <windows.h>
#include <winhttp.h>

#include <mutex>
#include <type_traits>

static_assert(std::is_same_v<HINTERNET, TurboWinHttpHandle>,
              "TurboWinHttpHandle must be identical to WinHTTP HINTERNET.");

namespace flutter_turbo_fetch {

namespace {

struct RegistryState {
  std::mutex mutex;
  TurboWinHttpSessionConfigurator session_configurator = nullptr;
  void* session_user_data = nullptr;
  TurboWinHttpRequestConfigurator request_configurator = nullptr;
  void* request_user_data = nullptr;
  bool initialized = false;
  int in_flight_init_count = 0;
};

RegistryState& GetRegistryState() {
  static RegistryState* state = new RegistryState();
  return *state;
}

}  // namespace

WinHttpConfiguratorRegistry::SessionInitializationScope::
    SessionInitializationScope()
    : entry_(WinHttpConfiguratorRegistry::BeginSessionInitialization()) {}

WinHttpConfiguratorRegistry::SessionInitializationScope::
    ~SessionInitializationScope() {
  WinHttpConfiguratorRegistry::FinishSessionInitialization(succeeded_);
}

// static
TurboWinHttpStatus WinHttpConfiguratorRegistry::SetSessionConfigurator(
    TurboWinHttpSessionConfigurator configurator,
    void* user_data) {
  if (configurator == nullptr && user_data != nullptr) {
    return kTurboWinHttpInvalidArgument;
  }

  RegistryState& state = GetRegistryState();
  std::lock_guard<std::mutex> lock(state.mutex);
  if (state.initialized || state.in_flight_init_count > 0) {
    return kTurboWinHttpAlreadyInitialized;
  }
  state.session_configurator = configurator;
  state.session_user_data = user_data;
  return kTurboWinHttpOk;
}

// static
TurboWinHttpStatus WinHttpConfiguratorRegistry::SetRequestConfigurator(
    TurboWinHttpRequestConfigurator configurator,
    void* user_data) {
  if (configurator == nullptr && user_data != nullptr) {
    return kTurboWinHttpInvalidArgument;
  }

  RegistryState& state = GetRegistryState();
  std::lock_guard<std::mutex> lock(state.mutex);
  if (state.initialized || state.in_flight_init_count > 0) {
    return kTurboWinHttpAlreadyInitialized;
  }
  state.request_configurator = configurator;
  state.request_user_data = user_data;
  return kTurboWinHttpOk;
}

// static
WinHttpSessionConfiguratorEntry
WinHttpConfiguratorRegistry::BeginSessionInitialization() {
  RegistryState& state = GetRegistryState();
  std::lock_guard<std::mutex> lock(state.mutex);
  ++state.in_flight_init_count;
  return WinHttpSessionConfiguratorEntry{state.session_configurator,
                                         state.session_user_data};
}

// static
void WinHttpConfiguratorRegistry::FinishSessionInitialization(bool succeeded) {
  RegistryState& state = GetRegistryState();
  std::lock_guard<std::mutex> lock(state.mutex);
  if (state.in_flight_init_count > 0) {
    --state.in_flight_init_count;
  }
  if (succeeded) {
    state.initialized = true;
  }
}

// static
WinHttpRequestConfiguratorEntry
WinHttpConfiguratorRegistry::GetRequestConfigurator() {
  RegistryState& state = GetRegistryState();
  std::lock_guard<std::mutex> lock(state.mutex);
  return WinHttpRequestConfiguratorEntry{state.request_configurator,
                                         state.request_user_data};
}

// static
bool WinHttpConfiguratorRegistry::IsInitialized() {
  RegistryState& state = GetRegistryState();
  std::lock_guard<std::mutex> lock(state.mutex);
  return state.initialized;
}

// static
void WinHttpConfiguratorRegistry::ResetForTesting() {
  RegistryState& state = GetRegistryState();
  std::lock_guard<std::mutex> lock(state.mutex);
  state.session_configurator = nullptr;
  state.session_user_data = nullptr;
  state.request_configurator = nullptr;
  state.request_user_data = nullptr;
  state.initialized = false;
  state.in_flight_init_count = 0;
}

}  // namespace flutter_turbo_fetch
