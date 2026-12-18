import 'dart:async';
import 'dart:collection' show Queue;
import 'dart:convert';
import 'dart:io' show Platform;
import 'dart:isolate';
import 'dart:math' as math;
import 'dart:typed_data';
import 'package:dio/dio.dart';
import 'turbo_options.dart';
import 'turbo_timeline.dart';

/// Fused UTF-8 and JSON decoder that bypasses intermediate String allocations.
final _jsonUtf8Decoder = utf8.decoder.fuse(json.decoder);

typedef _ByteDecoder = dynamic Function(Uint8List bytes);

String _decodePlain(Uint8List bytes) =>
    utf8.decode(bytes, allowMalformed: true);

dynamic _decodeJson(Uint8List bytes) => _jsonUtf8Decoder.convert(bytes);

class TurboTransformer extends BackgroundTransformer {
  /// Default byte threshold (24KiB) at or above which parsing is offloaded to a worker Isolate.
  static const int defaultIsolateThresholdBytes = 24 * 1024;

  /// Default minimum number of concurrent worker Isolates.
  static const int defaultMinConcurrentIsolates = 2;

  /// Semaphore to constrain concurrent Isolates and prevent OS thread saturation.
  final _Semaphore _semaphore;

  /// Byte threshold at or above which parsing is offloaded to a worker Isolate (default: [defaultIsolateThresholdBytes]; must be non-negative, throws [RangeError] if `< 0`).
  final int isolateThresholdBytes;

  /// Maximum number of concurrently running worker Isolates.
  final int maxConcurrentIsolates;

  TurboTransformer({
    int isolateThresholdBytes = defaultIsolateThresholdBytes,
    int? maxConcurrentIsolates,
  }) : this._(
         isolateThresholdBytes: isolateThresholdBytes,
         maxConcurrentIsolates:
             maxConcurrentIsolates ??
             math.max(
               defaultMinConcurrentIsolates,
               Platform.numberOfProcessors - 2,
             ),
       );

  TurboTransformer._({
    required this.isolateThresholdBytes,
    required this.maxConcurrentIsolates,
  }) : _semaphore = _Semaphore(maxConcurrentIsolates) {
    if (isolateThresholdBytes < 0) {
      throw RangeError.value(
        isolateThresholdBytes,
        'isolateThresholdBytes',
        'Must be non-negative',
      );
    }
    if (maxConcurrentIsolates < 1) {
      throw RangeError.value(
        maxConcurrentIsolates,
        'maxConcurrentIsolates',
        'Must be at least 1',
      );
    }
  }

  @override
  Future<dynamic> transformResponse(
    RequestOptions options,
    ResponseBody responseBody,
  ) async {
    final responseType = options.responseType;
    final mapper =
        options.extra[turboMapperExtraKey] as TurboResponseMapper<dynamic>?;
    final transformSpan = turboTimelineEnabled
        ? startTurboTimeline(
            'TurboFetch.transform',
            arguments: <String, Object?>{'responseType': responseType.name},
          )
        : null;
    int? responseBytesLength;
    var offloaded = false;

    try {
      if (responseType == ResponseType.stream) {
        return mapper != null ? mapper(responseBody) : responseBody;
      }

      final bytes = await _readBytes(responseBody.stream);
      responseBytesLength = bytes.lengthInBytes;

      if (responseType == ResponseType.bytes && mapper == null) {
        return bytes;
      }

      final isJsonContent =
          responseType == ResponseType.json && _hasJsonContentType(responseBody);

      final responseDecoder = options.responseDecoder;
      if (responseDecoder != null &&
          (responseType == ResponseType.plain ||
              responseType == ResponseType.json)) {
        return await _transformWithCustomDecoder(
          bytes: bytes,
          options: options,
          responseBody: responseBody,
          responseDecoder: responseDecoder,
          isJsonContent: isJsonContent,
          mapper: mapper,
        );
      }

      final (_ByteDecoder? decode, Object? emptyValue) = switch (responseType) {
        ResponseType.bytes => (null, bytes),
        ResponseType.plain => (_decodePlain, ''),
        ResponseType.json =>
          isJsonContent ? (_decodeJson, null) : (_decodePlain, ''),
        ResponseType.stream => throw StateError('Unreachable'),
      };

      if (bytes.isEmpty) {
        return mapper != null ? mapper(emptyValue) : emptyValue;
      }

      if (bytes.lengthInBytes < isolateThresholdBytes) {
        return _applyPipeline(bytes, decode, mapper);
      }

      offloaded = true;
      return await _semaphore.withResource(
        () async {
          final offloadSpan = turboTimelineEnabled
              ? startTurboTimeline(
                  'TurboFetch.offload',
                  parent: transformSpan,
                  arguments: <String, Object?>{
                    'bytes': bytes.lengthInBytes,
                    'responseType': responseType.name,
                  },
                )
              : null;
          try {
            // TransferableTypedData avoids heap deep copies on worker materialize().
            final transferable = TransferableTypedData.fromList([bytes]);
            return await _runInIsolate(transferable, decode, mapper);
          } finally {
            offloadSpan?.finish();
          }
        },
        parentSpan: transformSpan,
      );
    } finally {
      if (transformSpan != null) {
        transformSpan.finish(
          arguments: <String, Object?>{
            if (responseBytesLength != null) 'bytes': responseBytesLength,
            'offloaded': offloaded,
          },
        );
      }
    }
  }

  Future<Uint8List> _readBytes(Stream<Uint8List> stream) async {
    final bytesBuilder = BytesBuilder(copy: false);
    await for (final chunk in stream) {
      bytesBuilder.add(chunk);
    }
    return bytesBuilder.takeBytes();
  }

  static bool _hasJsonContentType(ResponseBody responseBody) {
    final values = responseBody.headers[Headers.contentTypeHeader];
    if (values == null || values.isEmpty) {
      return false;
    }
    return Transformer.isJsonMimeType(values.first);
  }

  /// Runs a custom [ResponseDecoder] (and optional JSON decode / [mapper]) on
  /// the Main Isolate because [RequestOptions] and [ResponseBody] cannot cross
  /// Isolate boundaries.
  Future<dynamic> _transformWithCustomDecoder({
    required Uint8List bytes,
    required RequestOptions options,
    required ResponseBody responseBody,
    required ResponseDecoder responseDecoder,
    required bool isJsonContent,
    required TurboResponseMapper<dynamic>? mapper,
  }) async {
    final decodedText = await responseDecoder(
      bytes,
      options,
      responseBody..stream = const Stream.empty(),
    );

    final dynamic decoded;
    if (isJsonContent) {
      decoded = (decodedText != null && decodedText.isNotEmpty)
          ? jsonDecode(decodedText)
          : null;
    } else {
      decoded = decodedText;
    }
    return mapper != null ? mapper(decoded) : decoded;
  }

  static dynamic _applyPipeline(
    Uint8List rawBytes,
    _ByteDecoder? decode,
    TurboResponseMapper<dynamic>? mapper,
  ) {
    final decoded = decode != null ? decode(rawBytes) : rawBytes;
    return mapper != null ? mapper(decoded) : decoded;
  }

  /// Runs primary decoding and optional mapping inside a worker Isolate.
  ///
  /// Kept `static` so the closure passed to [Isolate.run] captures only
  /// [transferable], [decode], and [mapper]—never `this` or surrounding locals.
  static Future<dynamic> _runInIsolate(
    TransferableTypedData transferable,
    _ByteDecoder? decode,
    TurboResponseMapper<dynamic>? mapper,
  ) {
    // Isolate.run uses Isolate.exit to return the parsed object graph in O(1).
    return Isolate.run(() {
      final rawBytes = transferable.materialize().asUint8List();
      return timeTurboTimelineSync(
        'TurboFetch.isolateDecode',
        () => _applyPipeline(rawBytes, decode, mapper),
      );
    });
  }
}

class _Semaphore {
  int _permits;
  final _queue = Queue<Completer<void>>();

  _Semaphore(this._permits);

  Future<T> withResource<T>(
    Future<T> Function() action, {
    TurboTimelineSpan? parentSpan,
  }) async {
    final waitSpan = turboTimelineEnabled
        ? startTurboTimeline(
            'TurboFetch.semaphoreWait',
            parent: parentSpan,
          )
        : null;
    var queued = false;
    try {
      if (_permits > 0) {
        _permits--;
      } else {
        queued = true;
        final completer = Completer<void>();
        _queue.addLast(completer);
        await completer.future;
      }
    } finally {
      if (waitSpan != null) {
        waitSpan.finish(arguments: <String, Object?>{'queued': queued});
      }
    }

    try {
      return await action();
    } finally {
      if (_queue.isNotEmpty) {
        _queue.removeFirst().complete();
      } else {
        _permits++;
      }
    }
  }
}
