#ifndef FLUTTER_PLUGIN_FLUTTER_TURBO_FETCH_PLUGIN_H_
#define FLUTTER_PLUGIN_FLUTTER_TURBO_FETCH_PLUGIN_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef FLUTTER_PLUGIN_IMPL
#define FLUTTER_PLUGIN_EXPORT __attribute__((visibility("default")))
#else
#define FLUTTER_PLUGIN_EXPORT
#endif

#ifndef TURBO_STANDALONE_TEST
#include <flutter_linux/flutter_linux.h>

G_BEGIN_DECLS

G_DECLARE_FINAL_TYPE(FlutterTurboFetchPlugin, flutter_turbo_fetch_plugin,
                     FLUTTER, TURBO_FETCH_PLUGIN, GObject)

FLUTTER_PLUGIN_EXPORT void flutter_turbo_fetch_plugin_register_with_registrar(
    FlPluginRegistrar* registrar);

G_END_DECLS
#endif  // TURBO_STANDALONE_TEST

#if defined(__cplusplus)
extern "C" {
#endif

// Binary-identical alias to libcurl's CURL* (void*), avoiding <curl/curl.h>
// inclusion in this public plugin header.
typedef void* TurboCurlHandle;

typedef enum TurboCurlStatus {
  kTurboCurlOk = 0,
  kTurboCurlAlreadyInitialized = 1,
  kTurboCurlInvalidArgument = 2,
} TurboCurlStatus;

// Read-only metadata passed to TurboCurlRequestConfigurator before sending each
// request. All string pointers are null-terminated UTF-8 views valid only for
// the duration of the callback invocation.
typedef struct TurboCurlRequestInfo {
  size_t struct_size;
  const char* url;
  const char* host;
  uint16_t port;
  bool is_https;
  const char* method;
  const char* path_and_query;
} TurboCurlRequestInfo;

// Invoked for each libcurl easy handle after default options are applied and
// before plugin mandatory invariants (http/https protocol & redirect scheme
// restrictions, followRedirects, NOSIGNAL, explicit connect timeout, deprecated
// allowBadCertificates=true, and internal callbacks) are enforced.
// Must be thread-safe and must not cleanup/reset easy_handle or throw C++
// exceptions across the C ABI boundary.
// Return true on success, or false to abort the request with an "unknown"
// error (discarding the easy handle without returning it to the pool).
typedef bool (*TurboCurlRequestConfigurator)(
    TurboCurlHandle easy_handle,
    const TurboCurlRequestInfo* request_info,
    void* user_data);

// Registers or resets (when configurator == NULL and user_data == NULL) the
// libcurl per-request configurator. Must be called before the first libcurl
// multi handle is initialized; returns kTurboCurlAlreadyInitialized afterward.
// Passing configurator == NULL with non-NULL user_data returns
// kTurboCurlInvalidArgument.
FLUTTER_PLUGIN_EXPORT TurboCurlStatus
flutter_turbo_fetch_curl_set_request_configurator(
    TurboCurlRequestConfigurator configurator,
    void* user_data);

#if defined(__cplusplus)
}  // extern "C"
#endif

#endif  // FLUTTER_PLUGIN_FLUTTER_TURBO_FETCH_PLUGIN_H_
