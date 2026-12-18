# flutter_turbo_fetch

[![pub package](https://img.shields.io/pub/v/flutter_turbo_fetch.svg)](https://pub.dev/packages/flutter_turbo_fetch)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](https://opensource.org/licenses/MIT)

A high-performance, non-blocking networking plugin for Flutter (`package:dio`).

`flutter_turbo_fetch` replaces traditional Dart-based HTTP streaming bottlenecks with **platform-native single-trip batch reception** (Android `OkHttp3` or optional `Cronet` / iOS & macOS `URLSession` / Windows `WinHTTP` / Linux `libcurl`) and **`O(1)` zero-copy Isolate transfer** (`TransferableTypedData` + semaphore-governed `Isolate.run`). It is designed to keep the UI thread unblocked and aim for silky-smooth 60/120 FPS responsiveness even under heavy parallel HTTP/2 JSON, text, or binary workloads.

---

## ✨ Features

- **Native HTTP/2 Batch Reception**: Single-trip handoff with zero per-chunk FFI overhead via platform-native buffering (OkHttp3 / Cronet, URLSession, WinHTTP, & libcurl), using HTTP/2 when negotiated (with automatic HTTP/1.1 fallback).
- **Non-Blocking UI Thread**: Helps avoid UI jank on large payloads (>= 24KiB) by offloading parsing and mapping to worker Isolates via `O(1)` zero-copy `TransferableTypedData` transfer.
- **In-Worker Model Mapping**: Directly parses and instantiates domain models inside worker Isolates.
- **Full Dio Compatibility**: Drop-in replacement supporting all 4 standard `ResponseType`s *(note: `ResponseType.stream` buffers the full body natively before returning; see Tips below for streaming/SSE guidance)*.
- **Native Client Customization**: Customize Android (`OkHttp3` / `Cronet`), iOS/macOS (`URLSession`), Windows (`WinHTTP`), and Linux (`libcurl`) clients for certificate pinning, mTLS, proxies, or app-shared clients.

---

## 📋 Requirements & Compatibility

| Platform / Dependency | Supported Version | Status |
| :--- | :--- | :--- |
| **Flutter** | `>= 3.24.0` | Supported |
| **Dart** | `^3.5.0` | Supported |
| **Dio** | `^5.4.0` | Supported |
| **Android** | `minSdk = 24` (Android 7.0+) • `OkHttp3` (default) or `Cronet` | Tested & Benchmarked (Pixel 10a, OkHttp3 & Cronet) |
| **iOS** | `iOS 13.0+` • `URLSession` (SPM & CocoaPods) | Tested & Benchmarked (iPhone 17 & iPhone 6s, Release) |
| **macOS** | `macOS 10.15+` • `URLSession` (SPM & CocoaPods) | Tested (Benchmarking Pending) |
| **Windows** | `Windows 10 (1809+)` (64-bit) • `WinHTTP` (`winhttp.dll`) | Tested & Benchmarked |
| **Linux** | `Ubuntu 20.04+ / Debian 11+` (64-bit) • `libcurl` | Tested & Benchmarked |
| **Web** | Not Supported | Out of Scope |

> [!NOTE]
>
> - **Mobile & Desktop Benchmarks**: Split-pipeline rigorous Release benchmarks (`N=10` trials + 1:1 server audit) are published for [Android (`OkHttp3` & `Cronet`)](https://github.com/khirohis/flutter_turbo_fetch/blob/main/docs/benchmarks/android.md), [iOS](https://github.com/khirohis/flutter_turbo_fetch/blob/main/docs/benchmarks/ios.md), [Windows](https://github.com/khirohis/flutter_turbo_fetch/blob/main/docs/benchmarks/windows.md), and [Linux](https://github.com/khirohis/flutter_turbo_fetch/blob/main/docs/benchmarks/linux.md).
> - **macOS Status**: Native implementation is complete and unit/integration-tested; formal end-to-end performance benchmarking report is pending.
> - **Web**: Web is not supported due to native OS transport requirements.

---

## 📦 Installation

Add `flutter_turbo_fetch` and `dio` to your Flutter project:

```bash
flutter pub add flutter_turbo_fetch dio
```

Or add them directly to your `pubspec.yaml`:

```yaml
dependencies:
  dio: ^5.4.0
  flutter_turbo_fetch: ^0.1.6
```

---

## 💡 Quick Start

Configure a single `Dio` instance once at application startup.

`TurboOptions` inherits Dio's standard `responseType = ResponseType.json` default. By passing `mapper`, JSON decoding and domain model instantiation (`.fromJson`) execute **entirely inside a Worker Isolate** for payloads >= 24KiB, returning typed objects across the Isolate boundary in `O(1)` without deep copies:

```dart
import 'package:dio/dio.dart';
import 'package:flutter_turbo_fetch/flutter_turbo_fetch.dart';

final dio = Dio()
  ..httpClientAdapter = TurboHttpAdapter()
  ..transformer = TurboTransformer();

// 1. Define your domain model
class UserModel {
  UserModel.fromJson(Map<String, dynamic> json)
      : id = json['id'] as int,
        name = json['name'] as String;

  final int id;
  final String name;
}

// 2. Fetch directly as a typed model (parsed in a background Isolate when >= 24KiB)
final response = await dio.get<UserModel>(
  'https://api.example.com/users/1',
  options: TurboOptions.json<UserModel>(
    mapper: (json) => UserModel.fromJson(json as Map<String, dynamic>),
  ),
);

final UserModel user = response.data!;
print('User: ${user.name}');
```

> [!TIP]
>
> - **In-Isolate Mapper**: To run inside worker Isolates, `mapper` should be a top-level function, `static` method, or pure closure without capturing external mutable state.
> - **Typed Factories**: Use `TurboOptions.json`, `TurboOptions.bytes`, or `TurboOptions.plain` to automatically bind `responseType` and type `mapper` parameters (e.g. `Uint8List` for Protobuf/FlatBuffers).
> - **Defensive Payload Guard**: Terminate oversized responses early with `TurboOptions(maxResponseBytes: 10 * 1024 * 1024)` (throws `DioExceptionType.unknown` when exceeded).
> - **Standard Dio Features**: Supports Dio's `CancelToken`, `connectTimeout`, `sendTimeout`, `receiveTimeout`, `followRedirects` *(note: `maxRedirects` uses native OS client defaults)*, `responseDecoder`, and `Content-Type`-aware `ResponseType.json` decoding.
> - **When Not to Use**: Because responses are buffered natively in full before returning (even for `ResponseType.stream`), use a separate `Dio` instance with standard `IOHttpClientAdapter` for SSE / infinite streams or very large file downloads requiring incremental `onReceiveProgress`.

---

## ⚙️ Platform Setup

### Android

Ensure internet permission is declared in `android/app/src/main/AndroidManifest.xml`:

```xml
<uses-permission android:name="android.permission.INTERNET" />
```

- **R8 / ProGuard**: Rules for `OkHttp3` (and Cronet providers) are bundled automatically.

### iOS & macOS

- **iOS**: No extra permissions are required for HTTPS. For local HTTP/self-signed testing, configure `NSAppTransportSecurity` (`NSAllowsLocalNetworking: true`) in `ios/Runner/Info.plist`.
- **macOS**: When App Sandbox is enabled, add `<key>com.apple.security.network.client</key><true/>` to both `macos/Runner/DebugProfile.entitlements` and `macos/Runner/Release.entitlements`.

### Windows

No additional setup is required. The plugin links directly against the Windows OS system component `winhttp.dll`.

### Linux

On Debian/Ubuntu, install `libcurl` and OpenSSL development headers on your build machine (or the equivalent `libcurl` development package on other distributions):

```bash
sudo apt-get update && sudo apt-get install -y libcurl4-openssl-dev
```

Because `libcurl` is dynamically linked, target Linux machines also require the `libcurl` runtime library (e.g., `libcurl4` / `libcurl4t64`, preinstalled on most desktop distributions).

---

## 🔧 Configuration & Customization

| Area | What You Can Customize | Guide |
| :--- | :--- | :--- |
| **Dart Layer (`TurboTransformer` / `TurboOptions`)** | Worker Isolate threshold (`isolateThresholdBytes`), concurrency limit (`maxConcurrentIsolates`), payload size guard (`maxResponseBytes`), and in-Isolate `mapper` pipelines | [TurboTransformer & TurboOptions Guide](https://github.com/khirohis/flutter_turbo_fetch/blob/main/docs/turbo-transformer.md) |
| **Native Clients (Android / iOS & macOS / Windows / Linux)** | Android `OkHttp3` / opt-in `Cronet` engines, Darwin `URLSession` (`URLSessionConfiguration` & `URLAuthenticationChallenge`), Windows `WinHTTP` C API session/request configurators, and Linux `libcurl` C API per-request configurators for certificate pinning, mTLS, proxies, QUIC, or reusing app-shared clients *(replaces deprecated `allowBadCertificates`)* | [Native Client Customization Guide](https://github.com/khirohis/flutter_turbo_fetch/blob/main/docs/native-client-customization.md) |

---

## 📊 Performance & Benchmarks

Under the controlled split-pipeline Release protocol (`N=10` trials + 1:1 server audit), `flutter_turbo_fetch` delivers:

- **2.0x to 56.8x faster than pure Dart HTTP/2 (`dio_http2`)** in Scenarios B & C (5–10 workers, 10–200KiB; up to **56.8x** on Linux loopback), and faster than standard `IOHttpClientAdapter` (HTTP/1.1) by up to **3.8x** on Linux/Windows loopback, **1.8x** on Android Wi-Fi LAN, and **1.32x** on iPhone 6s Wi-Fi LAN.
- **Non-blocking background decoding**: Offloads JSON decoding and model mapping for payloads >= 24KiB to Worker Isolates to help keep the UI thread unblocked for silky-smooth 60/120 FPS responsiveness *(frame timing is recorded as `N/A` in headless Release benchmarks)*.
- **Stable peak memory footprints**: Absolute peak RSS tracks `IOHttpClientAdapter` closely across trials with clean GC reclamation (burst trials can show temporary per-trial RSS deltas from native single-trip buffering) while avoiding deep Dart heap copies via `O(1)` Isolate transfers.

To view full empirical metrics or run benchmarks locally:

- **Cross-Platform Summary**: See [Benchmark Results & Performance Analysis](https://github.com/khirohis/flutter_turbo_fetch/blob/main/docs/benchmark-results.md) for side-by-side results across [Android (`OkHttp3` & `Cronet`)](https://github.com/khirohis/flutter_turbo_fetch/blob/main/docs/benchmarks/android.md), [iOS](https://github.com/khirohis/flutter_turbo_fetch/blob/main/docs/benchmarks/ios.md), [Windows](https://github.com/khirohis/flutter_turbo_fetch/blob/main/docs/benchmarks/windows.md), and [Linux](https://github.com/khirohis/flutter_turbo_fetch/blob/main/docs/benchmarks/linux.md).
- **Microbenchmarks**: Run `flutter test test/turbo_benchmark_test.dart`
- **End-to-End Suite**: Uses a local Node.js HTTP/2 TLS mock server (`allowBadCertificates: true`, or Android Network Security Config for Cronet). See [`example/server/README.md`](https://github.com/khirohis/flutter_turbo_fetch/blob/main/example/server/README.md) for mock server setup and [`example/`](https://github.com/khirohis/flutter_turbo_fetch/tree/main/example) for sample app integration.

---

## 📚 Technical Documentation

For in-depth architecture and design rationale, see the [docs/](https://github.com/khirohis/flutter_turbo_fetch/tree/main/docs) directory in the GitHub repository:

- [Design Rationale & Bottleneck Analysis](https://github.com/khirohis/flutter_turbo_fetch/blob/main/docs/design-rationale.md): Technical justifications behind avoiding stream FFI, native JSON parsing, and persistent worker pools.
- [Benchmark Results & Performance Analysis](https://github.com/khirohis/flutter_turbo_fetch/blob/main/docs/benchmark-results.md): Cross-platform empirical measurements, split-pipeline analysis, and hardware evaluations on Android, iOS, Windows, and Linux.
- [Native Client Customization Guide](https://github.com/khirohis/flutter_turbo_fetch/blob/main/docs/native-client-customization.md): Platform-specific native client factory/configurator APIs, lifecycle contracts, and debug-only local TLS recipes.
- [TurboTransformer & TurboOptions Guide](https://github.com/khirohis/flutter_turbo_fetch/blob/main/docs/turbo-transformer.md): Architecture overview, configuration parameters, high-end device tuning tips, JSON usage examples, and conceptual sketches of zero-copy Isolate transformations.

For internal development specifications and agent directives (maintained in Japanese), refer to [specs/](https://github.com/khirohis/flutter_turbo_fetch/tree/main/specs).

---

## 📄 License

This project is licensed under the MIT License.
