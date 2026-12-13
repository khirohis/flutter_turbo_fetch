# Native Client Customization Guide (`native-client-customization.md`)

`flutter_turbo_fetch` lets host apps customize the platform-native HTTP client (certificate pinning, custom CAs, mTLS, proxies, QUIC, or shared app clients) via platform-specific static APIs—without adding security-sensitive options to Dart or breaking HTTP/2, connection-pooling, or redirect safety invariants.

---

## 1. Platform Support & Common Contracts

| Platform / Engine | Status | Public Registration API | Client Lifetime |
| :--- | :---: | :--- | :--- |
| **Android (`OkHttp3`, default)** | Supported | `FlutterTurboFetchOkHttp.setClientFactory` (`OkHttpClientFactory`) | Process-lifetime singleton |
| **Android (`Cronet`, opt-in)** | Supported | `FlutterTurboFetchCronet.setEngineFactory` (`CronetEngineFactory`) | Process-lifetime singleton |
| **iOS & macOS (`URLSession`)** | Supported | `FlutterTurboFetchPlugin.setSessionFactory` (`TurboURLSessionFactory`) | Process-lifetime singleton |
| **Windows (`WinHTTP`)** | Planned | Planned (C API hook) | Released on plugin teardown |
| **Linux (`libcurl`)** | Planned | Planned (C API hook) | Released on plugin teardown |

### Shared Lifecycle & Safety Contracts (Android & Darwin)

- **Lazy initialization & startup registration**: Register once on startup before the first request (`Application.onCreate()` on Android; `AppDelegate.application(_:didFinishLaunchingWithOptions:)` before `super` on iOS; `MainFlutterWindow.awakeFromNib()` before creating `FlutterViewController` / registering plugins—or `AppDelegate.init()`—on macOS). The underlying client/engine/session is created lazily on the first HTTP request—never during plugin registration or Flutter engine attach.
- **Re-registration & failure recovery**: Before first initialization, you may overwrite the factory or reset it to defaults by passing `null` / `nil`. Calling the setter **after** initialization throws (`IllegalStateException` on Android, `TurboSessionFactoryError.alreadyInitialized` on Darwin; runtime hot-swapping is not supported). If your factory throws during creation, the client remains uninitialized, the request fails with `DioExceptionType.unknown`, and you may re-register or retry cleanly.
- **Process-lifetime singleton**: Detaching a Flutter engine cancels only that engine's in-flight requests and **never** shuts down or invalidates the shared client/engine/session, keeping app-shared clients and engine re-attach safe.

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
                        .add("api.example.com", "sha256/AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=")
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

---

## 3. Android — Cronet (Build-Time Opt-In Engine)

To switch Android from `OkHttp3` to `Cronet` at build time—while **completely excluding `OkHttp3`** from your APK/AAB—add the following property to your app's `android/gradle.properties`:

```properties
flutter_turbo_fetch.androidEngine=cronet
```

### 3.1 Add a Cronet Provider Dependency

`flutter_turbo_fetch` depends only on the Cronet API artifact (`org.chromium.net:cronet-api`, exposed transitively via Gradle `api`). Add your chosen provider in `android/app/build.gradle(.kts)`:

- **Google Play Services (minimal APK size, recommended for GMS devices)**:
  - `implementation("com.google.android.gms:play-services-cronet:<version>")`
  - Call `CronetProviderInstaller.installProvider(context)` on app startup and wait for its asynchronous `Task` to complete before issuing requests (requires Google Play Services).
- **Standalone Embedded (works without GMS, larger APK size)**:
  - `implementation("org.chromium.net:cronet-embedded:<version>")` (or `cronet-bundled` for newer `500.x` artifacts). Use this if your app targets devices without Google Play Services.

### 3.2 Customizing `CronetEngine` (`FlutterTurboFetchCronet.setEngineFactory`)

`FlutterTurboFetchCronet.setEngineFactory` passes a pre-configured `CronetEngine.Builder` (HTTP/2 enabled, QUIC disabled) and is also `@JvmStatic` / SAM-compatible for Java callers. You can customize the builder (including HTTP/1.1, HTTP/2, and HTTP/3 / QUIC protocol selection) or return an existing app-shared `CronetEngine`:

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

- **`allowBadCertificates: true` is not supported** by Cronet's standard API and fails immediately with `DioExceptionType.unknown`. Use Android's Network Security Config XML for local self-signed certificates (see [Section 5](#5-local-development-self-signed-certificates)).
- **Non-empty request bodies must include a `Content-Type` header**; requests with a non-empty body and no `Content-Type` fail with `DioExceptionType.connectionError`.
- **Non-followed redirects (`followRedirects: false`)**: 3xx responses return their status code and headers (including `Location`) with an empty body (`Uint8List(0)`).

---

## 4. iOS & macOS — `URLSession` (Unified Darwin API)

On both iOS (`13.0+`) and macOS (`10.15+`), register a Swift `TurboURLSessionFactory` via `FlutterTurboFetchPlugin.setSessionFactory(_:)`. The plugin creates a default `.ephemeral` `URLSessionConfiguration` (HTTP cache, implicit cookies, and credential storage disabled) and passes it **in-place** to `configure(_:)`—structurally preventing `.background` configuration crashes—while keeping `URLSession`, the underlying task delegate, redirect scheme filtering (`http` / `https` only), and the bounded concurrent `delegateQueue` managed by the plugin. HTTP protocol version selection (HTTP/1.1 vs. HTTP/2) cannot be forced via `URLSessionConfiguration` and remains negotiated automatically by the OS.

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
  assertionFailure("Failed to register session factory: \(error)")
}
```

### 4.2 Important Darwin Contracts

- **Thread safety & one-shot completion**: `handleAuthenticationChallenge(_:for:completionHandler:)` is invoked on a bounded concurrent background `OperationQueue` (2–8 concurrent operations). Implementations **must be thread-safe** and **must invoke `completionHandler` exactly once** on every code path (omitting it stalls the task).
- **No strong UI references**: Because the factory is retained for the lifetime of the process, do not capture strong references to `UIViewController`, `NSWindow`, or other UI lifecycle objects.
- **Deprecated `allowBadCertificates` precedence**: If a request sets `allowBadCertificates: true` and receives an `NSURLAuthenticationMethodServerTrust` challenge with a valid `SecTrust`, the deprecated path takes precedence; all other challenges delegate to `handleAuthenticationChallenge`.

---

## 5. Local Development (Self-Signed Certificates)

> [!NOTE]
> `TurboHttpAdapter(allowBadCertificates: true)` is **deprecated** and will be removed once all platforms (including Windows and Linux) support native client factories. Migrate local development setups to the OS configuration or debug-only native factory recipes below.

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
  #endif
  ```
