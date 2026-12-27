#include "flutter_turbo_fetch_plugin.h"

#include <flutter/plugin_registrar_windows.h>

#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace flutter_turbo_fetch {

// static
void FlutterTurboFetchPlugin::RegisterWithRegistrar(
    flutter::PluginRegistrarWindows* registrar) {
  flutter::BinaryMessenger* messenger = registrar->messenger();
  auto plugin = std::make_unique<FlutterTurboFetchPlugin>(
      std::make_unique<TurboHttpExecutor>(), messenger);
  TurboFetchHostApi::SetUp(messenger, plugin.get());
  registrar->AddPlugin(std::move(plugin));
}

FlutterTurboFetchPlugin::FlutterTurboFetchPlugin()
    : executor_(std::make_unique<TurboHttpExecutor>()) {}

FlutterTurboFetchPlugin::FlutterTurboFetchPlugin(
    std::unique_ptr<TurboHttpExecutor> executor,
    flutter::BinaryMessenger* messenger)
    : executor_(std::move(executor)), messenger_(messenger) {}

FlutterTurboFetchPlugin::~FlutterTurboFetchPlugin() {
  if (messenger_ != nullptr) {
    TurboFetchHostApi::SetUp(messenger_, nullptr);
  }
  if (executor_) {
    executor_->Shutdown();
  }
}

void FlutterTurboFetchPlugin::ExecuteRequest(
    const TurboHttpRequest& request,
    std::function<void(ErrorOr<TurboHttpResponse> reply)> result) {
  executor_->Execute(request,
                     [result = std::move(result)](TurboHttpResponse response) {
                       result(ErrorOr<TurboHttpResponse>(std::move(response)));
                     });
}

std::optional<FlutterError> FlutterTurboFetchPlugin::CancelRequest(
    const std::string& request_id) {
  executor_->Cancel(request_id);
  return std::nullopt;
}

}  // namespace flutter_turbo_fetch
