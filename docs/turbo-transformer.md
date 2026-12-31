# TurboTransformer & TurboOptions: Architecture & Usage Guide (`turbo-transformer.md`)

This document provides architectural highlights, JSON usage examples, configuration and tuning parameters, and conceptual sketches for `TurboTransformer` and `TurboOptions`, as specified in [`specs/architectures/dart-layer.md`](../specs/architectures/dart-layer.md).

---

## 1. Architectural Highlights

### 1.1 Full Support for All 4 Dio ResponseTypes + Typed Model Mapping

- **`ResponseType.stream` (`ResponseBody`)**:
  `TurboHttpAdapter` receives and concatenates response bytes natively in the background, wrapping the result in a single-chunk `ResponseBody.fromBytes` (backed by `Stream.value(bytes)`). `TurboTransformer` returns this `ResponseBody` directly in $O(1)$ without falling back to a separate adapter or draining the stream (applying `mapper` synchronously on the Main Isolate if provided), preserving Dio type compatibility. *Because the full body is buffered before returning, use a separate `Dio` instance with standard `IOHttpClientAdapter` for SSE / infinite streams or very large downloads requiring incremental `onReceiveProgress`.*
- **`ResponseType.bytes` (`Uint8List`)**:
  Because the native layer yields a pre-assembled byte array in a single chunk, `TurboTransformer` extracts the buffer via `BytesBuilder(copy: false)` with zero re-allocation. If `TurboOptions(mapper: ...)` is provided (e.g., custom binary decoders/protobuf), mapping is automatically offloaded to a Worker Isolate for payloads meeting or exceeding the size threshold.
- **`ResponseType.plain` (`String`)**:
  While Dio's standard `BackgroundTransformer` synchronously executes `utf8.decode` on the Main Isolate even for large text responses, `TurboTransformer` offloads text decoding to a Worker Isolate whenever the payload meets or exceeds the threshold. Decoding uses `utf8.decode(..., allowMalformed: true)`, replacing malformed UTF-8 byte sequences with the Unicode replacement character (`U+FFFD`).
- **`ResponseType.json` (`dynamic`)**:
  Matches standard Dio's `Content-Type` behavior (`Transformer.isJsonMimeType`: `application/json`, `text/json`, and `*/*+json`). When the response has a JSON MIME type, `TurboTransformer` fuses UTF-8 decoding and JSON decoding (`utf8.decoder.fuse(json.decoder)`), converting raw bytes directly into the target object graph without intermediate multi-megabyte `String` allocations. When `Content-Type` is missing or non-JSON (e.g., an HTML 502 error page), it falls back to UTF-8 text decoding like `ResponseType.plain` (still offloaded to a Worker Isolate above the threshold) instead of throwing `FormatException`.
- **Post-Processing & Object Mapping via `TurboOptions(mapper: ...)`**:
  Applies an optional post-processing callback to the decoded result (such as domain model instantiation via `.fromJson`, binary deserialization like Protobuf/MessagePack, or background persistence). For payloads >= 24KiB in `bytes`, `plain`, and `json`, both primary decoding and `mapper` run inside the Worker Isolate and return the final object across the Isolate boundary in $O(1)$ without deep copies via `Isolate.exit`.

- **Custom `ResponseDecoder` Support (`options.responseDecoder`)**:
  Supports Dio's per-request or `BaseOptions` `responseDecoder` (`FutureOr<String?> Function(List<int>, RequestOptions, ResponseBody)`) for `ResponseType.plain` and `ResponseType.json` (not invoked for `ResponseType.bytes` or `ResponseType.stream`, matching standard Dio). Because `RequestOptions` and `ResponseBody` cannot be transferred across Isolates, `plain` / `json` requests with `responseDecoder != null` run entirely on the Main Isolate regardless of `isolateThresholdBytes` (matching Dio's `FusedTransformer`), invoking `responseDecoder` with `responseBody..stream = const Stream.empty()` even on 0-byte payloads. For `ResponseType.json` with a JSON MIME `Content-Type`, a `null` or empty (`''`) decoded string resolves to `null` (or `mapper(null)`) without calling `jsonDecode`; for `ResponseType.plain` or non-JSON `Content-Type`, the returned `String?` is passed through as-is (if your `responseDecoder` can return `null`, use `TurboOptions(responseType: ResponseType.plain, mapper: ...)` instead of `TurboOptions.plain`, whose `mapper` expects a non-null `String`). For large non-UTF-8 payloads that still need Worker Isolate offloading, prefer `TurboOptions.bytes(mapper: ...)` with an Isolate-sendable decoder.

> [!IMPORTANT]
> **Empty Response Body Contract**: When `responseDecoder` is `null` and the response body is empty (`0` bytes, e.g., HTTP `204 No Content`), `TurboTransformer` does not offload to a Worker Isolate and instead invokes `mapper` (if provided) synchronously on the Main Isolate with the empty value for the configured `ResponseType` (matching standard Dio): `null` for `ResponseType.json` with a JSON MIME `Content-Type`, `''` for `ResponseType.plain` or `ResponseType.json` with a missing/non-JSON `Content-Type`, and an empty `Uint8List(0)` for `ResponseType.bytes` (`ResponseType.stream` passes the `ResponseBody`). Without a `mapper`, those empty values are returned directly. When `responseDecoder != null` on `ResponseType.plain` or `ResponseType.json`, `responseDecoder` is still invoked for 0-byte bodies (matching standard Dio). On endpoints that may return an empty or non-JSON body, ensure your `mapper` safely handles `null` or `String` input rather than assuming a non-null `Map`.

#### Remaining Differences from Standard Dio

- **Charset handling (default)**: When `responseDecoder` is `null`, `plain` and `json` always decode as UTF-8 and ignore any `charset` parameter in `Content-Type`. Provide a custom `responseDecoder` (or `TurboOptions.bytes(mapper: ...)`) for non-UTF-8 encodings.
- **Empty string from custom `responseDecoder` on JSON**: When `ResponseType.json` has a JSON MIME `Content-Type` and a custom `responseDecoder` returns `''`, `TurboTransformer` normalizes the result to `null` (consistent with 0-byte JSON responses), whereas standard Dio returns `''`.
- **Redirects**: `TurboHttpAdapter` forwards `followRedirects` (`true`/`false`), while `maxRedirects` and cross-origin `Authorization` header forwarding remain governed by each platform's native HTTP client defaults. Note that Windows `WinHTTP` does not automatically strip `Authorization` headers across cross-origin redirects; disable `followRedirects` and handle redirects explicitly when sending credentials to endpoints that may redirect cross-origin.
- **`GET` / `HEAD` request bodies**: Empty bodies (`null` or 0 bytes) are allowed, while non-empty bodies (`>= 1` byte) on `GET` / `HEAD` are rejected pre-flight with `DioExceptionType.connectionError` (unlike `IOHttpClientAdapter`, native mobile clients cannot transmit `GET`/`HEAD` bodies and payloads are never silently dropped).
- **URL `userinfo` credentials**: Initial request URLs containing `userinfo` (`user:pass@host`) are rejected pre-flight with `DioExceptionType.connectionError`; send credentials via the `Authorization` header instead. `userinfo` in redirect `Location` targets is delegated to each platform's native client defaults (except Android `Cronet`, which rejects it with `DioExceptionType.connectionError`).
- **Request header validation**: Request header names must contain only RFC 9110 `tchar` characters, and header values must contain only printable ASCII (`0x20..0x7E`) and HTAB (`0x09`). Unlike RFC 9110 `obs-text` or lenient `IOHttpClientAdapter` handling, non-ASCII header values (`>= 0x80`) and control characters are rejected pre-flight across all platforms with `DioExceptionType.connectionError`.
- **Streaming**: `ResponseType.stream` buffers the full response natively before returning a single-chunk `ResponseBody`.

### 1.2 Threshold-Based Offloading (Default 24KiB)

Offloading via `Isolate.run` incurs fixed Isolate startup and dispatch overhead. For small payloads (< 24KiB), direct decoding on the Main Isolate is typically faster and avoids unnecessary thread context switches. Payloads >= 24KiB are offloaded to help keep the Main UI thread unblocked and responsive.

### 1.3 Single-Trip Native Handoff & Bidirectional $O(1)$ Isolate Transfer

After the native layer delivers assembled bytes to Dart in a **single IPC trip** per request, both directions of the Dart Main ⇄ Worker Isolate boundary avoid deep heap copies:

- **Inbound (Main -> Worker)**: Uses `TransferableTypedData.fromList([bytes])` to transfer byte ownership to the Worker Isolate in $O(1)$ without heap copies.
- **Outbound (Worker -> Main)**: `Isolate.run` internally invokes `Isolate.exit`, transferring ownership of the parsed Dart object tree back to the Main Isolate in $O(1)$ upon isolate termination. This avoids the transitive deep copies inherent to persistent worker pools using `SendPort.send`.

### 1.4 Semaphore-Governed Concurrency (CPU Core Awareness)

Spawning unconstrained Isolates during bursts of 10 to 20 concurrent network requests saturates OS threads and triggers CPU thrashing. `TurboTransformer` restricts concurrent Isolate execution using a lightweight async `_Semaphore`. The default limit is calculated via `dart:io` as `math.max(TurboTransformer.defaultMinConcurrentIsolates, Platform.numberOfProcessors - 2)` with a baseline of 2 (`defaultMinConcurrentIsolates = 2`), sustaining parser throughput on dual-core hardware (e.g., iPhone 6s) while strictly preserving 2 CPU cores for Flutter's UI and raster threads on devices with 4 or more cores.

---

## 2. Usage Examples (JSON)

`TurboOptions` inherits Dio's default `ResponseType.json`. Payloads >= 24KiB are automatically offloaded to a Worker Isolate with $O(1)$ zero-copy Isolate transfer.

### 2.1 Without a Mapper (Raw Decoded JSON)

Use standard Dio requests (or `TurboOptions` without `mapper`) when you only need decoded JSON (`Map<String, dynamic>` / `List<dynamic>`). Fused UTF-8 and JSON decoding still executes inside a Worker Isolate above the threshold:

```dart
final dio = Dio()
  ..httpClientAdapter = TurboHttpAdapter()
  ..transformer = TurboTransformer();

// ResponseType.json is the default; payloads >= 24KiB decode in a Worker Isolate.
final response = await dio.get<Map<String, dynamic>>(
  'https://api.example.com/users/1',
  options: TurboOptions(maxResponseBytes: 10 * 1024 * 1024),
);

final Map<String, dynamic> rawJson = response.data!;
```

### 2.2 With a Mapper (In-Isolate Model Instantiation)

Pass a `mapper` via `TurboOptions.json<T>` to run JSON decoding **and** domain model instantiation inside the same Worker Isolate, returning only the final typed object across the Isolate boundary in $O(1)$ without deep copies:

```dart
final response = await dio.get<UserModel>(
  'https://api.example.com/users/1',
  options: TurboOptions.json<UserModel>(
    mapper: (json) => UserModel.fromJson(json as Map<String, dynamic>),
    maxResponseBytes: 10 * 1024 * 1024,
  ),
);

final UserModel user = response.data!;
```

> [!TIP]
>
> - Because `mapper` executes inside `Isolate.run` for payloads >= 24KiB, it must be a top-level function, `static` method, or pure closure that does not capture mutable external state.
> - On endpoints that may return an empty or non-JSON body (e.g., HTTP `204 No Content` or HTML error pages), guard against `null` / `String` input in your JSON `mapper` (e.g., `TurboOptions.json<UserModel?>`), as `TurboTransformer` passes `null` for 0-byte JSON responses and decoded `String` (or `''` for 0-byte) when `Content-Type` is missing or non-JSON.

---

## 3. Configuration Parameters & Performance Tuning

### 3.1 `TurboTransformer` Parameters

| Parameter | Type | Default | Description |
| :--- | :--- | :--- | :--- |
| `isolateThresholdBytes` | `int` | `24 * 1024` (24KiB) | Byte threshold at or above which eligible payloads offload to a Worker Isolate via `TransferableTypedData`. Must be `>= 0` (throws `RangeError` if `< 0`; `0` offloads all non-empty eligible payloads). |
| `maxConcurrentIsolates` | `int?` | `max(2, cores - 2)` | Maximum concurrent Worker Isolates permitted by the internal semaphore. Must be `>= 1` (throws `RangeError` if `< 1`). |

### 3.2 `TurboOptions` Parameters

`TurboOptions<T>` extends Dio's `Options` (defaulting `responseType` to `ResponseType.json`) and adds the following per-request options:

| Parameter | Type | Default | Description |
| :--- | :--- | :--- | :--- |
| `mapper` | `T Function(dynamic)?` | `null` | Optional post-processing callback applied after primary decoding (runs inside the Worker Isolate when offloaded, or synchronously on the Main Isolate for smaller/empty bodies). Use typed factories `TurboOptions.json`, `TurboOptions.bytes`, or `TurboOptions.plain` to bind `responseType` and statically type the callback input (`dynamic`, `Uint8List`, `String`). |
| `maxResponseBytes` | `int?` | `null` (unlimited) | Defensive upper bound on buffered response bytes enforced in two stages in the native layer (aborting mid-stream on Android, Windows, and Linux; validating post-completion on iOS/macOS; negative values clamp to `0`). Exceeding this limit throws `DioException` with `DioExceptionType.unknown`. |

### 3.3 Tuning for High-End Devices (Apple Silicon / Flagship Android)

> [!TIP]
> The default `24KiB` threshold and semaphore limit prioritize 60/120 FPS safety on entry-to-mid-range hardware. On modern flagship CPUs, raising `isolateThresholdBytes` to **`128KiB–256KiB`** (and `maxConcurrentIsolates` to **`4–6`** for 10+ concurrent bursts) avoids Worker Isolate dispatch overhead on mid-sized payloads while helping preserve UI responsiveness. See [Benchmark Results & Tuning Analysis](benchmark-results.md#33-hardware-characteristics--tuning-on-high-performance-mobile-chips) for empirical break-even data.

```dart
dio.transformer = TurboTransformer(
  isolateThresholdBytes: 128 * 1024, // 128KiB–256KiB sweet spot on flagship devices
  maxConcurrentIsolates: 4,          // 4–6 for 10+ concurrent bursts on multi-core CPUs
);
```

---

## 4. Core Mechanics (Conceptual Sketches)

> [!NOTE]
> The code snippets below are simplified conceptual sketches intended to illustrate the core pipeline mechanics—they are **not** runnable or verbatim copies of the production code, and do not need to track minor implementation edits. For the authoritative implementation, refer directly to [`lib/src/turbo_options.dart`](../lib/src/turbo_options.dart) and [`lib/src/turbo_transformer.dart`](../lib/src/turbo_transformer.dart).

### 4.1 Options Propagation (`TurboOptions` -> `RequestOptions.extra`)

`TurboOptions` stores `mapper` and `maxResponseBytes` in `Options.extra`, with typed factories (`.json`, `.bytes`, `.plain`) narrowing the callback type at compile time:

```dart
class TurboOptions<T> extends Options {
  TurboOptions({
    T Function(dynamic data)? mapper,
    int? maxResponseBytes,
    super.responseType = ResponseType.json,
    // ... standard Dio Options parameters forwarded via super
  }) {
    extra = {
      ...?extra,
      if (mapper != null) turboMapperExtraKey: mapper,
      if (maxResponseBytes != null) turboMaxResponseBytesExtraKey: maxResponseBytes,
    };
  }

  TurboOptions.json({required T Function(dynamic json) mapper, /* ... */})
      : super(responseType: ResponseType.json) {
    /* attaches mapper & maxResponseBytes to extra */
  }

  // Similarly: TurboOptions.bytes (Uint8List -> T) and TurboOptions.plain (String -> T)
}
```

### 4.2 `ResponseType` Dispatch & 24KiB Hybrid Offloading

Single-chunk extraction via `BytesBuilder(copy: false)` and threshold-based dispatch by `ResponseType`:

```dart
final _jsonUtf8Decoder = utf8.decoder.fuse(json.decoder); // No intermediate String

class TurboTransformer extends BackgroundTransformer {
  Future<dynamic> transformResponse(RequestOptions options, ResponseBody body) {
    return switch (options.responseType) {
      ResponseType.stream => _returnStreamInO1(options, body),
      ResponseType.bytes  => _transformBytes(options, body), // Offload only if mapper != null && >= threshold
      ResponseType.plain  => _transformPayload(options, body, empty: '', decode: (b) => utf8.decode(b, allowMalformed: true)),
      ResponseType.json   => _transformPayload(options, body, empty: null, decode: _jsonUtf8Decoder.convert),
    };
  }

  Future<dynamic> _transformPayload(/* ... */) async {
    final bytes = await _readZeroCopy(body.stream); // BytesBuilder(copy: false)
    if (bytes.isEmpty) return mapper != null ? mapper(empty) : empty;

    dynamic process(Uint8List raw) {
      final decoded = decode(raw);
      return mapper != null ? mapper(decoded) : decoded;
    }

    return bytes.lengthInBytes < isolateThresholdBytes
        ? process(bytes)            // Fast synchronous path on Main Isolate
        : _offload(bytes, process); // Worker Isolate offload
  }
}
```

### 4.3 Bidirectional $O(1)$ Isolate Transfer

Conceptual sketch of the bidirectional Isolate transfer described in §1.3:

```dart
Future<R> _offload<R>(Uint8List bytes, R Function(Uint8List) action) {
  return _semaphore.withResource(() async {
    final transferable = TransferableTypedData.fromList([bytes]); // Inbound O(1)
    return Isolate.run(() {                                       // Outbound O(1) via Isolate.exit
      final rawBytes = transferable.materialize().asUint8List();
      return action(rawBytes);
    });
  });
}
```

### 4.4 Semaphore Concurrency Governance

Async semaphore bounding concurrent `Isolate.run` calls (defaulting to `max(2, Platform.numberOfProcessors - 2)`):

```dart
class _Semaphore {
  int _permits;
  final _queue = <Completer<void>>[];

  Future<T> withResource<T>(Future<T> Function() action) async {
    if (_permits > 0) {
      _permits--;
    } else {
      final gate = Completer<void>();
      _queue.add(gate);
      await gate.future;
    }
    try {
      return await action();
    } finally {
      _queue.isNotEmpty ? _queue.removeAt(0).complete() : _permits++;
    }
  }
}
```
