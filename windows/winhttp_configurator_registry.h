#ifndef FLUTTER_PLUGIN_WINHTTP_CONFIGURATOR_REGISTRY_H_
#define FLUTTER_PLUGIN_WINHTTP_CONFIGURATOR_REGISTRY_H_

#include "include/flutter_turbo_fetch/flutter_turbo_fetch_plugin_c_api.h"

namespace flutter_turbo_fetch {

struct WinHttpSessionConfiguratorEntry {
  TurboWinHttpSessionConfigurator fn = nullptr;
  void* user_data = nullptr;
};

struct WinHttpRequestConfiguratorEntry {
  TurboWinHttpRequestConfigurator fn = nullptr;
  void* user_data = nullptr;
};

// Process-lifetime registry for Windows WinHTTP configurator callbacks.
// Enforces fail-closed one-way locking once the first WinHTTP session succeeds.
class WinHttpConfiguratorRegistry {
 public:
  class SessionInitializationScope {
   public:
    SessionInitializationScope();
    ~SessionInitializationScope();

    SessionInitializationScope(const SessionInitializationScope&) = delete;
    SessionInitializationScope& operator=(const SessionInitializationScope&) =
        delete;

    const WinHttpSessionConfiguratorEntry& entry() const { return entry_; }
    void MarkSucceeded() { succeeded_ = true; }

   private:
    WinHttpSessionConfiguratorEntry entry_;
    bool succeeded_ = false;
  };

  static TurboWinHttpStatus SetSessionConfigurator(
      TurboWinHttpSessionConfigurator configurator,
      void* user_data);

  static TurboWinHttpStatus SetRequestConfigurator(
      TurboWinHttpRequestConfigurator configurator,
      void* user_data);

  static WinHttpSessionConfiguratorEntry BeginSessionInitialization();
  static void FinishSessionInitialization(bool succeeded);

  static WinHttpRequestConfiguratorEntry GetRequestConfigurator();
  static bool IsInitialized();

  // Internal test-only reset hook (never exposed in the public C API header).
  static void ResetForTesting();
};

}  // namespace flutter_turbo_fetch

#endif  // FLUTTER_PLUGIN_WINHTTP_CONFIGURATOR_REGISTRY_H_
