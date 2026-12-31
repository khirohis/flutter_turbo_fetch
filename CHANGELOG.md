## 0.2.1

* **Cross-Platform Native Contract Alignment & Request Validation**: Unified pre-flight validation across all five native engines (Android `OkHttp3` / `Cronet`, iOS/macOS `URLSession`, Windows `WinHTTP`, and Linux `libcurl`), consistently rejecting non-empty `GET`/`HEAD` request bodies, initial URL `userinfo`, and non-ASCII (`>= 0x80`) or control-character request headers with `DioExceptionType.connectionError`. Aligned single-flight client/session initialization, reentrancy guards, timeout-phase and error classification, and two-stage `maxResponseBytes` enforcement (clamping negative values to `0`).
* **Windows Asynchronous `WinHTTP` Transport (`WINHTTP_FLAG_ASYNC`)**: Migrated the Windows native transport to asynchronous `WINHTTP_FLAG_ASYNC` + `WINHTTP_STATUS_CALLBACK` I/O with synchronized handle closure to eliminate cancellation/shutdown races and worker-thread starvation. Enabled stateless defaults (`WINHTTP_DISABLE_COOKIES` and `WINHTTP_OPTION_AUTOLOGON_POLICY = HIGH`), hardened single-flight initialization and C API configurator invariants, and expanded C++ unit and loopback tests.
* **Android (`OkHttp3` & `Cronet`) Hardening**: Closed Cronet start/cancel and watchdog timer races, tightened `OkHttp3` / `Cronet` phase tracking, TLS error classification, single-flight initialization, and redirect/IPv4 validation, and expanded JVM unit test coverage.
* **Linux (`libcurl`) Hardening**: Hardened `curl_multi` redirect reuse timers, thread-ID shutdown, exception safety, URL/header parsing, and configurator contracts, with expanded C++ unit and loopback test coverage.
* **iOS & macOS (`URLSession`) Hardening**: Closed task registration/cancellation races, tightened `307`/`308` and scheme-restricted redirect handling, enforced fail-closed authentication challenges (`.cancelAuthenticationChallenge`) for unregistered/finished/canceled tasks, aligned `timeoutIntervalForRequest` baseline inheritance and single-flight initialization, and expanded shared Darwin `XCTest` coverage.
* **Documentation & C API Header Refinements**: Updated `README.md`, `docs/`, and the Windows/Linux C API headers (`flutter_turbo_fetch_plugin_c_api.h` and `flutter_turbo_fetch_plugin.h`) to reflect asynchronous `WinHTTP`, cross-platform pre-flight validation rules, Darwin `URLSession` contracts, single-flight/reentrancy guarantees, and configurator `user_data` lifetimes.

## 0.2.0

* **Breaking Change — Dio-Aligned `Content-Type` Handling for `ResponseType.json`**: `TurboTransformer` now checks the response `Content-Type` header via Dio's `Transformer.isJsonMimeType` (`application/json`, `text/json`, `*/*+json`) before decoding JSON, falling back to UTF-8 text decoding (`''` for 0-byte bodies) when `Content-Type` is missing or non-JSON (such as HTML 502 error pages). When upgrading from `0.1.x`, ensure JSON endpoints return a JSON MIME `Content-Type` (or guard against `String` / `null` in `TurboOptions.json` mappers).
* **Breaking Change — Non-Negative `isolateThresholdBytes` Validation**: `TurboTransformer(isolateThresholdBytes: ...)` now throws a `RangeError` for negative values (`< 0`), symmetric with `maxConcurrentIsolates < 1` (`0` continues to offload all non-empty eligible payloads).
* **Custom `responseDecoder` Support**: Added support for Dio's `RequestOptions.responseDecoder` / `BaseOptions.responseDecoder` (sync and async) on `ResponseType.plain` and `ResponseType.json`. Consistent with Dio's `FusedTransformer`, requests specifying a custom `responseDecoder` run on the Main Isolate regardless of `isolateThresholdBytes` (invoked even on 0-byte payloads; empty-string `''` results on JSON MIME responses normalize to `null`), while leaving the default fused UTF-8 → JSON zero-copy Worker Isolate fast path unchanged.
* **Defensive Response Header Merging**: `TurboHttpAdapter` now merges values into a list instead of overwriting if response header keys collide when lowercased.
* **Documentation & Guide Refinements**: Clarified Dio compatibility differences, empty-body mapper contracts, debug-only native TLS registration examples, Linux `libcurl` runtime requirements, benchmark attribution, and reproduction steps across `README.md` and `docs/`.

## 0.1.6

* **Windows `WinHTTP` Native Configurator C API**: Added `FlutterTurboFetchWinHttpSetSessionConfigurator` and `FlutterTurboFetchWinHttpSetRequestConfigurator` in `flutter_turbo_fetch_plugin_c_api.h` (with CMake `PUBLIC` `winhttp` linkage, `TurboWinHttpHandle`, `TurboWinHttpRequestInfo`, and fail-closed one-way initialization locking), enabling custom TLS protocols, mTLS client certificates, proxies, and debug-only trust overrides while preserving default session timeouts and plugin per-request invariants.
* **Linux `libcurl` Native Configurator C API**: Added `flutter_turbo_fetch_curl_set_request_configurator` in `flutter_turbo_fetch_plugin.h` (with CMake `PUBLIC` `libcurl` propagation, `TurboCurlHandle`, `TurboCurlRequestInfo`, and fail-closed one-way initialization locking while keeping `CURLM*` internal), enabling custom CAs, certificate pinning, mTLS, proxies, HTTP protocol tuning, and debug-only trust overrides. Deferred `curl_global_init(CURL_GLOBAL_ALL)` to first multi-handle acquisition and removed `curl_global_cleanup()` from plugin teardown for multi-threaded safety.
* **Documentation & Deprecation Alignment**: Updated `docs/native-client-customization.md` (with Windows and Linux sections plus debug-only local TLS recipes), `docs/design-rationale.md`, `README.md`, and the `@Deprecated` notice on `TurboHttpAdapter(allowBadCertificates: ...)` now that all supported platforms provide native client customization.

## 0.1.5

* **Android Native Client Factories (`OkHttp3` & `Cronet`)**: Added `FlutterTurboFetchOkHttp.setClientFactory` (`OkHttpClientFactory`) and `FlutterTurboFetchCronet.setEngineFactory` (`CronetEngineFactory`) with Gradle `api` transitive dependencies and lazy process-lifetime singletons, enabling certificate pinning, mTLS, proxies, HTTP protocol selection (including QUIC on Cronet), and reusing app-shared clients. Also clamped per-request OkHttp timeouts safely.
* **iOS & macOS `URLSession` Factory**: Added `FlutterTurboFetchPlugin.setSessionFactory` (`TurboURLSessionFactory` / `TurboSessionFactoryError`) with a lazy process-lifetime singleton, allowing in-place `URLSessionConfiguration` customization and `URLAuthenticationChallenge` handling across both iOS and macOS.
* **Deprecated `allowBadCertificates`**: Annotated `TurboHttpAdapter(allowBadCertificates: ...)` as `@Deprecated` in favor of native client factories or OS configuration (such as Android Network Security Config); retained backward compatibility until Windows and Linux native factories are available.
* **Documentation Updates**: Added the Native Client Customization Guide (`docs/native-client-customization.md`), consolidated `TurboTransformer` tuning parameters into `docs/turbo-transformer.md`, streamlined `README.md`, and aligned `docs/design-rationale.md`.

## 0.1.4

* **Dart Layer `dart:developer` Timeline Tracing**: Added zero-overhead-in-release (`dart.vm.product`-guarded) `Timeline` spans (`TurboFetch.nativeFetch`, `TurboFetch.transform`, `TurboFetch.semaphoreWait`, `TurboFetch.offload`, and `TurboFetch.isolateDecode`) for Flutter DevTools and Perfetto profiling without logging sensitive request data.
* **Darwin & Android Build Warning Fixes**: Replaced `unowned(unsafe)` `underlyingQueue` configuration with `OperationQueue.qualityOfService` in the Darwin native layer to eliminate Xcode compiler warnings, and annotated the deprecated Cronet test fake override in Android tests.
* **Auxiliary Profile Frame Benchmark Mode**: Added opt-in Profile-mode UI frame metrics collection (`BENCHMARK_FRAME_METRICS=true`) and exporter support (`--allow-profile`) in the example benchmark suite while keeping Release benchmark exports strictly isolated.

## 0.1.3

* **Android Native Layer Refactoring (`OkHttp3` & `Cronet`)**: Cached configured `OkHttpClient` instances, reduced response-body read overhead, added Cronet direct `ByteBuffer` pooling, async engine initialization, and dedicated watchdog scheduling, and decomposed Cronet execution into focused single-responsibility classes with expanded unit tests.
* **Darwin Native Layer Hardening & Privacy Manifest (`iOS` & `macOS`)**: Extracted task context and `URLSession` helpers, adopted cacheless sessions with concurrent delegate queues, hardened lock, generation, redirect, and header validation, added deterministic timer tests, and bundled `PrivacyInfo.xcprivacy` for both SPM and CocoaPods.
* **Windows Native Layer Refactoring (`WinHTTP`)**: Extracted `WinHttpTransport` and helper modules, added per-origin connection handle caching, optimized direct body reads, header parsing, and request submission, and expanded C++ unit tests.
* **Linux Native Layer Refactoring (`libcurl`)**: Split `libcurl` transport, request context, and helper modules, hardened concurrency and request validation, optimized response dispatch, and expanded C++ unit tests.
* **Documentation Alignment**: Synced `docs/` with the refactored native implementations and streamlined public technical guides and benchmark reports.

## 0.1.2

* **Dart Layer Hardening & Refactoring**: Fixed unhandled asynchronous exceptions during request cancellation, prevented dispatching requests cancelled while reading `requestStream`, added validation requiring `maxConcurrentIsolates >= 1` in `TurboTransformer`, and simplified internal adapter/transformer/options pipelines.
* **Dart Hot-Path Optimizations**: Optimized `TurboHttpAdapter` hot paths, semaphore queueing, and immediate main-isolate handling for empty response payloads.
* **iOS Legacy Device Benchmarks**: Added physical iPhone 6s Release benchmark results under the split-pipeline protocol (`N=10` trials with 1:1 server audit) to `README.md` and the benchmark documentation.

## 0.1.1

* **Android Cronet Engine Support (Opt-in)**: Added build-time Cronet engine selection (`flutter_turbo_fetch.androidEngine=cronet` in `android/gradle.properties`) alongside the default `OkHttp3` engine, excluding `OkHttp3` when Cronet is selected and providing full unit test coverage.
* **Linux HTTP/2 Multiplexing Fix**: Replaced the `CURLSH` + thread-pool design in the Linux native layer with a single-threaded `curl_multi` event loop for reliable HTTP/2 multiplexing and concurrency.
* **Rigorous Multi-Platform Benchmarks**: Refreshed benchmark reports under the split-pipeline protocol (`N=10` trials with 1:1 server audit) across Android (Pixel 10a — `OkHttp3` & `Cronet`), Windows, and Linux.

## 0.1.0

* **Breaking Change — Simplified Public API**: Removed `maxRequestsPerHost` from `TurboHttpAdapter` and all native session managers (`Android`, `iOS`/`macOS`, `Windows`, `Linux`), relying on each platform's native HTTP/2 connection and multiplexing defaults. When upgrading from `0.0.x`, simply remove the `maxRequestsPerHost` argument from `TurboHttpAdapter(...)`.
* **Unified Darwin Tests & CI**: Consolidated iOS and macOS `XCTest` suites under shared `example/darwin/RunnerTests/`, added deterministic cancellation, delegate, and detach coverage, and unified Darwin CI verification across iOS and macOS.
* **Documentation & Guide Refresh**: Restructured `docs/turbo-transformer.md` into JSON usage examples and conceptual sketches, aligned all platform design/benchmark docs with the current implementation, and updated `README.md` links for `pub.dev`.

## 0.0.5

* **Documentation & Tuning Guide**: Added performance tuning guidelines for high-end Apple Silicon devices (tested on iPhone, noting that macOS may also benefit), detailing the sweet spot for `isolateThresholdBytes` (128KiB–256KiB) and concurrency settings to safeguard 120 FPS UI frame budgets.
* **Verified iOS Benchmark Results**: Published physical iPhone release benchmark reports and isolated comparative data against Dio baseline and `dio_http2`.
* **Package Optimization**: Refined `.pubignore` to exclude internal developer tools, raw benchmark datasets, and platform build artifacts, minimizing the published package archive size.

## 0.0.4

* **Linux Platform Support**: Added native Linux desktop support (`Ubuntu 20.04+` / `Debian 11+`, 64-bit x64 / ARM64) powered by C++17 `libcurl` (`libcurl4-openssl-dev`) with HTTP/2 connection sharing (`CURLSH*`) and worker thread pool execution.
* **Pigeon Desktop Code Generation**: Differentiated Pigeon code generation for desktop platforms, adopting standard GObject C API (`--gobject_out`) for Linux adhering to the Flutter GTK architecture and C++ (`--cpp_out`) for Windows.
* **Linux Native 3-Layer Architecture**: Implemented 3-layer separation of concerns (`FlutterTurboFetchPlugin`, `TurboHttpExecutor`, and `TurboSessionManager`) with dedicated C++ unit test suite runnable on WSL2 and Linux environments.

## 0.0.3

* **macOS Platform Support**: Added native macOS desktop support (`macOS 10.15+`) via a unified Darwin (`sharedDarwinSource: true`) implementation powered by `URLSession`, supporting both Swift Package Manager (SPM) and CocoaPods.
* **Darwin 3-Layer Native Architecture**: Refactored the iOS/macOS native layer into a clean 3-layer separation of concerns (`FlutterTurboFetchPlugin`, `TurboHttpExecutor`, and `TurboSessionManager`) with dedicated `XCTest` unit test suites.

## 0.0.2

* **Windows Platform Support**: Added native Windows desktop support (x64 / ARM64) powered by WinHTTP with HTTP/2 multiplexing and OS thread pool execution.
* **Typed `TurboOptions` Factories**: Added `TurboOptions.json`, `TurboOptions.bytes`, and `TurboOptions.plain` factory constructors for compile-time type-safe `mapper` inputs without manual casts.
* **Documentation & Benchmarks**: Added multi-platform performance benchmark reports (Android & Windows) and refined API documentation.

## 0.0.1

* Initial release of `flutter_turbo_fetch`.
* **Platform-Native Batch Reception**: High-performance HTTP/2 networking adapter for `package:dio` powered by OkHttp 3 (Android) and URLSession (iOS), eliminating per-chunk cross-thread jitter.
* **Zero-Copy Worker Isolate Offloading**: `TurboTransformer` with `TransferableTypedData` and fused UTF-8 / JSON decoding for non-blocking UI thread operation.
* **Full Dio Compatibility**: Drop-in support for all standard `ResponseType`s (`json`, `plain`, `bytes`, `stream`).
* **Typed Model Mapping & Safety**: In-isolate domain model mapping via `TurboOptions(mapper: ...)` and payload size bounding via `TurboOptions(maxResponseBytes: ...)`.
