# Native Client Customization Guide (`native-client-customization.md`)

`flutter_turbo_fetch` lets host apps customize the platform-native HTTP client (certificate pinning, custom CAs, mTLS, proxies, QUIC, or shared app clients) via platform-specific static APIs—without adding security-sensitive options to Dart or breaking HTTP/2, connection-pooling, or redirect safety invariants.

---

## 1. Platform Support & Common Contracts

| Platform / Engine | Status | Public Registration API | Client Lifetime |
| :--- | :---: | :--- | :--- |
| **Android (`OkHttp3`, default)** | Supported | `FlutterTurboFetchOkHttp.setClientFactory` (`OkHttpClientFactory`) | Process-lifetime singleton |
| **Android (`Cronet`, opt-in)** | Supported | `FlutterTurboFetchCronet.setEngineFactory` (`CronetEngineFactory`) | Process-lifetime singleton |
| **iOS & macOS (`URLSession`)** | Supported | `FlutterTurboFetchPlugin.setSessionFactory` (`TurboURLSessionFactory`) | Process-lifetime singleton |
| **Windows (`WinHTTP`)** | Supported | `FlutterTurboFetchWinHttpSetSessionConfigurator` / `FlutterTurboFetchWinHttpSetRequestConfigurator` | Released on plugin teardown |
| **Linux (`libcurl`)** | Supported | `flutter_turbo_fetch_curl_set_request_configurator` | Released on plugin teardown |

### Shared Lifecycle & Safety Contracts

- **Lazy initialization & startup registration**: Register once on app startup before the first HTTP request (see each platform section below for the recommended startup hook). The underlying client/engine/session is created lazily on the first HTTP request—never during plugin registration or Flutter engine attach.
- **Re-registration, single-flight initialization, & failure recovery**: Before first initialization, you may overwrite the factory/configurator or reset it to defaults by passing `null` / `nil` / `NULL`. Concurrent first-request initializations serialize via single-flight: calling a setter **after** first initialization succeeds—or concurrently / reentrantly while initialization is in progress—fails (`IllegalStateException` on Android, `TurboSessionFactoryError.alreadyInitialized` on Darwin, `kTurboWinHttpAlreadyInitialized` on Windows, `kTurboCurlAlreadyInitialized` on Linux; runtime hot-swapping is not supported). Reentrant client/session acquisition from inside a factory or session configurator also fails cleanly without deadlocking (reporting `DioExceptionType.unknown` to the reentrant request; on Android, internal acquisition throws `IllegalStateException`). If initial client/session creation fails (exception or `false` return), the failure is shared with concurrent waiters, the client remains uninitialized (`DioExceptionType.unknown`), and you may re-register or retry cleanly.
- **Client lifetime**: On Android and Darwin, detaching a Flutter engine cancels only that engine's in-flight requests and **never** shuts down or invalidates the process-lifetime shared client/engine/session. On Windows and Linux, plugin teardown waits for in-flight workers / the event loop and releases the `WinHTTP` / `CURLM*` handles, while keeping the registered configurators and one-way initialization lock for the process lifetime so recreated sessions automatically re-apply your configuration.

---

## 2. Android — OkHttp3 (Default Engine)

When using the default `OkHttp3` engine, `flutter_turbo_fetch` exposes `OkHttpClient` transitively via Gradle `api` and passes a pre-configured `OkHttpClient.Builder` (HTTP/2 + HTTP/1.1, `ConnectionPool(16, 5 min)`, `Dispatcher(maxRequests = 64, maxRequestsPerHost = 32)`) to your factory, where you can also adjust supported HTTP protocol versions (HTTP/1.1 / HTTP/2).

Per-request timeouts, redirect policy, and the deprecated `allowBadCertificates` flag are derived via `OkHttpClient.newBuilder()` (using a bounded cache), so derived clients inherit your TLS/pinning configuration and share the same `ConnectionPool` and `Dispatcher`. Note that Dio's `options.followRedirects` (default `true`) always overrides the factory client's redirect setting per request, whereas timeout values override only the phases explicitly set on the Dio request (falling back to the factory client's defaults when unset).

### 2.1 Customizing or Sharing `OkHttpClient`

```kotlin
import android.app.Application
import io.github.khirohis.flutter_turbo_fetch.FlutterTurboFetchOkHttp
import okhttp3.CertificatePinner

// Register android:name=".MyApplication" in AndroidManifest.xml
class MyApplication : Application() {
    override fun onCreate() {
        super.onCreate()
        FlutterTurboFetchOkHttp.setClientFactory { defaultBuilder ->
            defaultBuilder
                .certificatePinner(
                    CertificatePinner.Builder()
                        .add("api.example.com", "sha256/AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=") // Replace with your server's SPKI SHA-256 pin
                        .build()
                )
                .build()
        }

        // Or return an existing app-shared OkHttpClient (e.g., shared with Retrofit/Coil):
        // FlutterTurboFetchOkHttp.setClientFactory { myAppSharedOkHttpClient }
    }
}
```

- **Java callers**: `FlutterTurboFetchOkHttp.setClientFactory` is `@JvmStatic` and accepts the SAM interface `OkHttpClientFactory` (e.g., `FlutterTurboFetchOkHttp.setClientFactory(builder -> builder.certificatePinner(pinner).build())`).
- **Shared client responsibility**: When returning an existing app-shared `OkHttpClient`, its own HTTP/2 and connection-pool settings apply instead of the plugin's default builder.
- **Caller-thread initialization**: On `OkHttp3`, the factory runs synchronously on the calling thread during the first HTTP request (typically the Android main/UI thread when invoked via the Flutter plugin channel). Keep factory creation lightweight and avoid blocking disk or network I/O inside it.
- **No synchronous detach/shutdown from OkHttp callbacks**: Do not synchronously detach the Flutter engine or shut down the plugin from inside custom OkHttp `Interceptor` or `EventListener` callbacks running on OkHttp worker threads, as teardown waits for in-flight requests to complete.

---

## 3. Android — Cronet (Build-Time Opt-In Engine)

To switch Android from `OkHttp3` to `Cronet` at build time—while **completely excluding `OkHttp3`** from your APK/AAB—add the following property to your app's `android/gradle.properties`:

```properties
flutter_turbo_fetch.androidEngine=cronet
```

### 3.1 Add a Cronet Provider Dependency

`flutter_turbo_fetch` depends only on the Cronet API artifact (`org.chromium.net:cronet-api:143.7445.0`, exposed transitively via Gradle `api`). Add your chosen provider in `android/app/build.gradle(.kts)` (for standalone `cronet-embedded`, match the `cronet-api` version, e.g., `143.7445.0`):

- **Google Play Services (minimal APK size, recommended for GMS devices)**:
  - `implementation("com.google.android.gms:play-services-cronet:<version>")`
  - Call `CronetProviderInstaller.installProvider(context)` on app startup and wait for its asynchronous `Task` to complete before issuing requests (requires Google Play Services).
- **Standalone Embedded (works without GMS, larger APK size)**:
  - `implementation("org.chromium.net:cronet-embedded:143.7445.0")` (match the `cronet-api` version above, or use `cronet-bundled` for newer `500.x` artifacts). Use this if your app targets devices without Google Play Services.

### 3.2 Customizing `CronetEngine` (`FlutterTurboFetchCronet.setEngineFactory`)

`FlutterTurboFetchCronet.setEngineFactory` passes a pre-configured `CronetEngine.Builder` (HTTP/2 enabled, QUIC disabled) and is also `@JvmStatic` / SAM-compatible for Java callers. You can customize the builder (including HTTP/1.1, HTTP/2, and HTTP/3 / QUIC protocol selection) or return an existing app-shared `CronetEngine` (when returning an existing engine, its own protocol and configuration settings apply):

```kotlin
import android.app.Application
import io.github.khirohis.flutter_turbo_fetch.FlutterTurboFetchCronet

// Register android:name=".MyApplication" in AndroidManifest.xml
class MyApplication : Application() {
    override fun onCreate() {
        super.onCreate()
        FlutterTurboFetchCronet.setEngineFactory { defaultBuilder ->
            defaultBuilder
                .enableQuic(true)
                .build()
        }
    }
}
```

> [!IMPORTANT]
> **Background-Thread Initialization**: On Cronet, the factory runs on a background worker thread during the first HTTP request. Your factory implementation **must not depend on the Android main/UI thread**.

### 3.3 Cronet-Specific Limitations

- **`allowBadCertificates: true` is not supported** by Cronet's standard API and fails immediately with `DioExceptionType.unknown`. Use Android's Network Security Config XML for local self-signed certificates (see [Section 7](#7-local-development-self-signed-certificates)).
- **Non-empty request bodies must include a `Content-Type` header**; requests with a non-empty body and no `Content-Type` fail with `DioExceptionType.connectionError`.
- **Non-followed redirects (`followRedirects: false`)**: 3xx responses return their status code and headers (including `Location`) with an empty body (`Uint8List(0)`).

---

## 4. iOS & macOS — `URLSession` (Unified Darwin API)

On both iOS (`13.0+`) and macOS (`10.15+`), register a Swift `TurboURLSessionFactory` via `FlutterTurboFetchPlugin.setSessionFactory(_:)`. The plugin creates a stateless default `.ephemeral` `URLSessionConfiguration` (`urlCache = nil`, `requestCachePolicy = .reloadIgnoringLocalCacheData`, `httpShouldSetCookies = false`, `httpCookieStorage = nil`, `urlCredentialStorage = nil`)—disabling HTTP caching, automatic cookie storage/transmission, and persistent credential storage while preserving OS proxy settings and in-memory TLS sessions—and passes it **in-place** to `configure(_:)`. This structurally prevents `.background` configuration crashes while keeping `URLSession`, the underlying task delegate, redirect scheme filtering (`http` / `https` only), and the bounded concurrent `delegateQueue` managed by the plugin. Host apps that require HTTP caching, cookies, proxies, custom TLS settings, or authentication handling can configure them explicitly in `configure(_:)` and/or `handleAuthenticationChallenge(_:for:completionHandler:)`. HTTP protocol version selection (HTTP/1.1 vs. HTTP/2) cannot be forced via `URLSessionConfiguration` and remains negotiated automatically by the OS.

### 4.1 Customizing Configuration & Handling Authentication Challenges (Swift)

Both protocol methods provide default implementations via a protocol extension, so conforming `struct` or `class` types only need to implement the hook(s) they use:

```swift
import Foundation
import flutter_turbo_fetch

struct MySessionFactory: TurboURLSessionFactory {
  func configure(_ configuration: URLSessionConfiguration) throws {
    configuration.tlsMinimumSupportedProtocolVersion = .TLSv12
    // Optional: configure proxies, additional headers, or custom URLProtocol classes.
  }

  func handleAuthenticationChallenge(
    _ challenge: URLAuthenticationChallenge,
    for task: URLSessionTask,
    completionHandler: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void
  ) {
    // Perform custom server trust (pinning / custom CA) or client certificate (mTLS) handling.
    completionHandler(.performDefaultHandling, nil)
  }
}

// Call once before the first HTTP request:
// - iOS: AppDelegate.application(_:didFinishLaunchingWithOptions:) (before calling super)
// - macOS: MainFlutterWindow.awakeFromNib() (before FlutterViewController / RegisterGeneratedPlugins)
//          or AppDelegate.init()
do {
  try FlutterTurboFetchPlugin.setSessionFactory(MySessionFactory())
} catch {
  // assertionFailure is a no-op in Release builds; log or handle registration errors in production.
  assertionFailure("Failed to register session factory: \(error)")
}
```

### 4.2 Important Darwin Contracts

- **Caller-thread initialization, single-flight, & reentrancy**: `configure(_:)` runs outside internal locks on the first request's calling thread (typically the main thread when invoked via the Flutter plugin channel); keep configuration lightweight and avoid blocking I/O. Concurrent initial requests serialize via single-flight: if `configure(_:)` throws, the failure is shared with concurrent waiters (`DioExceptionType.unknown`), the session remains uninitialized, and re-registration or subsequent retry succeeds cleanly. Calling `setSessionFactory(_:)` reentrantly from inside `configure(_:)` throws `TurboSessionFactoryError.alreadyInitialized` without deadlocking, and reentrant session acquisition on the same thread fails cleanly with `DioExceptionType.unknown`.
- **Thread safety, one-shot completion, & canceled-task challenge suppression**: `handleAuthenticationChallenge(_:for:completionHandler:)` is invoked on a bounded concurrent background `OperationQueue` (2–8 concurrent operations). Implementations **must be thread-safe** and **must invoke `completionHandler` exactly once** on every code path (omitting it stalls the task). Challenges arriving for unregistered, finished, or canceled tasks fail closed with `.cancelAuthenticationChallenge` without invoking `allowBadCertificates` or your factory. Do not synchronously detach the Flutter engine or shut down the plugin from inside `handleAuthenticationChallenge` or custom `URLProtocol` callbacks.
- **No strong UI references**: Because the factory is retained for the lifetime of the process, do not capture strong references to `UIViewController`, `NSWindow`, or other UI lifecycle objects.
- **Timeout baseline inheritance**: `URLRequest.timeoutInterval` inherits `configuration.timeoutIntervalForRequest` (default `60s`, including any positive value configured in `configure(_:)`) and extends it only when an explicitly specified positive Dio timeout exceeds that baseline (OS constraints prevent disabling `URLSession`'s request timeout completely).
- **Deprecated `allowBadCertificates` precedence**: For active tasks, if a request sets `allowBadCertificates: true` and receives an `NSURLAuthenticationMethodServerTrust` challenge with a valid `SecTrust`, the deprecated path takes precedence; all other challenges delegate to `handleAuthenticationChallenge`.
- **Darwin-specific reception & header constraints**: Because Darwin uses one-shot `URLSession.dataTask(with:completionHandler:)` buffering (without `URLSessionDataDelegate`), `maxResponseBytes` is validated in two stages after completion rather than aborting mid-stream (use standard `IOHttpClientAdapter` if mid-stream memory bounds are required). Additionally, `HTTPURLResponse.allHeaderFields` folds multiple headers with the same name (such as multiple `Set-Cookie` headers) into a single comma-joined string due to a CFNetwork constraint.

---

## 5. Windows — `WinHTTP` (C API)

On Windows (`Windows 10 1809+`), `flutter_turbo_fetch` exports two independent C API functions from `<flutter_turbo_fetch/flutter_turbo_fetch_plugin_c_api.h>` and links `winhttp` transitively via CMake `PUBLIC` (no `runner/CMakeLists.txt` changes required). `TurboWinHttpHandle` (`void*`) is identical to WinHTTP's `HINTERNET`, so include `<winhttp.h>` in your runner source file and pass handles directly to `WinHttpSetOption` without casting.

- **`FlutterTurboFetchWinHttpSetSessionConfigurator(configurator, user_data)`**: Runs on the pre-configured asynchronous WinHTTP session (`WINHTTP_FLAG_ASYNC`, OS auto-proxy, HTTP/2, gzip/deflate). Use for session-scoped options such as `WINHTTP_OPTION_SECURE_PROTOCOLS`, `WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL`, `WINHTTP_OPTION_PROXY`, `WINHTTP_OPTION_MAX_CONNS_PER_SERVER`, or default timeouts. Do not register a session-wide `WinHttpSetStatusCallback`.
- **`FlutterTurboFetchWinHttpSetRequestConfigurator(configurator, user_data)`**: Runs per request before `WinHttpSendRequest` with read-only `TurboWinHttpRequestInfo` (`struct_size`, `host`, `port`, `is_https`, `method`, `path_and_query`; null-terminated UTF-16 views valid only during the callback; see `flutter_turbo_fetch_plugin_c_api.h` for exact field types and normalization rules). Use for request-scoped options such as `WINHTTP_OPTION_CLIENT_CERT_CONTEXT` (mTLS) or debug-only `WINHTTP_OPTION_SECURITY_FLAGS`. Do not overwrite `WinHttpSetStatusCallback` or `WINHTTP_OPTION_CONTEXT_VALUE` (both are owned and enforced by the plugin).

### 5.1 Customizing WinHTTP Session & Request Handles (C++)

```cpp
#include <flutter_turbo_fetch/flutter_turbo_fetch_plugin_c_api.h>
#include <windows.h>
#include <wincrypt.h>
#include <winhttp.h>

namespace {

bool ConfigureWinHttpSession(TurboWinHttpHandle session_handle,
                             void* /*user_data*/) {
  DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 |
                    WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
  return WinHttpSetOption(session_handle, WINHTTP_OPTION_SECURE_PROTOCOLS,
                          &protocols, sizeof(protocols)) != FALSE;
}

bool ConfigureWinHttpRequest(TurboWinHttpHandle request_handle,
                             const TurboWinHttpRequestInfo* info,
                             void* user_data) {
  if (info->is_https && user_data != nullptr) {
    return WinHttpSetOption(request_handle, WINHTTP_OPTION_CLIENT_CERT_CONTEXT,
                            user_data, sizeof(CERT_CONTEXT)) != FALSE;
  }
  return true;
}

}  // namespace

// Call once before the first HTTP request (e.g., in wWinMain or
// FlutterWindow::OnCreate before RegisterPlugins):
const TurboWinHttpStatus s1 = FlutterTurboFetchWinHttpSetSessionConfigurator(
    &ConfigureWinHttpSession, nullptr);
const TurboWinHttpStatus s2 = FlutterTurboFetchWinHttpSetRequestConfigurator(
    &ConfigureWinHttpRequest, my_process_lifetime_cert_context);
```

### 5.2 Important Windows Contracts

- **Independent slots & status codes (`TurboWinHttpStatus`)**: Both setters accept independent `user_data` pointers in any order and return `kTurboWinHttpInvalidArgument` for `(nullptr, non_null)`. Concurrent initial session acquisitions serialize via single-flight: while the first session initialization is in progress (including reentrant registration calls from inside the session configurator), both setters return `kTurboWinHttpAlreadyInitialized`, and reentrant session acquisition from inside the session configurator fails cleanly without deadlocking. Once the first session succeeds, both lock irreversibly for the process lifetime (even if a recreated session after teardown later fails). If initial session creation fails, the failure is shared with concurrent waiters, the session remains uninitialized, and re-registration or retry remains allowed.
- **Thread safety, ownership, & no exceptions**: Callbacks run on worker threads and **must be thread-safe**, **must not close the provided handle**, **must not throw C++ exceptions across the C ABI boundary**, and must keep `user_data` alive for the process lifetime once the first session initializes (before initialization begins, overwriting or resetting with `(nullptr, nullptr)` allows freeing previous `user_data`).
- **Per-request constraint precedence**: The plugin sets `WINHTTP_OPTION_AUTOLOGON_POLICY = WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH` before invoking `TurboWinHttpRequestConfigurator` (so ambient Windows intranet credentials are not sent implicitly unless your configurator explicitly overrides the policy). Afterward, the plugin overwrites `WINHTTP_OPTION_DISABLE_FEATURE` with `WINHTTP_DISABLE_COOKIES` (and `WINHTTP_DISABLE_REDIRECTS` when `followRedirects: false`; because `WINHTTP_OPTION_DISABLE_FEATURE` is set-only and replaces the full bitmask in WinHTTP, other disable flags such as `WINHTTP_DISABLE_AUTHENTICATION` set in the request configurator are not preserved), overrides only explicitly specified Dio timeout phases via `WINHTTP_OPTION_{RESOLVE,CONNECT,SEND,RECEIVE}_TIMEOUT` (intentionally leaving `WINHTTP_OPTION_RECEIVE_RESPONSE_TIMEOUT`—90s default header deadline—untouched for OS defaults or your configurator, even when `receiveTimeout <= 0` or `> 90s`), applies `WINHTTP_OPTION_SECURITY_FLAGS` on HTTPS when deprecated `allowBadCertificates: true`, and installs its internal asynchronous `WinHttpSetStatusCallback` and `WINHTTP_OPTION_CONTEXT_VALUE`.
- **Redirect security boundaries**: WinHTTP blocks HTTPS-to-HTTP downgrade redirects by default, but does **not** automatically strip `Authorization` headers when following cross-origin redirects. If authenticated requests may redirect to untrusted origins, set `followRedirects: false` and handle redirects explicitly.

---

## 6. Linux — `libcurl` (C API)

On Linux (`Ubuntu 20.04+ / Debian 11+`), `flutter_turbo_fetch` exports a single C API function from `<flutter_turbo_fetch/flutter_turbo_fetch_plugin.h>` and propagates `libcurl` headers and libraries transitively via CMake `PUBLIC` (no `linux/CMakeLists.txt` changes required). The public plugin header does not pull in `<curl/curl.h>`; `TurboCurlHandle` (`void*`) is binary-identical to libcurl's `CURL*`, so include `<curl/curl.h>` in your runner source file and pass handles directly to `curl_easy_setopt` without casting.

The internal multi handle (`CURLM*`) is deliberately not exposed so the plugin's single-threaded `curl_multi` event-loop and HTTP/2 multiplexing invariants remain intact.

### 6.1 Customizing `libcurl` Easy Handles (C / C++)

```cpp
#include <curl/curl.h>
#include <flutter_turbo_fetch/flutter_turbo_fetch_plugin.h>

namespace {

bool ConfigureCurlRequest(TurboCurlHandle easy_handle,
                          const TurboCurlRequestInfo* info,
                          void* user_data) {
  if (info->is_https && user_data != nullptr) {
    const char* ca_bundle_path = static_cast<const char*>(user_data);
    if (curl_easy_setopt(easy_handle, CURLOPT_CAINFO, ca_bundle_path) !=
        CURLE_OK) {
      return false;
    }
  }
  // Optional: configure CURLOPT_PINNEDPUBLICKEY, mTLS (CURLOPT_SSLCERT /
  // CURLOPT_SSLKEY), CURLOPT_PROXY, CURLOPT_HTTP_VERSION, or default timeouts.
  return true;
}

}  // namespace

// Call once before the first HTTP request (e.g., in linux/runner/main.cc or
// my_application_activate before fl_register_plugins):
static const char kCustomCaBundle[] = "/etc/ssl/certs/my-ca-bundle.pem";
const TurboCurlStatus status = flutter_turbo_fetch_curl_set_request_configurator(
    &ConfigureCurlRequest, const_cast<char*>(kCustomCaBundle));
```

### 6.2 Important Linux Contracts

- **Registration & status codes (`TurboCurlStatus`)**: Passing `(NULL, non_null)` always returns `kTurboCurlInvalidArgument`. Before the first `CURLM*` handle initialization begins, you may overwrite the configurator or reset it with `(NULL, NULL)` (`kTurboCurlOk`), after which the previously registered `user_data` may be freed. While the first `CURLM*` handle initialization is in progress, concurrent registration calls return `kTurboCurlAlreadyInitialized` (unlocking again if initialization fails); once it succeeds, registration locks irreversibly for the process lifetime and subsequent calls (including reentrant calls from inside the callback) return `kTurboCurlAlreadyInitialized`.
- **Read-only metadata (`TurboCurlRequestInfo`)**: Provides `struct_size` (compare against `sizeof(TurboCurlRequestInfo)` for forward-compatible field checks), `url` (`#fragment` stripped), `host` (IPv6 literals keep brackets, e.g., `[::1]`), `port` (effective port with `80`/`443` default applied), `is_https`, `method` (ASCII-uppercased), and `path_and_query` (`#fragment` stripped; leading `"/"` added when the path is empty). All string pointers are null-terminated UTF-8 views valid only for the duration of the callback.
- **Thread safety, non-blocking execution, easy-handle reuse, & ownership**: The callback executes synchronously on the single background `curl_multi` event-loop thread, so it **must not perform blocking I/O or long waits** (which would stall all concurrent requests). Implementations must be thread-safe across plugin instances, **must not** retain `easy_handle` beyond the callback invocation, **must not** call `curl_easy_cleanup` or `curl_easy_reset` on `easy_handle`, **must not** throw C++ exceptions across the C ABI boundary, and must keep `user_data` alive for the process lifetime once initialized. Because easy handles are pooled via `curl_easy_reset` and reused across requests (with no per-request teardown hook), apply required options on every request; note that `curl_easy_reset` preserves live handle state such as the connection cache and any host-enabled cookie engine. Returning `false` (or throwing) aborts the request before sending with `DioExceptionType.unknown` and discards the easy handle without returning it to the reuse pool.
- **Option precedence & mandatory invariants**: The plugin applies default options first (`#fragment`-stripped URL, HTTP/2, `CURLOPT_PIPEWAIT`, receive buffer, `CURLOPT_MAXREDIRS` when `followRedirects: true`, transparent decompression when `Accept-Encoding` is unset, strict TLS verification, uppercased method/body/headers), then invokes `TurboCurlRequestConfigurator`, and finally enforces mandatory invariants (`http`/`https` protocol & redirect scheme restrictions, `CURLOPT_FOLLOWLOCATION`, `CURLOPT_NOSIGNAL`, `CURLOPT_CONNECTTIMEOUT_MS` when explicitly specified on the Dio request—clamping positive values to `INT_MAX` ms and passing `0L` for `<= 0` to disable the plugin's connect timer and reset any configurator value back to libcurl's built-in 300s default, deprecated `allowBadCertificates: true` override, and internal `HEADER`/`WRITE`/`XFERINFO` callbacks and `CURLOPT_NOPROGRESS`).
- **Process-lifetime `curl_global_init`**: `curl_global_init(CURL_GLOBAL_ALL)` runs lazily once on the first `CURLM*` initialization, and `curl_global_cleanup()` is intentionally never called on plugin teardown to avoid undefined behavior in multi-threaded host processes.

---

## 7. Local Development (Self-Signed Certificates)

> [!NOTE]
> `TurboHttpAdapter(allowBadCertificates: true)` is **deprecated** and will be removed in an upcoming release now that all platforms support native client customization. Migrate local development setups to the OS configuration or debug-only native factory recipes below.

TLS trust overrides for local development should be scoped strictly to debug builds so insecure verification can never leak into production releases:

- **Android (works for both `OkHttp3` and `Cronet`)**:
  Configure Android's [Network Security Configuration](https://developer.android.com/privacy-and-security/security-config) with `<debug-overrides>` in `android/app/src/main/res/xml/network_security_config.xml` (referenced via `android:networkSecurityConfig="@xml/network_security_config"` in `AndroidManifest.xml`):

  ```xml
  <network-security-config>
      <debug-overrides>
          <trust-anchors>
              <certificates src="user" />
              <!-- Or bundle your local dev CA under res/raw/dev_ca -->
              <!-- <certificates src="@raw/dev_ca" /> -->
          </trust-anchors>
      </debug-overrides>
  </network-security-config>
  ```

- **iOS & macOS (Debug-only localhost override)**:
  Guard local self-signed trust inside `#if DEBUG` and restrict it strictly to your local test host (plus `NSAllowsLocalNetworking` in `Info.plist` if also using cleartext HTTP):

  ```swift
  #if DEBUG
  struct LocalDevSessionFactory: TurboURLSessionFactory {
    func handleAuthenticationChallenge(
      _ challenge: URLAuthenticationChallenge,
      for task: URLSessionTask,
      completionHandler: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void
    ) {
      let space = challenge.protectionSpace
      if space.authenticationMethod == NSURLAuthenticationMethodServerTrust,
         space.host == "localhost" || space.host == "127.0.0.1",
         let trust = space.serverTrust
      {
        completionHandler(.useCredential, URLCredential(trust: trust))
        return
      }
      completionHandler(.performDefaultHandling, nil)
    }
  }

  // Register once on startup (e.g., AppDelegate / MainFlutterWindow) before the first HTTP request:
  try? FlutterTurboFetchPlugin.setSessionFactory(LocalDevSessionFactory())
  #endif
  ```

- **Windows (Debug-only localhost override)**:
  Guard local self-signed trust inside `#ifdef _DEBUG` and restrict it strictly to `localhost` / `127.0.0.1` via `FlutterTurboFetchWinHttpSetRequestConfigurator`:

  ```cpp
  #ifdef _DEBUG
  bool ConfigureLocalDevWinHttpRequest(TurboWinHttpHandle request_handle,
                                       const TurboWinHttpRequestInfo* info,
                                       void* /*user_data*/) {
    if (info->is_https &&
        (wcscmp(info->host, L"localhost") == 0 ||
         wcscmp(info->host, L"127.0.0.1") == 0)) {
      DWORD flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA |
                    SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                    SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                    SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
      return WinHttpSetOption(request_handle, WINHTTP_OPTION_SECURITY_FLAGS,
                              &flags, sizeof(flags)) != FALSE;
    }
    return true;
  }

  // Register once on startup (e.g., wWinMain / FlutterWindow::OnCreate) before the first HTTP request:
  FlutterTurboFetchWinHttpSetRequestConfigurator(
      &ConfigureLocalDevWinHttpRequest, nullptr);
  #endif
  ```

- **Linux (Debug-only localhost override)**:
  Guard local self-signed trust inside `#ifndef NDEBUG` and restrict it strictly to `localhost` / `127.0.0.1` via `flutter_turbo_fetch_curl_set_request_configurator`:

  ```cpp
  #ifndef NDEBUG
  #include <cstring>
  #include <curl/curl.h>
  #include <flutter_turbo_fetch/flutter_turbo_fetch_plugin.h>

  bool ConfigureLocalDevCurlRequest(TurboCurlHandle easy_handle,
                                    const TurboCurlRequestInfo* info,
                                    void* /*user_data*/) {
    if (info->is_https &&
        (std::strcmp(info->host, "localhost") == 0 ||
         std::strcmp(info->host, "127.0.0.1") == 0)) {
      return curl_easy_setopt(easy_handle, CURLOPT_SSL_VERIFYPEER, 0L) ==
                 CURLE_OK &&
             curl_easy_setopt(easy_handle, CURLOPT_SSL_VERIFYHOST, 0L) ==
                 CURLE_OK;
    }
    return true;
  }

  // Register once on startup (e.g., main.cc / my_application_activate) before the first HTTP request:
  flutter_turbo_fetch_curl_set_request_configurator(
      &ConfigureLocalDevCurlRequest, nullptr);
  #endif
  ```
