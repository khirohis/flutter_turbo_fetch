#ifndef FLUTTER_PLUGIN_CURL_CONFIGURATOR_REGISTRY_H_
#define FLUTTER_PLUGIN_CURL_CONFIGURATOR_REGISTRY_H_

#include "include/flutter_turbo_fetch/flutter_turbo_fetch_plugin.h"

namespace flutter_turbo_fetch {

struct CurlRequestConfiguratorEntry {
  TurboCurlRequestConfigurator fn = nullptr;
  void* user_data = nullptr;
};

// Process-lifetime registry for Linux libcurl request configurator callbacks.
// Enforces fail-closed one-way locking once the first CURLM handle succeeds.
class CurlConfiguratorRegistry {
 public:
  class MultiInitializationScope {
   public:
    MultiInitializationScope();
    ~MultiInitializationScope();

    MultiInitializationScope(const MultiInitializationScope&) = delete;
    MultiInitializationScope& operator=(const MultiInitializationScope&) =
        delete;

    void MarkSucceeded() { succeeded_ = true; }

   private:
    bool succeeded_ = false;
  };

  class RequestConfigurationScope {
   public:
    RequestConfigurationScope();
    ~RequestConfigurationScope();

    RequestConfigurationScope(const RequestConfigurationScope&) = delete;
    RequestConfigurationScope& operator=(const RequestConfigurationScope&) =
        delete;

    const CurlRequestConfiguratorEntry& entry() const { return entry_; }

   private:
    CurlRequestConfiguratorEntry entry_;
  };

  static TurboCurlStatus SetRequestConfigurator(
      TurboCurlRequestConfigurator configurator,
      void* user_data);

  static void BeginMultiInitialization();
  static void FinishMultiInitialization(bool succeeded);

  static CurlRequestConfiguratorEntry BeginRequestConfiguration();
  static void FinishRequestConfiguration();

  static CurlRequestConfiguratorEntry GetRequestConfigurator();
  static bool IsInitialized();

  // Internal test-only reset hook (never exposed in the public C API header).
  static void ResetForTesting();
};

}  // namespace flutter_turbo_fetch

#endif  // FLUTTER_PLUGIN_CURL_CONFIGURATOR_REGISTRY_H_
