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
// - |struct_size| equals sizeof(TurboCurlRequestInfo); check it before reading
//   fields added in future versions.
// - |url| has any "#fragment" stripped.
// - |host| keeps brackets for IPv6 literals (e.g., "[::1]").
// - |port| is the effective port (default 80 for HTTP, 443 for HTTPS when
//   omitted in the URL).
// - |method| is ASCII-uppercased.
// - |path_and_query| has any "#fragment" stripped and defaults to "/" (or
//   prefixes "/" before "?query") when the path is empty.
typedef struct TurboCurlRequestInfo {
  size_t struct_size;
  const char* url;
  const char* host;
  uint16_t port;
  bool is_https;
  const char* method;
  const char* path_and_query;
} TurboCurlRequestInfo;

// Invoked synchronously on the plugin's single background curl_multi event-loop
// thread for each libcurl easy handle after default options are applied and
// before plugin mandatory invariants are enforced:
// - http/https protocol & redirect scheme restrictions
// - CURLOPT_FOLLOWLOCATION
// - CURLOPT_NOSIGNAL
// - CURLOPT_CONNECTTIMEOUT_MS when explicitly specified on the request
//   (positive values clamped to INT_MAX ms; <= 0 passes 0L to reset any
//   configurator value back to libcurl's built-in 300s default)
// - deprecated allowBadCertificates=true TLS verification override
// - internal HEADER / WRITE / XFERINFO callbacks and CURLOPT_NOPROGRESS
//
// Host contract:
// - Must NOT perform blocking I/O or long waits (blocks all concurrent
//   requests sharing the single event-loop thread).
// - Must be thread-safe across plugin instances, must NOT retain |easy_handle|
//   beyond the callback invocation, and must NOT call curl_easy_cleanup /
//   curl_easy_reset on |easy_handle| or throw C++ exceptions across the C ABI
//   boundary.
// - Easy handles are pooled with curl_easy_reset and reused across requests
//   (no per-request teardown hook), so configure required options per request.
//   Note that curl_easy_reset preserves live handle state such as the
//   connection cache and any host-enabled cookie engine.
// - |user_data| must remain valid for the lifetime of the process once the
//   first CURLM handle initializes (before initialization begins, overwriting
//   or resetting with NULL allows freeing the previous |user_data|).
//
// Return true on success, or false to abort the request with an "unknown"
// error (discarding the easy handle without returning it to the pool).
typedef bool (*TurboCurlRequestConfigurator)(
    TurboCurlHandle easy_handle,
    const TurboCurlRequestInfo* request_info,
    void* user_data);

// Registers or resets (when configurator == NULL and user_data == NULL) the
// libcurl per-request configurator. Must be called before the first libcurl
// multi handle initialization begins; returns kTurboCurlAlreadyInitialized
// while initialization is in progress or after it succeeds (if initial multi
// handle creation fails, registration unlocks again and may be retried).
// Passing configurator == NULL with non-NULL user_data always returns
// kTurboCurlInvalidArgument. Before initialization begins, replacing or
// resetting with (NULL, NULL) allows freeing any previously registered
// |user_data|; once initialization succeeds, |user_data| must remain valid for
// the process lifetime.
FLUTTER_PLUGIN_EXPORT TurboCurlStatus
flutter_turbo_fetch_curl_set_request_configurator(
    TurboCurlRequestConfigurator configurator,
    void* user_data);

#if defined(__cplusplus)
}  // extern "C"
#endif

#endif  // FLUTTER_PLUGIN_FLUTTER_TURBO_FETCH_PLUGIN_H_
