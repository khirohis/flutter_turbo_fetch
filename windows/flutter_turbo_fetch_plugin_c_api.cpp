#include "include/flutter_turbo_fetch/flutter_turbo_fetch_plugin_c_api.h"

#include <flutter/plugin_registrar_windows.h>

#include "flutter_turbo_fetch_plugin.h"
#include "winhttp_configurator_registry.h"

void FlutterTurboFetchPluginCApiRegisterWithRegistrar(
    FlutterDesktopPluginRegistrarRef registrar) {
  flutter_turbo_fetch::FlutterTurboFetchPlugin::RegisterWithRegistrar(
      flutter::PluginRegistrarManager::GetInstance()
          ->GetRegistrar<flutter::PluginRegistrarWindows>(registrar));
}

TurboWinHttpStatus FlutterTurboFetchWinHttpSetSessionConfigurator(
    TurboWinHttpSessionConfigurator configurator,
    void* user_data) {
  return flutter_turbo_fetch::WinHttpConfiguratorRegistry::
      SetSessionConfigurator(configurator, user_data);
}

TurboWinHttpStatus FlutterTurboFetchWinHttpSetRequestConfigurator(
    TurboWinHttpRequestConfigurator configurator,
    void* user_data) {
  return flutter_turbo_fetch::WinHttpConfiguratorRegistry::
      SetRequestConfigurator(configurator, user_data);
}

