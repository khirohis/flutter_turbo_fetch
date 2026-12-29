# Design Rationale & Technical Justifications (`design-rationale.md`)

This document outlines the background, bottleneck analyses, evaluation of existing packages, and technical justifications behind the architectural decisions of `flutter_turbo_fetch`.

---

## 1. Problem Statement & The Three Fundamental Bottlenecks

In Flutter applications (`package:dio`), making concurrent HTTP/2 requests for medium-to-large JSON payloads (tens of KiB to hundreds of KiB or more) can degrade throughput and cause UI stutter due to three compounding structural bottlenecks *(based on the architectures of the compared packages as evaluated at design time)*:

1. **Limitations of Pure Dart Implementations (`dio_http2_adapter` / `package:http2`)**
   - Both the initial client stream receive window and the connection-level receive window are hardcoded to the RFC default of **65,535 bytes (~64KiB)** (the connection window is hidden internally and cannot be configured). Under concurrent requests exceeding 64KiB in aggregate, communication stalls frequently while awaiting `WINDOW_UPDATE` frames.
   - All streams multiplex over a single `SecureSocket` per host, serializing BoringSSL TLS decryption. Furthermore, parsing granular frames (typically <= 16KiB) monopolizes the single event loop of the Main Isolate.

2. **Overhead of Standard Native Adapters (`native_dio_adapter`: `cronet_http` / `cupertino_http`)**
   - Because these adapters adhere to the streaming interface of `package:http` (`StreamedResponse`), they incur **continuous FFI notifications, memory copies, and round-trip ping-pong for every small chunk (16KiB to 32KiB)** between Native and Dart (Main Isolate).
   - **Android (`cronet_http`)**: Incurs initial dynamic loading latency from Google Play Services (GMS), followed by pull-based ping-pong where Dart must repeatedly invoke `urlRequest.read(byteBuffer)` for each individual chunk.
   - **iOS (`cupertino_http`)**: Relies on `URLSessionDataDelegate`, causing body streaming to pause upon header arrival (`didReceiveResponse:`) until Dart's Main Isolate returns a `ResponseAllow` decision, along with FFI overhead on every `didReceiveData:`.

3. **Main Isolate Event Loop Starvation from JSON Parsing (Secondary Impact)**
   - Dio's standard `BackgroundTransformer` synchronously executes `utf8.decode` on the Main Isolate (allocating multi-megabyte intermediate `String`s) before handing data off to another Isolate. Moreover, it spawns unconstrained `compute` (`Isolate.run`) instances for payloads over 50KiB, causing thread saturation and context-switch churn under high concurrency.
   - When the Main Isolate blocks for even a few milliseconds, chunk processing and window update requests for other active network streams freeze, creating cascading application-level Head-of-Line (HoL) blocking.

---

## 2. Evaluation of Existing `pub.dev` Packages

*Comparison based on each package's architecture as evaluated at design time.*

| Package | Underlying Engine | Chunk Concatenation | Evaluation & Decision |
| :--- | :--- | :--- | :--- |
| **`native_dio_adapter`**<br>(`cronet_http` / `cupertino_http`) | Android: Cronet<br>iOS: `URLSessionDataDelegate` | **Dart side**<br>(Fragmented chunk ping-pong) | **Not Adopted**<br>Adherence to `StreamedResponse` causes per-chunk FFI round-trips and iOS header-pause latency that cannot be bypassed. |
| **`ok_http`** | Android: `OkHttp3` (`jnigen`) | **Dart side**<br>(Stream consumption) | **Not Adopted**<br>Constrained by the streaming model of `package:http`, missing out on the efficiency of batch native aggregation. |
| **`rhttp`** | All platforms: Rust `reqwest` + `tokio` | **Rust side batch concatenation** | **Not Adopted**<br>While offering batch byte assembly in Rust (`Body.bytes`), bundling static Rust binaries inflates app size by several MiB, bypasses platform TLS session caches and system certificate/proxy integration, and introduces Rust toolchain dependencies. |
| **`flutter_turbo_fetch`**<br>(This plugin) | **Android: `OkHttp3` (default) / `Cronet` (opt-in)**<br>**iOS / macOS: `URLSession`**<br>**Windows: `WinHTTP`**<br>**Linux: `libcurl` (`curl_multi`)** | **Platform-Native Background Batch Reception** | **Adopted Architecture**<br>Leverages platform-standard, lightweight network stacks. Completes chunk assembly entirely in native background memory and delivers a single, unified `Uint8List` to Dart via Pigeon in one trip. |

---

## 3. Technical Foundations of the Core Design Principles

### 3.1 Why not parse JSON in the native layer?

Parsing JSON in native code (Kotlin / Swift / C++) cannot directly allocate Dart heap objects (`Map` / `List`). Doing so would require **double serialization** (native encoding into a binary codec followed by Dart deserialization), which typically negates the benefit of native parsing compared with passing raw bytes. Keeping the native layer focused on **batch assembly and a single-trip return of raw byte arrays (`Uint8List`)** keeps the bridge simple and fast.

### 3.2 Why `OkHttp3` as Default and `Cronet` as Build-Time Opt-In on Android?

`OkHttp3` is the default Android engine because it requires zero extra app setup or Google Play Services (GMS) dependency, defaults its HTTP/2 initial window size to an expanded **16MiB**, and assembles responses directly into a single `ByteArray` via bounded streaming reads with two-stage `maxResponseBytes` early abort—reducing intermediate buffering and helping keep peak memory bounded.

For applications that need maximum native C++ HTTP/2 throughput (and HTTP/3 / QUIC support—disabled by default, configurable via the Cronet engine factory; see §3.7), `flutter_turbo_fetch` also provides **build-time `Cronet` selection** (`flutter_turbo_fetch.androidEngine=cronet`). Selecting Cronet excludes `OkHttp3` completely from the APK/AAB and lets the app choose its preferred provider (`play-services-cronet` or `cronet-embedded`), while still buffering chunks natively in Kotlin/JVM before a single-trip Pigeon return—avoiding the per-chunk Dart FFI ping-pong of `cronet_http`.

### 3.3 Why avoid `URLSessionDataDelegate` on iOS / macOS?

Streaming via `URLSessionDataDelegate` incurs cross-thread, cross-language signaling overhead for every `didReceiveResponse:` and `didReceiveData:` invocation. By deliberately omitting `URLSessionDataDelegate` and adopting `dataTask(with:completionHandler:)` across the shared Darwin (`iOS` / `macOS`) implementation, header negotiation through chunk concatenation stays entirely within Apple's native CFNetwork pipeline (C/C++ background engine). The shared `URLSession` disables HTTP disk cache, implicit cookie persistence, and credential storage by default (see §3.7 for host customization and singleton lifetime) to avoid duplicate body retention and stay consistent with other platforms, while executing delegate callbacks on a bounded concurrent queue to prevent Head-of-Line blocking under HTTP/2 bursts. `URLSessionTaskDelegate` is used strictly for per-task redirect policy, authentication challenge delegation (including deprecated `allowBadCertificates` compatibility), and timeout phase tracking alongside direct cancellation via `URLSessionDataTask`.

### 3.4 Why Asynchronous `WinHTTP` (`winhttp.dll` with `WINHTTP_FLAG_ASYNC`) on Windows?

Windows provides `WinHTTP` as a system-level C API baked directly into the OS (`winhttp.dll`, zero external binary footprint). Enabling `WINHTTP_PROTOCOL_FLAG_HTTP2` on a shared asynchronous `HINTERNET` session (`WINHTTP_FLAG_ASYNC`) enables OS-managed SChannel TLS and HTTP/2 multiplexing across concurrent requests, while a bounded per-origin connection handle cache avoids repeated connection setup overhead. Following Microsoft's official WinHTTP concurrency rules, requests are dispatched from a lightweight Windows Thread Pool (`TP_POOL`) so setup and configurator hooks never block the Flutter UI thread, and all subsequent network I/O is driven asynchronously by `WINHTTP_STATUS_CALLBACK` without tying up OS threads during I/O waits. Because asynchronous WinHTTP API calls return immediately, handle closure via `WinHttpCloseHandle` can be synchronized cleanly against active API submissions to prevent ABA and use-after-close races while still enabling immediate cross-thread cancellation, and request context lifetimes are pinned via `WINHTTP_OPTION_CONTEXT_VALUE` until `WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING` arrives. Response chunks are read directly into the result `std::vector<uint8_t>` on `WINHTTP_CALLBACK_STATUS_READ_COMPLETE` without intermediate copies.

### 3.5 Why `libcurl` with a Single-Threaded `curl_multi` Event Loop on Linux?

On Linux, `libcurl` is the de facto system networking library, typically linked with the host distribution's TLS library (such as OpenSSL) and `nghttp2` to provide HTTP/2 multiplexing without custom protocol reimplementation. Rather than running separate `curl_easy_perform` worker threads with `CURLSH*` (which cannot multiplex concurrent HTTP/2 streams over a single TCP connection), `flutter_turbo_fetch` drives all in-flight transfers through a **single background `curl_multi` event loop** (`CURLM*` with HTTP/2 multiplexing enabled). This keeps blocking network I/O off the GTK/Flutter main loop, supports true HTTP/2 stream multiplexing across concurrent requests, and allows deterministic cross-thread cancellation without handle teardown races. Completed responses are assembled into contiguous `std::vector<uint8_t>` buffers and dispatched back to the GTK main thread via GLib main-loop idle dispatch (`g_idle_add_full` with teardown-safe cleanup) and Pigeon GObject integration.

### 3.6 Why semaphore-governed `Isolate.run` instead of persistent worker pools (`SendPort.send`)?

Persistent worker pools require returning results via `SendPort.send(result)`, which performs a transitive deep copy of the decoded object graph across isolated heaps and adds substantial overhead on large payloads. In contrast, `Isolate.run` leverages `Isolate.exit` upon worker termination, transferring ownership of the object graph across the Isolate boundary in **$O(1)$ without deep copies**.

### 3.7 Why platform-specific native client factories and OS-specific client lifetimes?

TLS trust policies, certificate pinning, mTLS identities, and shared native clients are inherently platform-native concerns that cannot be expressed safely or portably across a Dart/Pigeon schema without leaking security knobs or duplicating native state. Exposing small, platform-native static factories or handle configurators that receive a **pre-configured** builder/configuration or handle (`OkHttpClient.Builder`, `CronetEngine.Builder`, in-place `URLSessionConfiguration`, in-place WinHTTP `HINTERNET` session/request configurators, or in-place `libcurl` `CURL*` per-request configurators) preserves the plugin's HTTP/2, connection-pooling, and redirect safety invariants while letting apps integrate cleanly with native networking stacks.

Client lifetimes deliberately follow OS conventions:

- **Android (`OkHttp3` / `Cronet`) & Darwin (`URLSession`)**: Lazily initialized as **process-lifetime singletons**. Engine detach cancels only that engine's in-flight requests without shutting down the underlying client/session, preventing ownership conflicts when apps return an existing shared client and preserving warm HTTP/2 connection pools across engine re-attach.
- **Windows (`WinHTTP`) & Linux (`libcurl`)**: Owned exclusively by the plugin instance and **fully released on plugin teardown** alongside worker/event-loop thread shutdown, matching desktop plugin lifecycle expectations and ensuring clean resource reclamation.

---

## 4. Evaluation of Dart ⇄ Native Communication Bridges

### Option A: Pigeon (`StandardMessageCodec` + Type-Safe Code Generation) — **Adopted**

- Returns completed byte arrays as `byte[]` on Android, `FlutterStandardTypedData(bytes: Data)` on iOS/macOS, `std::vector<uint8_t>` on Windows (C++), and `const uint8_t*` (`FlValue` uint8 list) on Linux (GObject) in a single IPC trip per request.
- Because the Native ⇄ Dart boundary is crossed **once per request** (single-trip) rather than once per chunk, the single Platform Channel copy remains small compared with per-chunk FFI ping-pong, while subsequent Dart Isolate handoffs stay $O(1)$ zero-copy.
- Provides clean thread safety, asynchronous background callback support, and compile-time type safety.

### Option B: Raw FFI / JNI (`jnigen` / `ffigen`) — **Not Adopted**

- While theoretically eliminating one memory copy, it significantly increases implementation complexity regarding asynchronous callback lifecycles, garbage collection integration (`Finalizer`), and thread synchronization without meaningful real-world performance gains for batch transfers.
