import 'dart:convert';
import 'dart:io' show Platform;
import 'dart:isolate';
import 'dart:typed_data';

import 'package:dio/dio.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:flutter_turbo_fetch/flutter_turbo_fetch.dart';
import 'package:flutter_turbo_fetch/src/turbo_timeline.dart';

import 'test_helpers.dart';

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

      test('decodes ResponseType.json with and without mapper on Main Isolate', () async {
        final transformer = TurboTransformer(isolateThresholdBytes: 24 * 1024);
        final jsonBytes = Uint8List.fromList(utf8.encode('{"status":"ok"}'));

        final jsonResult = await transformer.transformResponse(
          RequestOptions(path: '/j', responseType: ResponseType.json),
          ResponseBody.fromBytes(jsonBytes, 200),
        );
        expect(jsonResult, <String, dynamic>{'status': 'ok'});

        final mappedJsonResult = await transformer.transformResponse(
          TurboOptions<String>(
            responseType: ResponseType.json,
            mapper: (data) => (data as Map<String, dynamic>)['status'] as String,
          ).compose(BaseOptions(), '/j'),
          ResponseBody.fromBytes(jsonBytes, 200),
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

        // 4. json empty payload
        final jsonEmpty = await transformer.transformResponse(
          RequestOptions(path: '/j', responseType: ResponseType.json),
          ResponseBody.fromBytes(emptyBytes, 204),
        );
        expect(jsonEmpty, isNull);

        final jsonEmptyMapped = await transformer.transformResponse(
          TurboOptions<String>(
            responseType: ResponseType.json,
            mapper: (data) => data == null ? 'null_payload' : 'non_null',
          ).compose(BaseOptions(), '/j'),
          ResponseBody.fromBytes(emptyBytes, 204),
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
            ResponseBody.fromBytes(emptyBytes, 200),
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
          ResponseBody.fromBytes(largeJsonBytes, 200),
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
            ResponseBody.fromBytes(payload, 200),
          );
        });

        final results = await Future.wait(futures);
        expect(results, <int>[0, 1, 2, 3, 4, 5]);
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
          ResponseBody.fromBytes(bytes, 200),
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
              ResponseBody.fromBytes(payload, 200),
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
            ResponseBody.fromBytes(invalidLarge, 200),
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
  });
}
