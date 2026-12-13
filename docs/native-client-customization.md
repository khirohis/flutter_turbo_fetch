# Native Client Customization Guide (`native-client-customization.md`)

`flutter_turbo_fetch` allows host applications to customize the underlying platform-native HTTP client (for example, certificate pinning, custom CA roots, mTLS, proxies, QUIC, or reusing an existing app-shared client) through platform-specific static registration APIs—without adding security-sensitive options to Dart or breaking the plugin's HTTP/2, connection-pooling, or redirect safety invariants.

---

## 1. Platform Support & Common Contracts

| Platform / Engine | Status | Public Registration API | Client Lifetime |
| :--- | :---: | :--- | :--- |
| **Android (`OkHttp3`, default)** | Supported | `FlutterTurboFetchOkHttp.setClientFactory` (`OkHttpClientFactory`) | Process-lifetime singleton |
| **Android (`Cronet`, opt-in)** | Supported | `FlutterTurboFetchCronet.setEngineFactory` (`CronetEngineFactory`) | Process-lifetime singleton |
| **iOS & macOS (`URLSession`)** | Supported | `FlutterTurboFetchPlugin.setSessionFactory` (`TurboURLSessionFactory`) | Process-lifetime singleton |
| **Windows (`WinHTTP`)** | Planned | C API pre-send handle hook (`flutter_turbo_fetch_plugin_c_api.h`) | Released on plugin teardown |
| **Linux (`libcurl`)** | Planned | C API pre-send handle hook (`flutter_turbo_fetch_plugin.h`) | Released on plugin teardown |

### Shared Lifecycle & Safety Contracts (Android & Darwin)

- **Register before the first request**: Call the platform factory setter once during app startup (`Application.onCreate()` on Android, `AppDelegate` on iOS/macOS) before Dart issues its first HTTP request.
- **Lazy initialization**: The underlying client/engine/session is created lazily on the first HTTP request—never during plugin registration or Flutter engine attach.
- **Fail-closed re-registration**: Before the first request, you may overwrite the factory or reset it to defaults by passing `null` / `nil`. Calling the setter **after** the client has already been initialized throws an error (`IllegalStateException` on Android, `TurboSessionFactoryError.alreadyInitialized` on iOS/macOS) to prevent silent misconfiguration. Runtime hot-swapping is not supported.
- **Recovery on factory failure**: If your factory throws an exception during initialization, the client remains uninitialized and the triggering request fails with `DioExceptionType.unknown`. You may register a replacement factory or retry cleanly.
- **Process-lifetime singleton**: Detaching a Flutter engine cancels only that engine's in-flight requests and **never** shuts down or invalidates the shared client/engine/session, making app-wide client sharing and engine re-attach safe.

---

## 2. Android — OkHttp3 (Default Engine)

When using the default `OkHttp3` engine, `flutter_turbo_fetch` exposes `OkHttpClient` transitively via Gradle `api` and passes a pre-configured `OkHttpClient.Builder` (HTTP/2 + HTTP/1.1, `ConnectionPool(16, 5 min)`, `Dispatcher(maxRequests = 64, maxRequestsPerHost = 32)`) to your factory.

Per-request timeouts, redirect policy, and the deprecated `allowBadCertificates` flag are derived via `baseClient.newBuilder()` (using a bounded cache), so derived clients inherit your TLS/pinning configuration and share the same `ConnectionPool` and `Dispatcher`.

### 2.1 Certificate Pinning (Kotlin)

```kotlin
import android.app.Application
import io.github.khirohis.flutter_turbo_fetch.FlutterTurboFetchOkHttp
import okhttp3.CertificatePinner

class MyApplication : Application() {
    override fun onCreate() {
        super.onCreate()
        FlutterTurboFetchOkHttp.setClientFactory { defaultBuilder ->
            defaultBuilder
                .certificatePinner(
                    CertificatePinner.Builder()
                        .add("api.example.com", "sha256/AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=")
                        .build()
                )
                .build()
        }
    }
}
```

### 2.2 Reusing an Existing App-Shared `OkHttpClient`

Because the plugin retains the returned `OkHttpClient` for the process lifetime and never shuts down its dispatcher or connection pool on Flutter engine detach, you can safely return an instance shared with Retrofit, Coil, or other native libraries:

```kotlin
FlutterTurboFetchOkHttp.setClientFactory { _ ->
    myAppSharedOkHttpClient
}
```

### 2.3 Java Interoperability

`FlutterTurboFetchOkHttp.setClientFactory` is annotated with `@JvmStatic` and accepts the SAM interface `OkHttpClientFactory`:

```java
import io.github.khirohis.flutter_turbo_fetch.FlutterTurboFetchOkHttp;

FlutterTurboFetchOkHttp.setClientFactory(defaultBuilder ->
    defaultBuilder
        .certificatePinner(myCertificatePinner)
        .build()
);
```

---

## 3. Android — Cronet (Build-Time Opt-In Engine)

To switch Android from `OkHttp3` to `Cronet` at build time—while **completely excluding `OkHttp3`** from your APK/AAB—add the following property to your app's `android/gradle.properties`:

```properties
flutter_turbo_fetch.androidEngine=cronet
```

### 3.1 Add a Cronet Provider Dependency

`flutter_turbo_fetch` depends only on the Cronet API artifact (`org.chromium.net:cronet-api`, exposed transitively via Gradle `api`). Add your chosen provider in `android/app/build.gradle(.kts)`:

- **Google Play Services (minimal APK size, recommended)**:
  - `implementation("com.google.android.gms:play-services-cronet:<version>")`
  - Call `CronetProviderInstaller.installProvider(context)` on app startup before making requests.
- **Standalone Embedded (works without GMS, larger APK size)**:
  - `implementation("org.chromium.net:cronet-embedded:<version>")` (or `cronet-bundled` for newer `500.x` artifacts).

### 3.2 Customizing `CronetEngine` (`FlutterTurboFetchCronet.setEngineFactory`)

`FlutterTurboFetchCronet.setEngineFactory` passes a pre-configured `CronetEngine.Builder` (HTTP/2 enabled, QUIC disabled) and is also `@JvmStatic` / SAM-compatible for Java callers. You can customize the builder or return an existing app-shared `CronetEngine`:

```kotlin
import android.app.Application
import io.github.khirohis.flutter_turbo_fetch.FlutterTurboFetchCronet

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

- **`allowBadCertificates: true` is not supported** by Cronet's standard API and fails immediately with `DioExceptionType.unknown`. Use Android's Network Security Config XML for local self-signed certificates (see §5).
- **Non-empty request bodies must include a `Content-Type` header**; requests with a non-empty body and no `Content-Type` fail with `DioExceptionType.connectionError`.
- **Non-followed redirects (`followRedirects: false`)**: 3xx responses return their status code and headers (including `Location`) with an empty body (`Uint8List(0)`).

---

## 4. iOS & macOS — `URLSession` (Unified Darwin API)

On both iOS (`13.0+`) and macOS (`10.15+`), register a Swift `TurboURLSessionFactory` via `FlutterTurboFetchPlugin.setSessionFactory(_:)` before the first HTTP request.

The plugin creates a default `.ephemeral` `URLSessionConfiguration` with HTTP cache, implicit cookie persistence, and credential storage disabled, and passes it **in-place** to `configure(_:)` (structurally preventing `.background` configuration crashes). The `URLSession` instance itself, `TurboSessionTaskDelegate`, redirect scheme filtering (`http` / `https` only), and the bounded concurrent `delegateQueue` remain managed by the plugin.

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

// Register once on startup (e.g., in AppDelegate) before issuing requests:
try FlutterTurboFetchPlugin.setSessionFactory(MySessionFactory())
```

### 4.2 Important Darwin Contracts

- **Thread safety & one-shot completion**: `handleAuthenticationChallenge(_:for:completionHandler:)` is invoked on a bounded concurrent background `OperationQueue` (2–8 concurrent operations). Implementations **must be thread-safe** and **must invoke `completionHandler` exactly once** on every code path (omitting it stalls the task).
- **No strong UI references**: Because the factory is retained for the lifetime of the process, do not capture strong references to `UIViewController`, `NSWindow`, or other UI lifecycle objects.
- **Error handling**:
  - Calling `setSessionFactory(_:)` after the shared `URLSession` has already been initialized throws `TurboSessionFactoryError.alreadyInitialized`.
  - Throwing an error from `configure(_:)` aborts session creation, leaves the session uninitialized, and returns `DioExceptionType.unknown` to the triggering request.
- **Deprecated `allowBadCertificates` precedence**: During the transition period, if a request explicitly enables `allowBadCertificates: true` and receives an `NSURLAuthenticationMethodServerTrust` challenge with a valid `SecTrust`, the deprecated compatibility path takes precedence; all other challenges (including `allowBadCertificates: false`, non-server-trust challenges, or mTLS) delegate to `handleAuthenticationChallenge`.

---

## 5. Local Development (Self-Signed Certificates)

> [!NOTE]
> `TurboHttpAdapter(allowBadCertificates: true)` is **deprecated** and will be removed once all platforms (including Windows and Linux) support native client factories. Migrate local development setups to the OS configuration or debug-only native factory recipes below.

TLS trust overrides for local development should be scoped strictly to debug builds so insecure verification can never leak into production releases:

- **Android (works for both `OkHttp3` and `Cronet`)**:
  Configure Android's [Network Security Configuration](https://developer.android.com/privacy-and-security/security-config) with `<debug-overrides>` in `android/app/src/main/res/xml/network_security_config.xml` (referenced from `AndroidManifest.xml`):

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
  Guard local self-signed trust inside `#if DEBUG` and restrict it strictly to your local test host (alongside `NSAllowsLocalNetworking` in `Info.plist` when needed):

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
  #endif
  ```
