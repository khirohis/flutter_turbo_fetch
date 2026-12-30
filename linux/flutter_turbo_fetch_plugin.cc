#include "flutter_turbo_fetch_plugin.h"

#include "curl_configurator_registry.h"
#include "curl_helpers.h"
#include "include/flutter_turbo_fetch/flutter_turbo_fetch_plugin.h"

#ifndef TURBO_STANDALONE_TEST
#include <flutter_linux/flutter_linux.h>
#include "messages.g.h"

#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

struct _FlutterTurboFetchPlugin {
  GObject parent_instance;
  // Raw pointer owned by GObject lifecycle (initialized in register, deleted in
  // dispose) because g_object_new zero-initializes memory without running C++
  // constructors or destructors.
  flutter_turbo_fetch::FlutterTurboFetchPlugin* cpp_plugin;
};

G_DEFINE_TYPE(FlutterTurboFetchPlugin, flutter_turbo_fetch_plugin, g_object_get_type())

struct ResponseHandleDeleter {
  void operator()(
      FlutterTurboFetchTurboFetchHostApiResponseHandle* handle) const {
    if (handle != nullptr) {
      g_object_unref(handle);
    }
  }
};

using ScopedResponseHandle =
    std::shared_ptr<FlutterTurboFetchTurboFetchHostApiResponseHandle>;

struct AsyncResponseData {
  ScopedResponseHandle response_handle;
  flutter_turbo_fetch::TurboHttpResponse response;

  AsyncResponseData(ScopedResponseHandle handle,
                    flutter_turbo_fetch::TurboHttpResponse res)
      : response_handle(std::move(handle)), response(std::move(res)) {}

  AsyncResponseData(const AsyncResponseData&) = delete;
  AsyncResponseData& operator=(const AsyncResponseData&) = delete;
};

static void destroy_async_response_data(gpointer user_data) {
  delete static_cast<AsyncResponseData*>(user_data);
}

static gboolean on_async_response_idle(gpointer user_data) {
  auto* data = static_cast<AsyncResponseData*>(user_data);
  try {
    int64_t* status_code_ptr = nullptr;
    int64_t status_code = 0;
    if (data->response.status_code() != nullptr) {
      status_code = *data->response.status_code();
      status_code_ptr = &status_code;
    }

    std::optional<std::string> safe_status_message;
    if (data->response.status_message() != nullptr) {
      safe_status_message = flutter_turbo_fetch::SanitizeUtf8Text(
          *data->response.status_message());
    }
    const gchar* status_message =
        safe_status_message.has_value() ? safe_status_message->c_str()
                                        : nullptr;

    g_autoptr(FlValue) headers_val = fl_value_new_map();
    for (const auto& [k, vals] : data->response.headers()) {
      const std::string safe_key = flutter_turbo_fetch::SanitizeUtf8Text(k);
      g_autoptr(FlValue) list_val = fl_value_new_list();
      for (const auto& v : vals) {
        const std::string safe_val = flutter_turbo_fetch::SanitizeUtf8Text(v);
        fl_value_append_take(list_val, fl_value_new_string(safe_val.c_str()));
      }
      fl_value_set_string_take(headers_val, safe_key.c_str(),
                               g_steal_pointer(&list_val));
    }

    const uint8_t* body_ptr =
        (data->response.body() != nullptr && !data->response.body()->empty())
            ? data->response.body()->data()
            : nullptr;
    size_t body_len =
        data->response.body() != nullptr ? data->response.body()->size() : 0;

    std::optional<std::string> safe_error_code;
    if (data->response.error_code() != nullptr) {
      safe_error_code =
          flutter_turbo_fetch::SanitizeUtf8Text(*data->response.error_code());
    }
    const gchar* error_code =
        safe_error_code.has_value() ? safe_error_code->c_str() : nullptr;

    std::optional<std::string> safe_error_message;
    if (data->response.error_message() != nullptr) {
      safe_error_message = flutter_turbo_fetch::SanitizeUtf8Text(
          *data->response.error_message());
    }
    const gchar* error_message =
        safe_error_message.has_value() ? safe_error_message->c_str() : nullptr;

    // Use g_autoptr so the GObject response wrapper is unref'd after
    // respond_execute_request finishes serializing it.
    g_autoptr(FlutterTurboFetchTurboHttpResponse) g_response =
        flutter_turbo_fetch_turbo_http_response_new(
            status_code_ptr, status_message, headers_val, body_ptr, body_len,
            error_code, error_message);

    flutter_turbo_fetch_turbo_fetch_host_api_respond_execute_request(
        data->response_handle.get(), g_response);
  } catch (...) {
    int64_t zero_status = 0;
    g_autoptr(FlutterTurboFetchTurboHttpResponse) g_response =
        flutter_turbo_fetch_turbo_http_response_new(
            &zero_status, nullptr, nullptr, nullptr, 0,
            flutter_turbo_fetch::TurboErrorCodes::kUnknown,
            "Failed to serialize native response.");
    flutter_turbo_fetch_turbo_fetch_host_api_respond_execute_request(
        data->response_handle.get(), g_response);
  }

  return G_SOURCE_REMOVE;
}

static void respond_immediate_error(
    FlutterTurboFetchTurboFetchHostApiResponseHandle* response_handle,
    const gchar* error_code,
    const gchar* error_message) {
  int64_t zero_status = 0;
  g_autoptr(FlutterTurboFetchTurboHttpResponse) g_response =
      flutter_turbo_fetch_turbo_http_response_new(
          &zero_status, nullptr, nullptr, nullptr, 0, error_code,
          error_message);
  flutter_turbo_fetch_turbo_fetch_host_api_respond_execute_request(
      response_handle, g_response);
}

static void on_execute_request(
    FlutterTurboFetchTurboHttpRequest* request,
    FlutterTurboFetchTurboFetchHostApiResponseHandle* response_handle,
    gpointer user_data) {
  auto* self = FLUTTER_TURBO_FETCH_PLUGIN(user_data);
  if (self->cpp_plugin == nullptr) {
    respond_immediate_error(response_handle,
                            flutter_turbo_fetch::TurboErrorCodes::kCancel,
                            "Plugin has been disposed.");
    return;
  }

  try {
    const gchar* req_id =
        flutter_turbo_fetch_turbo_http_request_get_request_id(request);
    const gchar* url = flutter_turbo_fetch_turbo_http_request_get_url(request);
    const gchar* method =
        flutter_turbo_fetch_turbo_http_request_get_method(request);

    FlValue* headers =
        flutter_turbo_fetch_turbo_http_request_get_headers(request);
    std::unordered_map<std::string, std::string> cpp_headers;
    if (headers && fl_value_get_type(headers) == FL_VALUE_TYPE_MAP) {
      size_t len = fl_value_get_length(headers);
      cpp_headers.reserve(len);
      for (size_t i = 0; i < len; ++i) {
        FlValue* k = fl_value_get_map_key(headers, i);
        FlValue* v = fl_value_get_map_value(headers, i);
        if (k && fl_value_get_type(k) == FL_VALUE_TYPE_STRING &&
            v && fl_value_get_type(v) == FL_VALUE_TYPE_STRING) {
          cpp_headers[fl_value_get_string(k)] = fl_value_get_string(v);
        }
      }
    }

    size_t body_len = 0;
    const uint8_t* body =
        flutter_turbo_fetch_turbo_http_request_get_body(request, &body_len);
    std::optional<std::vector<uint8_t>> cpp_body;
    if (body != nullptr && body_len > 0) {
      cpp_body.emplace(body, body + body_len);
    }

    int64_t* conn_timeout =
        flutter_turbo_fetch_turbo_http_request_get_connect_timeout_ms(request);
    int64_t* recv_timeout =
        flutter_turbo_fetch_turbo_http_request_get_receive_timeout_ms(request);
    int64_t* send_timeout =
        flutter_turbo_fetch_turbo_http_request_get_send_timeout_ms(request);
    gboolean follow_redirects =
        flutter_turbo_fetch_turbo_http_request_get_follow_redirects(request);
    gboolean allow_bad_certs =
        flutter_turbo_fetch_turbo_http_request_get_allow_bad_certificates(
            request);
    int64_t* max_bytes =
        flutter_turbo_fetch_turbo_http_request_get_max_response_bytes(request);

    flutter_turbo_fetch::TurboHttpRequest cpp_req(
        req_id ? req_id : "", url ? url : "", method ? method : "",
        std::move(cpp_headers), std::move(cpp_body), conn_timeout, recv_timeout,
        send_timeout, follow_redirects != FALSE, allow_bad_certs != FALSE,
        max_bytes);

    // RAII guard ensures response_handle is never leaked on any exception path.
    ScopedResponseHandle handle_ref(
        FLUTTER_TURBO_FETCH_TURBO_FETCH_HOST_API_RESPONSE_HANDLE(
            g_object_ref(response_handle)),
        ResponseHandleDeleter{});

    self->cpp_plugin->Execute(
        std::move(cpp_req),
        [handle_ref = std::move(handle_ref)](
            flutter_turbo_fetch::TurboHttpResponse response) mutable {
          auto* data = new AsyncResponseData(std::move(handle_ref),
                                             std::move(response));
          // Dispatch at G_PRIORITY_DEFAULT with a GDestroyNotify so completed
          // responses are neither starved behind redraw work nor leaked on
          // main-loop teardown.
          g_idle_add_full(G_PRIORITY_DEFAULT, on_async_response_idle, data,
                          destroy_async_response_data);
        });
  } catch (const std::exception& e) {
    try {
      const std::string safe_msg =
          flutter_turbo_fetch::SanitizeUtf8Text(e.what());
      respond_immediate_error(response_handle,
                              flutter_turbo_fetch::TurboErrorCodes::kUnknown,
                              safe_msg.c_str());
    } catch (...) {
      respond_immediate_error(response_handle,
                              flutter_turbo_fetch::TurboErrorCodes::kUnknown,
                              "Unexpected native exception.");
    }
  } catch (...) {
    respond_immediate_error(response_handle,
                            flutter_turbo_fetch::TurboErrorCodes::kUnknown,
                            "Unexpected native exception.");
  }
}

static FlutterTurboFetchTurboFetchHostApiCancelRequestResponse*
on_cancel_request(const gchar* request_id, gpointer user_data) {
  try {
    auto* self = FLUTTER_TURBO_FETCH_PLUGIN(user_data);
    if (self->cpp_plugin != nullptr && request_id != nullptr &&
        request_id[0] != '\0') {
      self->cpp_plugin->CancelRequest(request_id);
    }
  } catch (...) {
  }
  return flutter_turbo_fetch_turbo_fetch_host_api_cancel_request_response_new();
}

static const FlutterTurboFetchTurboFetchHostApiVTable g_host_api_vtable = {
    on_execute_request,
    on_cancel_request,
};

static void flutter_turbo_fetch_plugin_dispose(GObject* object) {
  FlutterTurboFetchPlugin* self = FLUTTER_TURBO_FETCH_PLUGIN(object);
  if (self->cpp_plugin != nullptr) {
    try {
      self->cpp_plugin->Shutdown();
    } catch (...) {
    }
    delete self->cpp_plugin;
    self->cpp_plugin = nullptr;
  }
  G_OBJECT_CLASS(flutter_turbo_fetch_plugin_parent_class)->dispose(object);
}

static void flutter_turbo_fetch_plugin_class_init(
    FlutterTurboFetchPluginClass* klass) {
  G_OBJECT_CLASS(klass)->dispose = flutter_turbo_fetch_plugin_dispose;
}

static void flutter_turbo_fetch_plugin_init(FlutterTurboFetchPlugin* self) {
  self->cpp_plugin = nullptr;
}

void flutter_turbo_fetch_plugin_register_with_registrar(
    FlPluginRegistrar* registrar) {
  FlutterTurboFetchPlugin* plugin = FLUTTER_TURBO_FETCH_PLUGIN(
      g_object_new(flutter_turbo_fetch_plugin_get_type(), nullptr));

  try {
    plugin->cpp_plugin = new flutter_turbo_fetch::FlutterTurboFetchPlugin();
  } catch (...) {
    plugin->cpp_plugin = nullptr;
  }

  FlBinaryMessenger* messenger = fl_plugin_registrar_get_messenger(registrar);
  flutter_turbo_fetch_turbo_fetch_host_api_set_method_handlers(
      messenger, nullptr, &g_host_api_vtable, g_object_ref(plugin),
      g_object_unref);

  g_object_unref(plugin);
}
#endif  // TURBO_STANDALONE_TEST

extern "C" TurboCurlStatus flutter_turbo_fetch_curl_set_request_configurator(
    TurboCurlRequestConfigurator configurator,
    void* user_data) {
  try {
    return flutter_turbo_fetch::CurlConfiguratorRegistry::
        SetRequestConfigurator(configurator, user_data);
  } catch (...) {
    return kTurboCurlAlreadyInitialized;
  }
}

namespace flutter_turbo_fetch {

FlutterTurboFetchPlugin::FlutterTurboFetchPlugin()
    : owned_session_manager_(std::make_unique<TurboSessionManager>()),
      executor_(std::make_unique<TurboHttpExecutor>(*owned_session_manager_)) {}

FlutterTurboFetchPlugin::FlutterTurboFetchPlugin(
    std::unique_ptr<TurboHttpExecutor> executor)
    : executor_(std::move(executor)) {}

FlutterTurboFetchPlugin::~FlutterTurboFetchPlugin() { Shutdown(); }

void FlutterTurboFetchPlugin::Shutdown() {
  const bool on_event_loop = executor_ && executor_->IsOnEventLoopThread();
  if (executor_) {
    executor_->Shutdown();
  }
  // Never destroy CURLM* while still executing on the event-loop thread
  // (reentrant Shutdown from a callback or configurator hook); external
  // Shutdown() or ~FlutterTurboFetchPlugin() performs final CURLM cleanup
  // once the event-loop thread has joined.
  if (!on_event_loop && owned_session_manager_) {
    owned_session_manager_->Shutdown();
  }
}

void FlutterTurboFetchPlugin::Execute(
    const TurboHttpRequest& request,
    std::function<void(TurboHttpResponse)> on_result) {
  if (!executor_) {
    if (on_result) {
      on_result(MakeErrorResponse(TurboErrorCodes::kUnknown,
                                  "Executor is not initialized."));
    }
    return;
  }
  executor_->Execute(request, std::move(on_result));
}

void FlutterTurboFetchPlugin::Execute(
    TurboHttpRequest&& request,
    std::function<void(TurboHttpResponse)> on_result) {
  if (!executor_) {
    if (on_result) {
      on_result(MakeErrorResponse(TurboErrorCodes::kUnknown,
                                  "Executor is not initialized."));
    }
    return;
  }
  executor_->Execute(std::move(request), std::move(on_result));
}

void FlutterTurboFetchPlugin::CancelRequest(const std::string& request_id) {
  if (!executor_) {
    return;
  }
  executor_->CancelRequest(request_id);
}

}  // namespace flutter_turbo_fetch
