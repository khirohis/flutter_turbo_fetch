#ifndef FLUTTER_PLUGIN_FLUTTER_TURBO_FETCH_PLUGIN_C_API_H_
#define FLUTTER_PLUGIN_FLUTTER_TURBO_FETCH_PLUGIN_C_API_H_

#include <flutter_plugin_registrar.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef FLUTTER_PLUGIN_IMPL
#define FLUTTER_PLUGIN_EXPORT __declspec(dllexport)
#else
#define FLUTTER_PLUGIN_EXPORT __declspec(dllimport)
#endif

#if defined(__cplusplus)
extern "C" {
#endif

// Binary-identical alias to WinHTTP's HINTERNET (LPVOID / void*), avoiding
// WinSDK header inclusion in this public plugin header.
typedef void* TurboWinHttpHandle;

typedef enum TurboWinHttpStatus {
  kTurboWinHttpOk = 0,
  kTurboWinHttpAlreadyInitialized = 1,
  kTurboWinHttpInvalidArgument = 2,
} TurboWinHttpStatus;

// Read-only metadata passed to TurboWinHttpRequestConfigurator before sending
// each request. All string pointers are null-terminated UTF-16 views valid only
// for the duration of the callback invocation. |host| keeps brackets for IPv6
// literals (e.g., "[::1]"), |method| is ASCII-uppercased, and |path_and_query|
// has any "#fragment" stripped (defaulting to "/" when the path is empty).
typedef struct TurboWinHttpRequestInfo {
  size_t struct_size;
  const wchar_t* host;
  uint16_t port;
  bool is_https;
  const wchar_t* method;
  const wchar_t* path_and_query;
} TurboWinHttpRequestInfo;

// Invoked after default asynchronous WinHTTP session options
// (WINHTTP_FLAG_ASYNC, auto-proxy, HTTP/2, decompression, default timeouts)
// are applied. Must be thread-safe and must not close session_handle, register
// a session-wide WinHttpSetStatusCallback, or throw C++ exceptions.
// Return true on success, or false to abort session creation with an "unknown"
// error (keeping the session uninitialized).
typedef bool (*TurboWinHttpSessionConfigurator)(
    TurboWinHttpHandle session_handle,
    void* user_data);

// Invoked for each request handle after default stateless autologon policy
// (WINHTTP_OPTION_AUTOLOGON_POLICY = WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH,
// which the configurator may override) is applied, and before WinHttpSendRequest
// and mandatory plugin per-request constraints (overwriting
// WINHTTP_OPTION_DISABLE_FEATURE with WINHTTP_DISABLE_COOKIES and, when
// followRedirects=false, WINHTTP_DISABLE_REDIRECTS; explicit per-phase timeouts
// via WINHTTP_OPTION_{RESOLVE,CONNECT,SEND,RECEIVE}_TIMEOUT while leaving
// WINHTTP_OPTION_RECEIVE_RESPONSE_TIMEOUT untouched; deprecated
// allowBadCertificates=true; and internal WinHttpSetStatusCallback /
// WINHTTP_OPTION_CONTEXT_VALUE) are applied.
// Must be thread-safe and must not close request_handle or throw C++ exceptions.
// Return true on success, or false to abort the request with an "unknown" error.
typedef bool (*TurboWinHttpRequestConfigurator)(
    TurboWinHttpHandle request_handle,
    const TurboWinHttpRequestInfo* request_info,
    void* user_data);

FLUTTER_PLUGIN_EXPORT void FlutterTurboFetchPluginCApiRegisterWithRegistrar(
    FlutterDesktopPluginRegistrarRef registrar);

// Registers or resets (when configurator == NULL and user_data == NULL) the
// WinHTTP session configurator. Must be called before the first WinHTTP session
// is initialized; returns kTurboWinHttpAlreadyInitialized afterward.
// Passing configurator == NULL with non-NULL user_data returns
// kTurboWinHttpInvalidArgument.
FLUTTER_PLUGIN_EXPORT TurboWinHttpStatus
FlutterTurboFetchWinHttpSetSessionConfigurator(
    TurboWinHttpSessionConfigurator configurator,
    void* user_data);

// Registers or resets (when configurator == NULL and user_data == NULL) the
// WinHTTP per-request configurator. Must be called before the first WinHTTP
// session is initialized; returns kTurboWinHttpAlreadyInitialized afterward.
// Passing configurator == NULL with non-NULL user_data returns
// kTurboWinHttpInvalidArgument.
FLUTTER_PLUGIN_EXPORT TurboWinHttpStatus
FlutterTurboFetchWinHttpSetRequestConfigurator(
    TurboWinHttpRequestConfigurator configurator,
    void* user_data);

#if defined(__cplusplus)
}  // extern "C"
#endif

#endif  // FLUTTER_PLUGIN_FLUTTER_TURBO_FETCH_PLUGIN_C_API_H_

