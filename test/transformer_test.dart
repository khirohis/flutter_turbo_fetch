import 'dart:convert';
import 'dart:io' show Platform;
import 'dart:isolate';
import 'dart:typed_data';

import 'package:dio/dio.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:flutter_turbo_fetch/flutter_turbo_fetch.dart';
import 'package:flutter_turbo_fetch/src/messages.g.dart';
import 'package:flutter_turbo_fetch/src/turbo_timeline.dart';

import 'test_helpers.dart';

Map<String, List<String>> _jsonHeaders([
  String contentType = Headers.jsonContentType,
]) => <String, List<String>>{
  Headers.contentTypeHeader: <String>[contentType],
};

void main() {
  group('TurboTransformer', () {
    group('Default configurations', () {
      test('defines expected default constants and respects them when omitted', () {
        expect(TurboTransformer.defaultIsolateThresholdBytes, 24 * 1024);
        expect(TurboTransformer.defaultMinConcurrentIsolates, 2);

        final defaultTransformer = TurboTransformer();
        expect(
          defaultTransformer.isolateThresholdBytes,
          TurboTransformer.defaultIsolateThresholdBytes,
        );
        final expectedConcurrent = Platform.numberOfProcessors - 2 > TurboTransformer.defaultMinConcurrentIsolates
            ? Platform.numberOfProcessors - 2
            : TurboTransformer.defaultMinConcurrentIsolates;
        expect(defaultTransformer.maxConcurrentIsolates, expectedConcurrent);
      });

      test('rejects maxConcurrentIsolates < 1 with RangeError and accepts 1', () {
        expect(
          () => TurboTransformer(maxConcurrentIsolates: 0),
          throwsRangeError,
        );
        expect(
          () => TurboTransformer(maxConcurrentIsolates: -1),
          throwsRangeError,
        );
        expect(
          TurboTransformer(maxConcurrentIsolates: 1).maxConcurrentIsolates,
          1,
        );
      });

      test('rejects isolateThresholdBytes < 0 with RangeError and accepts 0', () {
        expect(
          () => TurboTransformer(isolateThresholdBytes: -1),
          throwsRangeError,
        );
        expect(
          () => TurboTransformer(isolateThresholdBytes: -1024),
          throwsRangeError,
        );
        expect(
          TurboTransformer(isolateThresholdBytes: 0).isolateThresholdBytes,
          0,
        );
      });
    });

    group('ResponseType decoding (below threshold & streaming)', () {
      test('decodes ResponseType.stream with and without mapper on Main Isolate', () async {
        final transformer = TurboTransformer(isolateThresholdBytes: 24 * 1024);
        final streamBytes = Uint8List.fromList(<int>[1, 2, 3]);
        final streamBody = ResponseBody.fromBytes(streamBytes, 200);

        final streamResult = await transformer.transformResponse(
          RequestOptions(path: '/s', responseType: ResponseType.stream),
          streamBody,
        );
        expect(identical(streamResult, streamBody), isTrue);

        final mappedStreamResult = await transformer.transformResponse(
          TurboOptions<int>(
            responseType: ResponseType.stream,
            mapper: (body) => (body as ResponseBody).statusCode,
          ).compose(BaseOptions(), '/s'),
          ResponseBody.fromBytes(streamBytes, 206),
        );
        expect(mappedStreamResult, 206);
      });

      test('decodes ResponseType.bytes with and without mapper on Main Isolate', () async {
        final transformer = TurboTransformer(isolateThresholdBytes: 24 * 1024);
        final rawBytes = Uint8List.fromList(<int>[7, 8, 9]);

        final bytesResult = await transformer.transformResponse(
          RequestOptions(path: '/b', responseType: ResponseType.bytes),
          ResponseBody.fromBytes(rawBytes, 200),
        );
        expect(bytesResult, rawBytes);

        final mappedBytesResult = await transformer.transformResponse(
          TurboOptions<int>(
            responseType: ResponseType.bytes,
            mapper: bytesLengthAndFirstByteMapper,
          ).compose(BaseOptions(), '/b'),
          ResponseBody.fromBytes(rawBytes, 200),
        );
        expect(mappedBytesResult, 3 + 7);
      });

      test('decodes ResponseType.plain with and without mapper on Main Isolate', () async {
        final transformer = TurboTransformer(isolateThresholdBytes: 24 * 1024);
        final plainBytes = Uint8List.fromList(utf8.encode('hello turbo'));

        final plainResult = await transformer.transformResponse(
          RequestOptions(path: '/p', responseType: ResponseType.plain),
          ResponseBody.fromBytes(plainBytes, 200),
        );
        expect(plainResult, 'hello turbo');

        final mappedPlainResult = await transformer.transformResponse(
          TurboOptions<String>(
            responseType: ResponseType.plain,
            mapper: (text) => (text as String).toUpperCase(),
          ).compose(BaseOptions(), '/p'),
          ResponseBody.fromBytes(plainBytes, 200),
        );
        expect(mappedPlainResult, 'HELLO TURBO');
      });

      test('replaces malformed UTF-8 sequences with U+FFFD for ResponseType.plain', () async {
        final transformer = TurboTransformer(isolateThresholdBytes: 16);
        final smallMalformed = Uint8List.fromList(<int>[0x41, 0xFF, 0xFE, 0x42]);
        final smallResult = await transformer.transformResponse(
          RequestOptions(path: '/malformed-small', responseType: ResponseType.plain),
          ResponseBody.fromBytes(smallMalformed, 200),
        );
        expect(smallResult, 'A\uFFFD\uFFFDB');

        final largeMalformed = Uint8List.fromList(<int>[
          ...List<int>.filled(16, 0x41),
          0xFF,
          0x42,
        ]);
        final largeResult = await transformer.transformResponse(
          RequestOptions(path: '/malformed-large', responseType: ResponseType.plain),
          ResponseBody.fromBytes(largeMalformed, 200),
        );
        expect(largeResult, '${'A' * 16}\uFFFDB');
      });

      test('decodes ResponseType.json with and without mapper on Main Isolate', () async {
        final transformer = TurboTransformer(isolateThresholdBytes: 24 * 1024);
        final jsonBytes = Uint8List.fromList(utf8.encode('{"status":"ok"}'));

        final jsonResult = await transformer.transformResponse(
          RequestOptions(path: '/j', responseType: ResponseType.json),
          ResponseBody.fromBytes(jsonBytes, 200, headers: _jsonHeaders()),
        );
        expect(jsonResult, <String, dynamic>{'status': 'ok'});

        final mappedJsonResult = await transformer.transformResponse(
          TurboOptions<String>(
            responseType: ResponseType.json,
            mapper: (data) => (data as Map<String, dynamic>)['status'] as String,
          ).compose(BaseOptions(), '/j'),
          ResponseBody.fromBytes(jsonBytes, 200, headers: _jsonHeaders()),
        );
        expect(mappedJsonResult, 'ok');
      });

      test('handles empty payloads (0 bytes) for all 4 ResponseTypes', () async {
        final transformer = TurboTransformer();
        final emptyBytes = Uint8List(0);

        // 1. stream empty payload
        final streamEmpty = ResponseBody.fromBytes(emptyBytes, 200);
        final streamResult = await transformer.transformResponse(
          RequestOptions(path: '/s', responseType: ResponseType.stream),
          streamEmpty,
        );
        expect(identical(streamResult, streamEmpty), isTrue);

        // 2. bytes empty payload
        final bytesEmpty = await transformer.transformResponse(
          RequestOptions(path: '/b', responseType: ResponseType.bytes),
          ResponseBody.fromBytes(emptyBytes, 200),
        );
        expect(bytesEmpty, isA<Uint8List>());
        expect((bytesEmpty as Uint8List).lengthInBytes, 0);

        // 3. plain empty payload
        final plainEmpty = await transformer.transformResponse(
          RequestOptions(path: '/p', responseType: ResponseType.plain),
          ResponseBody.fromBytes(emptyBytes, 200),
        );
        expect(plainEmpty, '');

        final plainEmptyMapped = await transformer.transformResponse(
          TurboOptions<String>(
            responseType: ResponseType.plain,
            mapper: (data) => 'empty:${(data as String).isEmpty}',
          ).compose(BaseOptions(), '/p'),
          ResponseBody.fromBytes(emptyBytes, 200),
        );
        expect(plainEmptyMapped, 'empty:true');

        // 4. json empty payload (with JSON MIME Content-Type)
        final jsonEmpty = await transformer.transformResponse(
          RequestOptions(path: '/j', responseType: ResponseType.json),
          ResponseBody.fromBytes(emptyBytes, 204, headers: _jsonHeaders()),
        );
        expect(jsonEmpty, isNull);

        final jsonEmptyMapped = await transformer.transformResponse(
          TurboOptions<String>(
            responseType: ResponseType.json,
            mapper: (data) => data == null ? 'null_payload' : 'non_null',
          ).compose(BaseOptions(), '/j'),
          ResponseBody.fromBytes(emptyBytes, 204, headers: _jsonHeaders()),
        );
        expect(jsonEmptyMapped, 'null_payload');
      });

      test('resolves empty payloads (0 bytes) on Main Isolate even when isolateThresholdBytes is 0', () async {
        final mainIsolateName = Isolate.current.debugName;
        final transformer = TurboTransformer(isolateThresholdBytes: 0);
        final emptyBytes = Uint8List(0);

        for (final responseType in <ResponseType>[
          ResponseType.bytes,
          ResponseType.plain,
          ResponseType.json,
        ]) {
          final isolateName = await transformer.transformResponse(
            TurboOptions<String?>(
              responseType: responseType,
              mapper: isolateNameMapper,
            ).compose(BaseOptions(), '/empty-${responseType.name}'),
            ResponseBody.fromBytes(
              emptyBytes,
              200,
              headers: responseType == ResponseType.json ? _jsonHeaders() : null,
            ),
          );
          expect(
            isolateName,
            equals(mainIsolateName),
            reason: 'Empty payload for $responseType must not offload to a Worker Isolate',
          );
        }
      });

      test('consolidates multi-chunk streams for bytes, plain, and json', () async {
        final transformer = TurboTransformer();

        // 1. Multi-chunk bytes
        final chunk1 = Uint8List.fromList(<int>[1, 2]);
        final chunk2 = Uint8List.fromList(<int>[3, 4]);
        final multiChunkBytes = ResponseBody(
          Stream.fromIterable([chunk1, chunk2]),
          200,
        );
        final bytesResult = await transformer.transformResponse(
          RequestOptions(path: '/b', responseType: ResponseType.bytes),
          multiChunkBytes,
        );
        expect(bytesResult, Uint8List.fromList(<int>[1, 2, 3, 4]));

        // 2. Multi-chunk plain
        final chunkText1 = Uint8List.fromList(utf8.encode('hello '));
        final chunkText2 = Uint8List.fromList(utf8.encode('world'));
        final multiChunkPlain = ResponseBody(
          Stream.fromIterable([chunkText1, chunkText2]),
          200,
        );
        final plainResult = await transformer.transformResponse(
          RequestOptions(path: '/p', responseType: ResponseType.plain),
          multiChunkPlain,
        );
        expect(plainResult, 'hello world');

        // 3. Multi-chunk json
        final chunkJson1 = Uint8List.fromList(utf8.encode('{"part":'));
        final chunkJson2 = Uint8List.fromList(utf8.encode('123}'));
        final multiChunkJson = ResponseBody(
          Stream.fromIterable([chunkJson1, chunkJson2]),
          200,
          headers: _jsonHeaders(),
        );
        final jsonResult = await transformer.transformResponse(
          RequestOptions(path: '/j', responseType: ResponseType.json),
          multiChunkJson,
        );
        expect(jsonResult, <String, dynamic>{'part': 123});
      });
    });

    group('Worker Isolate offloading & zero-copy', () {
      test('offloads bytes (with mapper), plain, and json >= isolateThresholdBytes to Worker Isolate', () async {
        final mainIsolateName = Isolate.current.debugName ?? 'main';
        // Set threshold to 1KB so a 4KB payload triggers Worker Isolate execution
        final transformer = TurboTransformer(isolateThresholdBytes: 1024);

        // 1. Large bytes with mapper in Worker Isolate
        final largeBytes = Uint8List(4096)..[0] = 42;
        final bytesMapped = await transformer.transformResponse(
          TurboOptions<int>(
            responseType: ResponseType.bytes,
            mapper: bytesLengthAndFirstByteMapper,
          ).compose(BaseOptions(), '/large-bytes'),
          ResponseBody.fromBytes(largeBytes, 200),
        );
        expect(bytesMapped, 4096 + 42);

        // 2. Large plain text in Worker Isolate
        final largeTextBytes = Uint8List.fromList(utf8.encode('A' * 2048));
        final plainMapped = await transformer.transformResponse(
          TurboOptions<String>(
            responseType: ResponseType.plain,
            mapper: plainSummaryMapper,
          ).compose(BaseOptions(), '/large-plain'),
          ResponseBody.fromBytes(largeTextBytes, 200),
        ) as String;
        expect(plainMapped, startsWith('len=2048;isolate='));
        expect(plainMapped, isNot('len=2048;isolate=$mainIsolateName'));

        // 3. Large JSON in Worker Isolate
        final items = List<Map<String, Object>>.generate(
          60,
          (i) => <String, Object>{'id': i, 'text': 'x' * 32},
        );
        final largeJsonBytes = Uint8List.fromList(
          utf8.encode(jsonEncode(<String, Object>{'items': items})),
        );
        expect(largeJsonBytes.lengthInBytes, greaterThan(1024));

        final jsonMapped = await transformer.transformResponse(
          TurboOptions<Map<String, Object?>>(
            responseType: ResponseType.json,
            mapper: jsonIsolateInspectorMapper,
          ).compose(BaseOptions(), '/large-json'),
          ResponseBody.fromBytes(largeJsonBytes, 200, headers: _jsonHeaders()),
        ) as Map<String, Object?>;

        expect(jsonMapped['count'], 60);
        expect(jsonMapped['isolateDebugName'], isNot(equals(mainIsolateName)));
      });

      test('keeps ResponseType.stream on Main Isolate even when payload >= isolateThresholdBytes', () async {
        final transformer = TurboTransformer(isolateThresholdBytes: 1024);
        final largeStreamBytes = Uint8List(4096);
        final streamBody = ResponseBody.fromBytes(largeStreamBytes, 200);

        final result = await transformer.transformResponse(
          RequestOptions(path: '/large-stream', responseType: ResponseType.stream),
          streamBody,
        );

        // Stream must never be offloaded to Worker Isolate and returned as-is
        expect(identical(result, streamBody), isTrue);
      });

      test('returns bytes directly on Main Isolate when bytes >= isolateThresholdBytes but mapper is null', () async {
        final transformer = TurboTransformer(isolateThresholdBytes: 1024);
        final largeBytes = Uint8List(4096)..[0] = 99;

        final result = await transformer.transformResponse(
          RequestOptions(path: '/large-raw-bytes', responseType: ResponseType.bytes),
          ResponseBody.fromBytes(largeBytes, 200),
        );

        expect(result, isA<Uint8List>());
        expect((result as Uint8List).lengthInBytes, 4096);
        expect(result[0], 99);
      });

      test('offloads TurboOptions.bytes and TurboOptions.plain to Worker Isolate without capturing TurboOptions instance', () async {
        final mainIsolateName = Isolate.current.debugName ?? 'main';
        final transformer = TurboTransformer(isolateThresholdBytes: 1024);
        final nonSendablePort = ReceivePort();

        try {
          // 1. TurboOptions.bytes with non-sendable validateStatus closure
          final largeBytes = Uint8List(2048)..[0] = 77;
          final bytesResult = await transformer.transformResponse(
            TurboOptions<String>.bytes(
              mapper: typedBytesIsolateMapper,
              validateStatus: (status) =>
                  status == 200 && nonSendablePort.isBroadcast == false,
            ).compose(BaseOptions(), '/typed-bytes'),
            ResponseBody.fromBytes(largeBytes, 200),
          ) as String;
          expect(bytesResult, startsWith('len=2048;first=77;isolate='));
          expect(bytesResult, isNot('len=2048;first=77;isolate=$mainIsolateName'));

          // 2. TurboOptions.plain with non-sendable validateStatus closure
          final largeTextBytes = Uint8List.fromList(utf8.encode('B' * 2048));
          final plainResult = await transformer.transformResponse(
            TurboOptions<String>.plain(
              mapper: typedPlainIsolateMapper,
              validateStatus: (status) =>
                  status == 200 && nonSendablePort.isBroadcast == false,
            ).compose(BaseOptions(), '/typed-plain'),
            ResponseBody.fromBytes(largeTextBytes, 200),
          ) as String;
          expect(plainResult, startsWith('len=2048;isolate='));
          expect(plainResult, isNot('len=2048;isolate=$mainIsolateName'));
        } finally {
          nonSendablePort.close();
        }
      });

      test('enforces exact < / >= isolateThresholdBytes boundaries and offloads 1-byte payload when threshold is 0', () async {
        final mainIsolateName = Isolate.current.debugName;

        // 1. Exact threshold boundary: N - 1 stays on Main, N offloads to Worker
        const threshold = 64;
        final boundaryTransformer = TurboTransformer(
          isolateThresholdBytes: threshold,
        );

        final belowThresholdIsolate = await boundaryTransformer.transformResponse(
          TurboOptions<String?>(
            responseType: ResponseType.plain,
            mapper: isolateNameMapper,
          ).compose(BaseOptions(), '/below-threshold'),
          ResponseBody.fromBytes(Uint8List.fromList(List<int>.filled(threshold - 1, 0x61)), 200),
        );
        expect(belowThresholdIsolate, equals(mainIsolateName));

        final atThresholdIsolate = await boundaryTransformer.transformResponse(
          TurboOptions<String?>(
            responseType: ResponseType.plain,
            mapper: isolateNameMapper,
          ).compose(BaseOptions(), '/at-threshold'),
          ResponseBody.fromBytes(Uint8List.fromList(List<int>.filled(threshold, 0x61)), 200),
        );
        expect(atThresholdIsolate, isNot(equals(mainIsolateName)));

        // 2. Threshold 0 offloads 1-byte non-empty payloads for bytes (with mapper), plain, and json
        final zeroThresholdTransformer = TurboTransformer(
          isolateThresholdBytes: 0,
        );
        final oneByteJson = Uint8List.fromList(utf8.encode('1'));

        for (final responseType in <ResponseType>[
          ResponseType.bytes,
          ResponseType.plain,
          ResponseType.json,
        ]) {
          final isolateName = await zeroThresholdTransformer.transformResponse(
            TurboOptions<String?>(
              responseType: responseType,
              mapper: isolateNameMapper,
            ).compose(BaseOptions(), '/zero-threshold-${responseType.name}'),
            ResponseBody.fromBytes(
              oneByteJson,
              200,
              headers: responseType == ResponseType.json ? _jsonHeaders() : null,
            ),
          );
          expect(
            isolateName,
            isNot(equals(mainIsolateName)),
            reason: '1-byte $responseType payload must offload when isolateThresholdBytes == 0',
          );
        }
      });
    });

    group('Concurrency & resource protection', () {
      test('semaphore limits concurrent Worker Isolates to maxConcurrentIsolates', () async {
        final transformer = TurboTransformer(
          isolateThresholdBytes: 64,
          maxConcurrentIsolates: 2,
        );
        expect(transformer.maxConcurrentIsolates, 2);

        final futures = List<Future<dynamic>>.generate(6, (index) {
          final payload = Uint8List.fromList(
            utf8.encode(
              jsonEncode(<String, Object>{
                'id': index,
                'padding': 'p' * 128,
              }),
            ),
          );
          return transformer.transformResponse(
            TurboOptions<int>(
              responseType: ResponseType.json,
              mapper: slowWorkerMapper,
            ).compose(BaseOptions(), '/seq/$index'),
            ResponseBody.fromBytes(payload, 200, headers: _jsonHeaders()),
          );
        });

        final results = await Future.wait(futures);
        expect(results, <int>[0, 1, 2, 3, 4, 5]);
      });

      test('releases semaphore permit when a Worker Isolate throws so subsequent tasks proceed', () async {
        final transformer = TurboTransformer(
          isolateThresholdBytes: 16,
          maxConcurrentIsolates: 1,
        );
        final malformedLargeJson = Uint8List.fromList(
          utf8.encode('{invalid-${'z' * 32}'),
        );
        final validLargeJson = Uint8List.fromList(
          utf8.encode('{"ok":true,"pad":"${'a' * 32}"}'),
        );

        await expectLater(
          transformer.transformResponse(
            RequestOptions(path: '/worker-fail', responseType: ResponseType.json),
            ResponseBody.fromBytes(malformedLargeJson, 200, headers: _jsonHeaders()),
          ),
          throwsA(isA<FormatException>()),
        );

        final nextResult = await transformer.transformResponse(
          RequestOptions(path: '/worker-recover', responseType: ResponseType.json),
          ResponseBody.fromBytes(validLargeJson, 200, headers: _jsonHeaders()),
        );
        expect(nextResult, <String, dynamic>{'ok': true, 'pad': 'a' * 32});
      });
    });

    group('Timeline tracing', () {
      List<TurboTimelineEvent> captureEvents() {
        final events = <TurboTimelineEvent>[];
        debugTurboTimelineObserver = events.add;
        addTearDown(() => debugTurboTimelineObserver = null);
        return events;
      }

      void expectBalancedAsyncSpan(
        List<TurboTimelineEvent> events,
        String name,
        int expectedCount,
      ) {
        final starts = events
            .where((e) => e.name == name && e.phase == 'start')
            .length;
        final finishes = events
            .where((e) => e.name == name && e.phase == 'finish')
            .length;
        expect(starts, expectedCount, reason: 'Expected $expectedCount start events for $name');
        expect(finishes, expectedCount, reason: 'Expected $expectedCount finish events for $name');
      }

      void expectNoSensitiveData(
        List<TurboTimelineEvent> events,
        List<String> secrets,
      ) {
        for (final event in events) {
          final serialized = '${event.name} ${event.arguments}';
          for (final secret in secrets) {
            expect(
              serialized,
              isNot(contains(secret)),
              reason: 'Timeline event must not leak sensitive data: $secret',
            );
          }
        }
      }

      test('records TurboFetch.transform only on Main Isolate below threshold without leaking data', () async {
        final events = captureEvents();
        final transformer = TurboTransformer(isolateThresholdBytes: 1024);
        const secretBody = '{"secret":"do-not-log-this"}';
        final bytes = Uint8List.fromList(utf8.encode(secretBody));

        final result = await transformer.transformResponse(
          RequestOptions(
            path: 'https://example.com/items?token=secret-url-token',
            responseType: ResponseType.json,
            headers: <String, Object?>{'Authorization': 'Bearer secret-hdr'},
          ),
          ResponseBody.fromBytes(bytes, 200, headers: _jsonHeaders()),
        );

        expect(result, <String, dynamic>{'secret': 'do-not-log-this'});
        expectBalancedAsyncSpan(events, 'TurboFetch.transform', 1);
        expectBalancedAsyncSpan(events, 'TurboFetch.semaphoreWait', 0);
        expectBalancedAsyncSpan(events, 'TurboFetch.offload', 0);
        expectNoSensitiveData(events, <String>[
          'do-not-log-this',
          'secret-url-token',
          'secret-hdr',
          'example.com',
        ]);
      });

      test('records transform, semaphoreWait, and offload pairs when offloading to Worker Isolate', () async {
        final events = captureEvents();
        final transformer = TurboTransformer(
          isolateThresholdBytes: 64,
          maxConcurrentIsolates: 1,
        );
        const secretToken = 'worker-secret-value';

        final payloads = List<Uint8List>.generate(
          2,
          (i) => Uint8List.fromList(
            utf8.encode(
              jsonEncode(<String, Object>{
                'id': i,
                'secret': secretToken,
                'padding': 'x' * 128,
              }),
            ),
          ),
        );

        await Future.wait(
          payloads.map(
            (payload) => transformer.transformResponse(
              RequestOptions(
                path: 'https://example.com/offload?apiKey=secret-key',
                responseType: ResponseType.json,
              ),
              ResponseBody.fromBytes(payload, 200, headers: _jsonHeaders()),
            ),
          ),
        );

        expectBalancedAsyncSpan(events, 'TurboFetch.transform', 2);
        expectBalancedAsyncSpan(events, 'TurboFetch.semaphoreWait', 2);
        expectBalancedAsyncSpan(events, 'TurboFetch.offload', 2);
        expectNoSensitiveData(events, <String>[
          secretToken,
          'secret-key',
          'example.com',
        ]);
      });

      test('finishes all started spans when decoding fails on Main or Worker Isolate', () async {
        final transformer = TurboTransformer(isolateThresholdBytes: 64);

        // 1. Malformed JSON below threshold (Main Isolate)
        var events = captureEvents();
        await expectLater(
          transformer.transformResponse(
            RequestOptions(path: '/bad-small', responseType: ResponseType.json),
            ResponseBody.fromBytes(
              Uint8List.fromList(utf8.encode('{invalid')),
              200,
              headers: _jsonHeaders(),
            ),
          ),
          throwsA(isA<FormatException>()),
        );
        expectBalancedAsyncSpan(events, 'TurboFetch.transform', 1);
        expectBalancedAsyncSpan(events, 'TurboFetch.semaphoreWait', 0);
        expectBalancedAsyncSpan(events, 'TurboFetch.offload', 0);

        // 2. Malformed JSON above threshold (Worker Isolate)
        events = captureEvents();
        final invalidLarge = Uint8List.fromList(
          utf8.encode('{invalid-${'z' * 128}'),
        );
        await expectLater(
          transformer.transformResponse(
            RequestOptions(path: '/bad-large', responseType: ResponseType.json),
            ResponseBody.fromBytes(invalidLarge, 200, headers: _jsonHeaders()),
          ),
          throwsA(isA<FormatException>()),
        );
        expectBalancedAsyncSpan(events, 'TurboFetch.transform', 1);
        expectBalancedAsyncSpan(events, 'TurboFetch.semaphoreWait', 1);
        expectBalancedAsyncSpan(events, 'TurboFetch.offload', 1);
      });

      test('timeTurboTimelineSync records syncStart/syncFinish pair on success and error, and span finish is idempotent', () {
        final events = captureEvents();

        final value = timeTurboTimelineSync<int>(
          'TurboFetch.isolateDecode',
          () => 42,
        );
        expect(value, 42);

        expect(
          () => timeTurboTimelineSync<void>(
            'TurboFetch.isolateDecode',
            () => throw StateError('decode boom'),
          ),
          throwsStateError,
        );

        expect(
          events.where((e) => e.name == 'TurboFetch.isolateDecode' && e.phase == 'syncStart'),
          hasLength(2),
        );
        expect(
          events.where((e) => e.name == 'TurboFetch.isolateDecode' && e.phase == 'syncFinish'),
          hasLength(2),
        );

        final span = startTurboTimeline('TurboFetch.transform');
        expect(span, isNotNull);
        span!.finish();
        span.finish();
        expectBalancedAsyncSpan(events, 'TurboFetch.transform', 1);
      });
    });

    group('Custom responseDecoder', () {
      test('uses sync and async responseDecoder for plain and json with and without mapper', () async {
        final transformer = TurboTransformer();
        // Raw non-UTF-8 bytes (e.g., Shift-JIS "あ" = 0x82 0xA0) that UTF-8 decoding would corrupt.
        final customBytes = Uint8List.fromList(<int>[0x82, 0xA0]);
        List<int>? capturedBytes;
        RequestOptions? capturedOptions;
        bool? capturedStreamWasEmpty;
        List<String>? capturedCharsetHeader;
        int? capturedStatusCode;

        String syncPlainDecoder(
          List<int> responseBytes,
          RequestOptions options,
          ResponseBody responseBody,
        ) {
          capturedBytes = responseBytes;
          capturedOptions = options;
          capturedCharsetHeader = responseBody.headers['content-type'];
          capturedStatusCode = responseBody.statusCode;
          return 'decoded:${responseBytes.join(',')}';
        }

        // 1. Sync responseDecoder for plain (no mapper)
        final plainOptions = RequestOptions(
          path: '/custom-plain',
          responseType: ResponseType.plain,
          responseDecoder: (bytes, options, body) async {
            capturedStreamWasEmpty = await body.stream.isEmpty;
            return syncPlainDecoder(bytes, options, body);
          },
        );
        final plainBody = ResponseBody.fromBytes(
          customBytes,
          202,
          headers: <String, List<String>>{
            'content-type': <String>['text/plain; charset=shift_jis'],
          },
        );
        final plainResult = await transformer.transformResponse(
          plainOptions,
          plainBody,
        );
        expect(plainResult, 'decoded:130,160');
        expect(capturedBytes, customBytes);
        expect(identical(capturedOptions, plainOptions), isTrue);
        expect(capturedStreamWasEmpty, isTrue);
        expect(capturedCharsetHeader, <String>['text/plain; charset=shift_jis']);
        expect(capturedStatusCode, 202);

        // 2. Sync responseDecoder for plain with TurboOptions.plain mapper
        final mappedPlain = await transformer.transformResponse(
          TurboOptions<String>.plain(
            mapper: (text) => text.toUpperCase(),
            responseDecoder: syncPlainDecoder,
          ).compose(BaseOptions(), '/custom-plain-mapped'),
          ResponseBody.fromBytes(customBytes, 200),
        );
        expect(mappedPlain, 'DECODED:130,160');

        // 3. Sync responseDecoder for json (no mapper)
        final jsonResult = await transformer.transformResponse(
          RequestOptions(
            path: '/custom-json',
            responseType: ResponseType.json,
            responseDecoder: (bytes, _, __) =>
                '{"hex":"${bytes.map((b) => b.toRadixString(16)).join()}"}',
          ),
          ResponseBody.fromBytes(customBytes, 200, headers: _jsonHeaders()),
        );
        expect(jsonResult, <String, dynamic>{'hex': '82a0'});

        // 4. Async responseDecoder for json with TurboOptions.json mapper
        final mappedJson = await transformer.transformResponse(
          TurboOptions<TestUser>.json(
            mapper: (json) =>
                TestUser((json as Map<String, dynamic>)['name'] as String),
            responseDecoder: (bytes, _, __) async =>
                '{"name":"async-${bytes.length}"}',
          ).compose(BaseOptions(), '/custom-json-mapped'),
          ResponseBody.fromBytes(customBytes, 200, headers: _jsonHeaders()),
        );
        expect(mappedJson, const TestUser('async-2'));
      });

      test('honors BaseOptions.responseDecoder and per-request TurboOptions override via Dio', () async {
        final rawBytes = Uint8List.fromList(<int>[0x82, 0xA0]);
        final fakeApi = FakeTurboFetchHostApi(
          onExecute: (_) async => TurboHttpResponse(
            statusCode: 200,
            headers: <String?, Object?>{
              'content-type': <String>['application/json'],
            },
            body: rawBytes,
          ),
        );
        final dio = createTestDio(fakeApi);
        dio.options.responseDecoder = (bytes, _, __) =>
            '{"source":"base","len":${bytes.length}}';

        // 1. Inherits BaseOptions.responseDecoder
        final baseResponse = await dio.get<Map<String, dynamic>>(
          'https://example.com/base',
        );
        expect(baseResponse.data, <String, dynamic>{'source': 'base', 'len': 2});

        // 2. Per-request TurboOptions overrides BaseOptions.responseDecoder
        final overrideResponse = await dio.get<String>(
          'https://example.com/override',
          options: TurboOptions<String>(
            responseType: ResponseType.plain,
            responseDecoder: (bytes, _, __) => 'override:${bytes.length}',
          ),
        );
        expect(overrideResponse.data, 'override:2');
      });

      test('does not invoke responseDecoder for stream or bytes and still offloads large bytes with mapper', () async {
        final mainIsolateName = Isolate.current.debugName ?? 'main';
        final transformer = TurboTransformer(isolateThresholdBytes: 64);
        var decoderCalls = 0;
        String countingDecoder(
          List<int> bytes,
          RequestOptions options,
          ResponseBody body,
        ) {
          decoderCalls++;
          return 'unexpected';
        }

        final baseOptions = BaseOptions(responseDecoder: countingDecoder);

        // 1. ResponseType.stream ignores responseDecoder
        final streamBody = ResponseBody.fromBytes(Uint8List(128), 200);
        final streamResult = await transformer.transformResponse(
          Options(responseType: ResponseType.stream).compose(baseOptions, '/s'),
          streamBody,
        );
        expect(identical(streamResult, streamBody), isTrue);
        expect(decoderCalls, 0);

        // 2. ResponseType.bytes (no mapper) ignores responseDecoder
        final rawBytes = Uint8List(128)..[0] = 55;
        final bytesResult = await transformer.transformResponse(
          Options(responseType: ResponseType.bytes).compose(baseOptions, '/b'),
          ResponseBody.fromBytes(rawBytes, 200),
        );
        expect(bytesResult, rawBytes);
        expect(decoderCalls, 0);

        // 3. ResponseType.bytes (with mapper >= threshold) still offloads to Worker Isolate
        final mappedBytes = await transformer.transformResponse(
          TurboOptions<String>.bytes(
            mapper: typedBytesIsolateMapper,
          ).compose(baseOptions, '/b-mapped'),
          ResponseBody.fromBytes(rawBytes, 200),
        ) as String;
        expect(decoderCalls, 0);
        expect(mappedBytes, startsWith('len=128;first=55;isolate='));
        expect(mappedBytes, isNot('len=128;first=55;isolate=$mainIsolateName'));
      });

      test('runs plain and json with responseDecoder entirely on Main Isolate regardless of isolateThresholdBytes', () async {
        final mainIsolateName = Isolate.current.debugName;
        final events = <TurboTimelineEvent>[];
        debugTurboTimelineObserver = events.add;
        addTearDown(() => debugTurboTimelineObserver = null);

        final transformer = TurboTransformer(isolateThresholdBytes: 32);
        final largePayload = Uint8List.fromList(utf8.encode('x' * 256));
        final nonSendablePort = ReceivePort();

        try {
          // 1. Large plain with responseDecoder and non-sendable closure mapper stays on Main Isolate
          final plainResult = await transformer.transformResponse(
            TurboOptions<String?>.plain(
              responseDecoder: (bytes, _, __) =>
                  'decoded-${bytes.length}-${nonSendablePort.isBroadcast}',
              mapper: (text) => '$text@${Isolate.current.debugName}',
            ).compose(BaseOptions(), '/large-custom-plain'),
            ResponseBody.fromBytes(largePayload, 200),
          );
          expect(plainResult, 'decoded-256-false@$mainIsolateName');

          // 2. Large json with responseDecoder and non-sendable closure mapper stays on Main Isolate
          final jsonResult = await transformer.transformResponse(
            TurboOptions<String?>.json(
              responseDecoder: (bytes, _, __) =>
                  '{"size":${bytes.length},"b":${nonSendablePort.isBroadcast}}',
              mapper: (json) {
                final map = json as Map<String, dynamic>;
                return '${map['size']}:${map['b']}@${Isolate.current.debugName}';
              },
            ).compose(BaseOptions(), '/large-custom-json'),
            ResponseBody.fromBytes(largePayload, 200, headers: _jsonHeaders()),
          );
          expect(jsonResult, '256:false@$mainIsolateName');
        } finally {
          nonSendablePort.close();
        }

        // Verify no Worker Isolate offload spans occurred and transform spans closed with offloaded=false.
        final transformFinishes = events
            .where((e) => e.name == 'TurboFetch.transform' && e.phase == 'finish')
            .toList();
        expect(transformFinishes, hasLength(2));
        for (final event in transformFinishes) {
          expect(event.arguments?['offloaded'], isFalse);
        }
        expect(
          events.where((e) => e.name == 'TurboFetch.semaphoreWait'),
          isEmpty,
        );
        expect(
          events.where((e) => e.name == 'TurboFetch.offload'),
          isEmpty,
        );
      });

      test('invokes responseDecoder even for empty (0-byte) payloads on plain and json', () async {
        final transformer = TurboTransformer(isolateThresholdBytes: 0);
        final emptyBytes = Uint8List(0);
        var plainCalls = 0;
        var jsonCalls = 0;

        final plainResult = await transformer.transformResponse(
          RequestOptions(
            path: '/empty-custom-plain',
            responseType: ResponseType.plain,
            responseDecoder: (bytes, _, __) {
              plainCalls++;
              expect(bytes, isEmpty);
              return 'empty-decoded';
            },
          ),
          ResponseBody.fromBytes(emptyBytes, 204),
        );
        expect(plainCalls, 1);
        expect(plainResult, 'empty-decoded');

        final jsonResult = await transformer.transformResponse(
          RequestOptions(
            path: '/empty-custom-json',
            responseType: ResponseType.json,
            responseDecoder: (bytes, _, __) {
              jsonCalls++;
              expect(bytes, isEmpty);
              return '{"empty":true}';
            },
          ),
          ResponseBody.fromBytes(emptyBytes, 204, headers: _jsonHeaders()),
        );
        expect(jsonCalls, 1);
        expect(jsonResult, <String, dynamic>{'empty': true});
      });

      test('normalizes null and empty-string responseDecoder results for json while preserving plain values', () async {
        final transformer = TurboTransformer();
        final sampleBytes = Uint8List.fromList(<int>[1, 2, 3]);

        // 1. json + null decoded -> null (and mapper receives null)
        final jsonNull = await transformer.transformResponse(
          RequestOptions(
            path: '/json-null',
            responseType: ResponseType.json,
            responseDecoder: (_, __, ___) => null,
          ),
          ResponseBody.fromBytes(sampleBytes, 200, headers: _jsonHeaders()),
        );
        expect(jsonNull, isNull);

        final jsonNullMapped = await transformer.transformResponse(
          TurboOptions<String>.json(
            responseDecoder: (_, __, ___) => null,
            mapper: (data) => data == null ? 'got-null' : 'unexpected',
          ).compose(BaseOptions(), '/json-null-mapped'),
          ResponseBody.fromBytes(sampleBytes, 200, headers: _jsonHeaders()),
        );
        expect(jsonNullMapped, 'got-null');

        // 2. json + empty string decoded -> null without invoking jsonDecode
        final jsonEmptyString = await transformer.transformResponse(
          RequestOptions(
            path: '/json-empty-str',
            responseType: ResponseType.json,
            responseDecoder: (_, __, ___) => '',
          ),
          ResponseBody.fromBytes(sampleBytes, 200, headers: _jsonHeaders()),
        );
        expect(jsonEmptyString, isNull);

        final jsonEmptyStringMapped = await transformer.transformResponse(
          TurboOptions<String>.json(
            responseDecoder: (_, __, ___) => '',
            mapper: (data) => data == null ? 'empty-as-null' : 'unexpected',
          ).compose(BaseOptions(), '/json-empty-str-mapped'),
          ResponseBody.fromBytes(sampleBytes, 200, headers: _jsonHeaders()),
        );
        expect(jsonEmptyStringMapped, 'empty-as-null');

        // 3. plain + null decoded -> returns null as-is (generic mapper receives null)
        final plainNull = await transformer.transformResponse(
          RequestOptions(
            path: '/plain-null',
            responseType: ResponseType.plain,
            responseDecoder: (_, __, ___) => null,
          ),
          ResponseBody.fromBytes(sampleBytes, 200),
        );
        expect(plainNull, isNull);

        final plainNullGenericMapped = await transformer.transformResponse(
          TurboOptions<String>(
            responseType: ResponseType.plain,
            responseDecoder: (_, __, ___) => null,
            mapper: (data) => data == null ? 'plain-null' : 'unexpected',
          ).compose(BaseOptions(), '/plain-null-mapped'),
          ResponseBody.fromBytes(sampleBytes, 200),
        );
        expect(plainNullGenericMapped, 'plain-null');

        // 4. plain + null decoded with TurboOptions.plain throws TypeError (mapper expects non-null String)
        await expectLater(
          transformer.transformResponse(
            TurboOptions<String>.plain(
              responseDecoder: (_, __, ___) => null,
              mapper: (text) => text,
            ).compose(BaseOptions(), '/plain-null-typed'),
            ResponseBody.fromBytes(sampleBytes, 200),
          ),
          throwsA(isA<TypeError>()),
        );
      });

      test('propagates decoder and jsonDecode exceptions while finishing Timeline spans', () async {
        final events = <TurboTimelineEvent>[];
        debugTurboTimelineObserver = events.add;
        addTearDown(() => debugTurboTimelineObserver = null);

        final transformer = TurboTransformer();
        final sampleBytes = Uint8List.fromList(<int>[1, 2, 3]);

        // 1. Sync exception from responseDecoder
        await expectLater(
          transformer.transformResponse(
            RequestOptions(
              path: '/decoder-sync-error',
              responseType: ResponseType.plain,
              responseDecoder: (_, __, ___) => throw StateError('sync decode failed'),
            ),
            ResponseBody.fromBytes(sampleBytes, 200),
          ),
          throwsStateError,
        );

        // 2. Async error from responseDecoder
        await expectLater(
          transformer.transformResponse(
            RequestOptions(
              path: '/decoder-async-error',
              responseType: ResponseType.json,
              responseDecoder: (_, __, ___) async =>
                  throw StateError('async decode failed'),
            ),
            ResponseBody.fromBytes(sampleBytes, 200, headers: _jsonHeaders()),
          ),
          throwsStateError,
        );

        // 3. Malformed JSON returned by responseDecoder -> FormatException
        await expectLater(
          transformer.transformResponse(
            RequestOptions(
              path: '/decoder-bad-json',
              responseType: ResponseType.json,
              responseDecoder: (_, __, ___) => '{not-valid-json',
            ),
            ResponseBody.fromBytes(sampleBytes, 200, headers: _jsonHeaders()),
          ),
          throwsA(isA<FormatException>()),
        );

        final starts = events
            .where((e) => e.name == 'TurboFetch.transform' && e.phase == 'start')
            .length;
        final finishes = events
            .where((e) => e.name == 'TurboFetch.transform' && e.phase == 'finish')
            .length;
        expect(starts, 3);
        expect(finishes, 3);
      });
    });

    group('Content-Type MIME handling for ResponseType.json', () {
      test('decodes JSON for application/json, text/json, and +json subtypes on Main and Worker Isolate', () async {
        final transformer = TurboTransformer(isolateThresholdBytes: 64);
        final smallJson = Uint8List.fromList(utf8.encode('{"ok":true}'));
        final largeJson = Uint8List.fromList(
          utf8.encode(jsonEncode(<String, Object>{'pad': 'a' * 128})),
        );

        for (final mime in <String>[
          'application/json',
          'application/json; charset=utf-8',
          'text/json',
          'application/problem+json',
          'application/vnd.api+json; charset=utf-8',
        ]) {
          final smallResult = await transformer.transformResponse(
            RequestOptions(path: '/mime-small', responseType: ResponseType.json),
            ResponseBody.fromBytes(smallJson, 200, headers: _jsonHeaders(mime)),
          );
          expect(smallResult, <String, dynamic>{'ok': true}, reason: mime);

          final largeResult = await transformer.transformResponse(
            RequestOptions(path: '/mime-large', responseType: ResponseType.json),
            ResponseBody.fromBytes(largeJson, 200, headers: _jsonHeaders(mime)),
          );
          expect(
            largeResult,
            <String, dynamic>{'pad': 'a' * 128},
            reason: mime,
          );
        }
      });

      test('falls back to UTF-8 String when Content-Type is non-JSON, missing, empty list, or malformed MIME', () async {
        final mainIsolateName = Isolate.current.debugName ?? 'main';
        final transformer = TurboTransformer(isolateThresholdBytes: 64);
        final htmlBytes = Uint8List.fromList(
          utf8.encode('<html><body>502 Bad Gateway</body></html>'),
        );

        // 1. Small non-JSON Content-Type cases stay on Main Isolate and return String
        final nonJsonHeadersCases = <Map<String, List<String>>?>[
          <String, List<String>>{
            Headers.contentTypeHeader: <String>['text/html; charset=utf-8'],
          },
          <String, List<String>>{
            Headers.contentTypeHeader: <String>['text/plain'],
          },
          null,
          <String, List<String>>{
            Headers.contentTypeHeader: <String>[],
          },
          <String, List<String>>{
            Headers.contentTypeHeader: <String>['not-a-valid-mime///'],
          },
        ];

        for (final headers in nonJsonHeadersCases) {
          final result = await transformer.transformResponse(
            RequestOptions(path: '/non-json', responseType: ResponseType.json),
            ResponseBody.fromBytes(htmlBytes, 502, headers: headers),
          );
          expect(result, '<html><body>502 Bad Gateway</body></html>');
        }

        // 2. Large non-JSON body with ResponseType.json offloads plain decoding + mapper to Worker Isolate
        final largeHtmlBytes = Uint8List.fromList(
          utf8.encode('<html>${'E' * 128}</html>'),
        );
        final mappedLargeHtml = await transformer.transformResponse(
          TurboOptions<String>(
            responseType: ResponseType.json,
            mapper: plainSummaryMapper,
          ).compose(BaseOptions(), '/large-non-json'),
          ResponseBody.fromBytes(
            largeHtmlBytes,
            502,
            headers: <String, List<String>>{
              Headers.contentTypeHeader: <String>['text/html'],
            },
          ),
        ) as String;
        expect(mappedLargeHtml, startsWith('len=141;isolate='));
        expect(mappedLargeHtml, isNot('len=141;isolate=$mainIsolateName'));
      });

      test('allows validateStatus to receive HTML 502 error pages as String via Dio with default ResponseType.json', () async {
        const htmlError = '<html><body>502 Bad Gateway</body></html>';
        final fakeApi = FakeTurboFetchHostApi(
          onExecute: (_) async => TurboHttpResponse(
            statusCode: 502,
            statusMessage: 'Bad Gateway',
            headers: <String?, Object?>{
              'content-type': <String>['text/html; charset=utf-8'],
            },
            body: Uint8List.fromList(utf8.encode(htmlError)),
          ),
        );
        final dio = createTestDio(fakeApi);

        final response = await dio.get<dynamic>(
          'https://example.com/upstream-down',
          options: TurboOptions<dynamic>(
            validateStatus: (status) => status != null && status < 600,
          ),
        );
        expect(response.statusCode, 502);
        expect(response.data, htmlError);
      });

      test('returns empty String for 0-byte ResponseType.json when Content-Type is missing or non-JSON', () async {
        final transformer = TurboTransformer();
        final emptyBytes = Uint8List(0);

        final missingHeaderResult = await transformer.transformResponse(
          RequestOptions(path: '/204-no-ct', responseType: ResponseType.json),
          ResponseBody.fromBytes(emptyBytes, 204),
        );
        expect(missingHeaderResult, '');

        final textPlainMapped = await transformer.transformResponse(
          TurboOptions<String>(
            responseType: ResponseType.json,
            mapper: (data) => 'type=${data.runtimeType};val="$data"',
          ).compose(BaseOptions(), '/204-text'),
          ResponseBody.fromBytes(
            emptyBytes,
            204,
            headers: <String, List<String>>{
              Headers.contentTypeHeader: <String>['text/plain'],
            },
          ),
        );
        expect(textPlainMapped, 'type=String;val=""');
      });

      test('skips jsonDecode for custom responseDecoder when ResponseType.json has non-JSON Content-Type', () async {
        final transformer = TurboTransformer();
        final sampleBytes = Uint8List.fromList(<int>[0x82, 0xA0]);

        final textResult = await transformer.transformResponse(
          RequestOptions(
            path: '/custom-non-json',
            responseType: ResponseType.json,
            responseDecoder: (_, __, ___) => '<html>Shift-JIS error</html>',
          ),
          ResponseBody.fromBytes(
            sampleBytes,
            502,
            headers: <String, List<String>>{
              Headers.contentTypeHeader: <String>['text/html; charset=shift_jis'],
            },
          ),
        );
        expect(textResult, '<html>Shift-JIS error</html>');

        final missingHeaderNull = await transformer.transformResponse(
          RequestOptions(
            path: '/custom-missing-ct',
            responseType: ResponseType.json,
            responseDecoder: (_, __, ___) => '',
          ),
          ResponseBody.fromBytes(sampleBytes, 200),
        );
        expect(missingHeaderNull, '');
      });
    });
  });
}
