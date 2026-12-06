import 'dart:convert';
import 'dart:ui' show FrameTiming, TimingsCallback;

import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:flutter_turbo_fetch/src/messages.g.dart';
import 'package:flutter_turbo_fetch_example/benchmark/benchmark_models.dart';
import 'package:flutter_turbo_fetch_example/benchmark/verified_benchmark.dart';
import 'package:flutter_turbo_fetch_example/benchmark/verified_session.dart';

void main() {
  final binding = TestWidgetsFlutterBinding.ensureInitialized();
  test('Missing observations remain unavailable', () {
    expect(summarizeSamples([]), isNull);
  });

  test('Statistics include the median and sample standard deviation', () {
    final result = summarizeSamples([1, 2, 3, 4])!;
    expect(result['mean'], 2.5);
    expect(result['median'], 2.5);
    expect(result['p95'], 4);
    expect(result['min'], 1);
    expect(result['max'], 4);
    expect(result['sample_stddev'], closeTo(1.2909944487, 0.00001));
  });

  test('The execution schedule rotates each adapter through each position', () {
    expect(rotatedPresets(0).map((p) => p.id),
        ['io_http1', 'dio_http2', 'turbo_fetch']);
    expect(rotatedPresets(1).map((p) => p.id),
        ['dio_http2', 'turbo_fetch', 'io_http1']);
    expect(rotatedPresets(2).map((p) => p.id),
        ['turbo_fetch', 'io_http1', 'dio_http2']);
  });

  test('Payload validation rejects incomplete or mismatched JSON', () {
    expect(() => validatePayload({'sizeKb': 5, 'count': 1, 'items': []}, 5),
        throwsFormatException);
    expect(
        () => validatePayload({
              'sizeKb': 10,
              'count': 1,
              'items': [{}]
            }, 5),
        throwsFormatException);
    expect(
        () => validatePayload({
              'sizeKb': 5,
              'count': 1,
              'items': [{}]
            }, 5),
        returnsNormally);
  });

  test(
      'Trials record complete-body bytes, protocol and successful JSON decoding',
      () async {
    const channel = BasicMessageChannel<Object?>(
      'dev.flutter.pigeon.flutter_turbo_fetch.TurboFetchHostApi.executeRequest',
      TurboFetchHostApi.pigeonChannelCodec,
    );
    binding.defaultBinaryMessenger
        .setMockDecodedMessageHandler<Object?>(channel, (message) async {
      final request = (message as List<Object?>).single! as TurboHttpRequest;
      final size = int.parse(Uri.parse(request.url).queryParameters['sizeKb']!);
      final bytes = Uint8List.fromList(utf8.encode(jsonEncode({
        'sizeKb': size,
        'count': 1,
        'items': [{}]
      })));
      return <Object?>[
        TurboHttpResponse(statusCode: 200, body: bytes, headers: {
          'content-type': ['application/json'],
          'content-length': ['${bytes.length}'],
          'x-http-version': ['2.0'],
        })
      ];
    });
    addTearDown(() => binding.defaultBinaryMessenger
        .setMockDecodedMessageHandler(channel, null));
    final client = VerifiedBenchmarkClient(
        BenchmarkPreset.turboFetch, 'https://localhost:8444', true);
    addTearDown(client.close);
    final result = await client.run(BenchmarkScenario.scenarioA, 0, 2);
    expect(result['success'], 90);
    expect(result['failure'], 0);
    final rows = result['requests'] as List<Map<String, Object?>>;
    expect(rows, hasLength(90));
    for (final row in rows) {
      expect(row['status'], 200);
      expect(row['response_bytes'], greaterThan(0));
      expect(row['http_version'], '2.0');
      expect(row['network_ms'], isNonNegative);
      expect(row['parse_ms'], isNonNegative);
    }
    expect(result['jank_frames'], isNull);
    expect(result['max_frame_ms'], isNull);
  });

  test('Session start metadata includes platform, engine, and generic log prefix', () {
    expect(benchmarkLogPrefix, 'TURBO_BENCHMARK');
    expect(benchmarkEvidenceFileName, 'turbo-benchmark.jsonl');
    expect(benchmarkDiagnosticFileName, 'turbo-benchmark-diagnostic.txt');

    final explicit = buildSessionStartRecord(
      platform: 'android',
      engineOverride: 'cronet',
      sourceSha: 'a' * 40,
      osVersion: 'Android 16',
      allowLocalCertificate: false,
      isReleaseMode: true,
    );
    expect(explicit['type'], 'session_start');
    expect(explicit['platform'], 'android');
    expect(explicit['engine'], 'cronet');
    expect(explicit['mode'], 'release');
    expect(explicit['local_tls_bypass'], isFalse);

    final defaulted = buildSessionStartRecord(
      platform: 'android',
      engineOverride: '',
      sourceSha: 'b' * 40,
      osVersion: 'Android 16',
      allowLocalCertificate: true,
      isReleaseMode: false,
    );
    expect(defaulted['engine'], 'okhttp');
    expect(defaulted['mode'], 'debug');

    final line = formatBenchmarkLogLine(explicit);
    expect(line, startsWith('TURBO_BENCHMARK '));
    final decoded =
        jsonDecode(line.substring('TURBO_BENCHMARK '.length)) as Map<String, dynamic>;
    expect(decoded['platform'], 'android');
    expect(decoded['engine'], 'cronet');
  });

  test('Session start metadata distinguishes profile mode from release and debug', () {
    final profile = buildSessionStartRecord(
      platform: 'android',
      engineOverride: 'okhttp',
      sourceSha: 'c' * 40,
      osVersion: 'Android 16',
      allowLocalCertificate: false,
      isReleaseMode: false,
      isProfileMode: true,
    );
    expect(profile['mode'], 'profile');
  });

  test('Configuration validation rejects frame metrics outside profile mode', () {
    expect(
      () => validateVerifiedBenchmarkConfiguration(
        baseUrl: 'https://localhost:8444',
        allowLocalCertificate: true,
        collectFrameMetrics: true,
        isProfileMode: false,
      ),
      throwsStateError,
    );
    expect(
      () => validateVerifiedBenchmarkConfiguration(
        baseUrl: 'https://localhost:8444',
        allowLocalCertificate: true,
        collectFrameMetrics: true,
        isProfileMode: true,
      ),
      returnsNormally,
    );
    expect(
      () => validateVerifiedBenchmarkConfiguration(
        baseUrl: 'https://localhost:8444',
        allowLocalCertificate: true,
        collectFrameMetrics: false,
        isProfileMode: false,
      ),
      returnsNormally,
    );
  });

  test('Profile frame metrics mode collects jank_frames and max_frame_ms and unregisters callback', () async {
    const channel = BasicMessageChannel<Object?>(
      'dev.flutter.pigeon.flutter_turbo_fetch.TurboFetchHostApi.executeRequest',
      TurboFetchHostApi.pigeonChannelCodec,
    );
    TimingsCallback? registeredCallback;
    var removedCallbackCount = 0;

    FrameTiming createTiming(int totalMicros) => FrameTiming(
          vsyncStart: 0,
          buildStart: 0,
          buildFinish: totalMicros ~/ 2,
          rasterStart: totalMicros ~/ 2,
          rasterFinish: totalMicros,
          rasterFinishWallTime: totalMicros,
        );

    var emittedTimings = false;
    binding.defaultBinaryMessenger
        .setMockDecodedMessageHandler<Object?>(channel, (message) async {
      if (!emittedTimings && registeredCallback != null) {
        emittedTimings = true;
        registeredCallback!(<FrameTiming>[
          createTiming(8000), // 8.00 ms (ok)
          createTiming(16670), // 16.67 ms (boundary, not > 16.67)
          createTiming(16680), // 16.68 ms (jank #1)
          createTiming(25000), // 25.00 ms (jank #2, max)
        ]);
      }
      final request = (message as List<Object?>).single! as TurboHttpRequest;
      final size = int.parse(Uri.parse(request.url).queryParameters['sizeKb']!);
      final bytes = Uint8List.fromList(utf8.encode(jsonEncode({
        'sizeKb': size,
        'count': 1,
        'items': [{}],
      })));
      return <Object?>[
        TurboHttpResponse(statusCode: 200, body: bytes, headers: {
          'content-type': ['application/json'],
          'content-length': ['${bytes.length}'],
          'x-http-version': ['2.0'],
        })
      ];
    });
    addTearDown(() => binding.defaultBinaryMessenger
        .setMockDecodedMessageHandler(channel, null));

    final client = VerifiedBenchmarkClient(
      BenchmarkPreset.turboFetch,
      'https://localhost:8444',
      true,
      mode: 'profile',
      collectFrameMetrics: true,
      addTimingsCallback: (cb) => registeredCallback = cb,
      removeTimingsCallback: (cb) {
        if (identical(cb, registeredCallback)) {
          removedCallbackCount++;
          registeredCallback = null;
        }
      },
    );
    addTearDown(client.close);

    final result = await client.run(BenchmarkScenario.scenarioA, 0, 2);
    expect(result['mode'], 'profile');
    expect(result['jank_frames'], 2);
    expect(result['max_frame_ms'], closeTo(25.0, 0.001));
    expect(removedCallbackCount, 1);
    expect(registeredCallback, isNull);
  });

  test('Profile frame metrics mode keeps jank_frames and max_frame_ms null when zero frames occur', () async {
    const channel = BasicMessageChannel<Object?>(
      'dev.flutter.pigeon.flutter_turbo_fetch.TurboFetchHostApi.executeRequest',
      TurboFetchHostApi.pigeonChannelCodec,
    );
    binding.defaultBinaryMessenger
        .setMockDecodedMessageHandler<Object?>(channel, (message) async {
      final request = (message as List<Object?>).single! as TurboHttpRequest;
      final size = int.parse(Uri.parse(request.url).queryParameters['sizeKb']!);
      final bytes = Uint8List.fromList(utf8.encode(jsonEncode({
        'sizeKb': size,
        'count': 1,
        'items': [{}],
      })));
      return <Object?>[
        TurboHttpResponse(statusCode: 200, body: bytes, headers: {
          'content-type': ['application/json'],
          'content-length': ['${bytes.length}'],
          'x-http-version': ['2.0'],
        })
      ];
    });
    addTearDown(() => binding.defaultBinaryMessenger
        .setMockDecodedMessageHandler(channel, null));

    final client = VerifiedBenchmarkClient(
      BenchmarkPreset.turboFetch,
      'https://localhost:8444',
      true,
      mode: 'profile',
      collectFrameMetrics: true,
      addTimingsCallback: (_) {},
      removeTimingsCallback: (_) {},
    );
    addTearDown(client.close);

    final result = await client.run(BenchmarkScenario.scenarioA, 0, 2);
    expect(result['mode'], 'profile');
    expect(result['jank_frames'], isNull);
    expect(result['max_frame_ms'], isNull);
  });
}
