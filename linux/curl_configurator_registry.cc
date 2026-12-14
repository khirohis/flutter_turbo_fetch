#include "curl_configurator_registry.h"

#include <curl/curl.h>

#include <mutex>
#include <type_traits>

static_assert(std::is_same_v<CURL*, TurboCurlHandle>,
              "TurboCurlHandle must be identical to libcurl CURL*.");

namespace flutter_turbo_fetch {

namespace {

struct RegistryState {
  std::mutex mutex;
  TurboCurlRequestConfigurator request_configurator = nullptr;
  void* request_user_data = nullptr;
  bool initialized = false;
  int in_flight_init_count = 0;
  int in_flight_config_count = 0;
};

RegistryState& GetRegistryState() {
  static RegistryState* state = new RegistryState();
  return *state;
}

}  // namespace

CurlConfiguratorRegistry::MultiInitializationScope::MultiInitializationScope() {
  CurlConfiguratorRegistry::BeginMultiInitialization();
}

CurlConfiguratorRegistry::MultiInitializationScope::
    ~MultiInitializationScope() {
  CurlConfiguratorRegistry::FinishMultiInitialization(succeeded_);
}

CurlConfiguratorRegistry::RequestConfigurationScope::RequestConfigurationScope()
    : entry_(CurlConfiguratorRegistry::BeginRequestConfiguration()) {}

CurlConfiguratorRegistry::RequestConfigurationScope::
    ~RequestConfigurationScope() {
  CurlConfiguratorRegistry::FinishRequestConfiguration();
}

// static
TurboCurlStatus CurlConfiguratorRegistry::SetRequestConfigurator(
    TurboCurlRequestConfigurator configurator,
    void* user_data) {
  if (configurator == nullptr && user_data != nullptr) {
    return kTurboCurlInvalidArgument;
  }

  RegistryState& state = GetRegistryState();
  std::lock_guard<std::mutex> lock(state.mutex);
  if (state.initialized || state.in_flight_init_count > 0 ||
      state.in_flight_config_count > 0) {
    return kTurboCurlAlreadyInitialized;
  }
  state.request_configurator = configurator;
  state.request_user_data = user_data;
  return kTurboCurlOk;
}

// static
void CurlConfiguratorRegistry::BeginMultiInitialization() {
  RegistryState& state = GetRegistryState();
  std::lock_guard<std::mutex> lock(state.mutex);
  ++state.in_flight_init_count;
}

// static
void CurlConfiguratorRegistry::FinishMultiInitialization(bool succeeded) {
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
CurlRequestConfiguratorEntry
CurlConfiguratorRegistry::BeginRequestConfiguration() {
  RegistryState& state = GetRegistryState();
  std::lock_guard<std::mutex> lock(state.mutex);
  ++state.in_flight_config_count;
  return CurlRequestConfiguratorEntry{state.request_configurator,
                                      state.request_user_data};
}

// static
void CurlConfiguratorRegistry::FinishRequestConfiguration() {
  RegistryState& state = GetRegistryState();
  std::lock_guard<std::mutex> lock(state.mutex);
  if (state.in_flight_config_count > 0) {
    --state.in_flight_config_count;
  }
}

// static
CurlRequestConfiguratorEntry
CurlConfiguratorRegistry::GetRequestConfigurator() {
  RegistryState& state = GetRegistryState();
  std::lock_guard<std::mutex> lock(state.mutex);
  return CurlRequestConfiguratorEntry{state.request_configurator,
                                      state.request_user_data};
}

// static
bool CurlConfiguratorRegistry::IsInitialized() {
  RegistryState& state = GetRegistryState();
  std::lock_guard<std::mutex> lock(state.mutex);
  return state.initialized;
}

// static
void CurlConfiguratorRegistry::ResetForTesting() {
  RegistryState& state = GetRegistryState();
  std::lock_guard<std::mutex> lock(state.mutex);
  state.request_configurator = nullptr;
  state.request_user_data = nullptr;
  state.initialized = false;
  state.in_flight_init_count = 0;
  state.in_flight_config_count = 0;
}

}  // namespace flutter_turbo_fetch
