import 'dart:async';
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

void main() {
  group('TurboHttpAdapter', () {
    group('Request & response conversion', () {
      test('aggregates multi-chunk request stream and normalizes headers', () async {
        final fakeApi = FakeTurboFetchHostApi(
          onExecute: (req) async => TurboHttpResponse(
            statusCode: 201,
            statusMessage: 'Created',
            headers: <String?, Object?>{
              'X-Custom-Header': <String>['val1', 'val2'],
              'Content-Type': 'application/json',
            },
            body: Uint8List.fromList(utf8.encode('{"created":true}')),
          ),
        );
        final adapter = TurboHttpAdapter(
          // ignore: deprecated_member_use_from_same_package
          allowBadCertificates: true,
          hostApi: fakeApi,
        );

        final chunks = Stream<Uint8List>.fromIterable(<Uint8List>[
          Uint8List.fromList(<int>[1, 2, 3]),
          Uint8List.fromList(<int>[4, 5]),
        ]);

        final options = RequestOptions(
          path: 'https://example.com/items',
          method: 'post',
          headers: <String, Object?>{
            'Accept': <String>['application/json', 'text/plain'],
            'Authorization': 'Bearer token',
          },
          connectTimeout: const Duration(seconds: 5),
          receiveTimeout: const Duration(seconds: 10),
          sendTimeout: const Duration(seconds: 7),
          followRedirects: false,
        );

        final responseBody = await adapter.fetch(options, chunks, null);

        expect(fakeApi.lastRequest, isNotNull);
        final sent = fakeApi.lastRequest!;
        expect(sent.url, 'https://example.com/items');
        expect(sent.method, 'POST');
        expect(sent.body, Uint8List.fromList(<int>[1, 2, 3, 4, 5]));
        expect(sent.headers['Accept'], 'application/json, text/plain');
        expect(sent.headers['Authorization'], 'Bearer token');
        expect(sent.connectTimeoutMs, 5000);
        expect(sent.receiveTimeoutMs, 10000);
        expect(sent.sendTimeoutMs, 7000);
        expect(sent.followRedirects, isFalse);
        expect(sent.allowBadCertificates, isTrue);

        expect(responseBody.statusCode, 201);
        expect(responseBody.statusMessage, 'Created');
        expect(responseBody.headers['x-custom-header'], <String>['val1', 'val2']);
        expect(responseBody.headers['content-type'], <String>['application/json']);
      });

      test('handles ResponseType.stream via native batch fetch without fallback', () async {
        final expectedBytes = Uint8List.fromList(<int>[10, 20, 30, 40]);
        final fakeApi = FakeTurboFetchHostApi(
          onExecute: (_) async => TurboHttpResponse(
            statusCode: 200,
            body: expectedBytes,
          ),
        );
        final dio = createTestDio(fakeApi);

        final response = await dio.get<ResponseBody>(
          'https://example.com/stream',
          options: Options(responseType: ResponseType.stream),
        );

        expect(fakeApi.requests, hasLength(1));
        final receivedChunks = await response.data!.stream.toList();
        expect(receivedChunks, hasLength(1));
        expect(receivedChunks.first, expectedBytes);
      });

      test('normalizes single non-iterable response headers to list format', () async {
        final headerFakeApi = FakeTurboFetchHostApi(
          onExecute: (_) async => TurboHttpResponse(
            statusCode: 200,
            headers: <String?, Object?>{
              'Server': 'TurboServer/1.0', // Non-iterable single string
            },
            body: Uint8List(0),
          ),
        );
        final adapter = TurboHttpAdapter(hostApi: headerFakeApi);
        final responseBody = await adapter.fetch(
          RequestOptions(path: 'https://example.com'),
          null,
          null,
        );
        expect(responseBody.headers['server'], <String>['TurboServer/1.0']);
      });

      test('merges response headers when keys collide differing only by case', () async {
        final fakeApi = FakeTurboFetchHostApi(
          onExecute: (_) async => TurboHttpResponse(
            statusCode: 200,
            headers: <String?, Object?>{
              'Set-Cookie': <String>['a=1', 'b=2'],
              'set-cookie': <String>['c=3'],
              'X-Dup': 'first',
              'x-dup': <Object?>['second', null, 3],
            },
            body: Uint8List(0),
          ),
        );
        final adapter = TurboHttpAdapter(hostApi: fakeApi);

        final responseBody = await adapter.fetch(
          RequestOptions(path: 'https://example.com/header-merge'),
          null,
          null,
        );

        expect(
          responseBody.headers['set-cookie'],
          <String>['a=1', 'b=2', 'c=3'],
        );
        expect(
          responseBody.headers['x-dup'],
          <String>['first', 'second', '3'],
        );
      });

      test('handles null/non-string header entries and null response body safely', () async {
        final fakeApi = FakeTurboFetchHostApi(
          onExecute: (_) async => TurboHttpResponse(
            statusCode: 204,
            headers: <String?, Object?>{
              null: <String>['ignored-null-key'],
              'X-Null-Value': null,
              'X-Mixed-List': <Object?>['v1', null, 42],
              'X-Int-Single': 123,
            },
            body: null,
          ),
        );
        final adapter = TurboHttpAdapter(hostApi: fakeApi);

        final responseBody = await adapter.fetch(
          RequestOptions(
            path: 'https://example.com/edge',
            headers: <String, Object?>{
              'X-Omitted': null,
              'X-Numeric-List': <Object>[1, 2],
              'X-Numeric-Single': 99,
            },
          ),
          null,
          null,
        );

        final sent = fakeApi.lastRequest!;
        expect(sent.headers.containsKey('X-Omitted'), isFalse);
        expect(sent.headers['X-Numeric-List'], '1, 2');
        expect(sent.headers['X-Numeric-Single'], '99');

        expect(responseBody.headers.containsKey('x-null-value'), isFalse);
        expect(responseBody.headers['x-mixed-list'], <String>['v1', '42']);
        expect(responseBody.headers['x-int-single'], <String>['123']);

        final chunks = await responseBody.stream.toList();
        expect(chunks, hasLength(1));
        expect(chunks.first, isEmpty);
      });

      test('checks platform support (Android, iOS, macOS, Windows, Linux allowed; others throw UnsupportedError) when hostApi is not overridden', () async {
        final adapter = TurboHttpAdapter();
        if (Platform.isAndroid ||
            Platform.isIOS ||
            Platform.isMacOS ||
            Platform.isWindows ||
            Platform.isLinux) {
          await expectLater(
            adapter.fetch(RequestOptions(path: 'https://example.com'), null, null),
            throwsA(isA<DioException>()),
          );
        } else {
          await expectLater(
            adapter.fetch(RequestOptions(path: 'https://example.com'), null, null),
            throwsA(isA<UnsupportedError>()),
          );
        }
      });

      test('generates unique requestId using Isolate hashCode and static counter', () async {
        final fakeApi = FakeTurboFetchHostApi();
        final adapter1 = TurboHttpAdapter(hostApi: fakeApi);
        final adapter2 = TurboHttpAdapter(hostApi: fakeApi);

        await adapter1.fetch(RequestOptions(path: 'https://example.com/1'), null, null);
        await adapter2.fetch(RequestOptions(path: 'https://example.com/2'), null, null);
        await adapter1.fetch(RequestOptions(path: 'https://example.com/3'), null, null);

        expect(fakeApi.requests, hasLength(3));

        final reqId1 = fakeApi.requests[0].requestId;
        final reqId2 = fakeApi.requests[1].requestId;
        final reqId3 = fakeApi.requests[2].requestId;

        final expectedPrefix = 'turbo_${Isolate.current.hashCode}_';
        expect(reqId1.startsWith(expectedPrefix), isTrue);
        expect(reqId2.startsWith(expectedPrefix), isTrue);
        expect(reqId3.startsWith(expectedPrefix), isTrue);

        final counter1 = int.parse(reqId1.substring(expectedPrefix.length));
        final counter2 = int.parse(reqId2.substring(expectedPrefix.length));
        final counter3 = int.parse(reqId3.substring(expectedPrefix.length));

        expect(counter2, equals(counter1 + 1));
        expect(counter3, equals(counter2 + 1));
      });
    });

    group('Lifecycle and closing', () {
      test('throws StateError when fetch is called after close()', () async {
        final adapter = TurboHttpAdapter(hostApi: FakeTurboFetchHostApi());
        adapter.close();

        await expectLater(
          adapter.fetch(RequestOptions(path: 'https://example.com'), null, null),
          throwsA(isA<StateError>()),
        );
      });

      test('close(force: false) allows in-flight requests to complete gracefully', () async {
        final completer = Completer<TurboHttpResponse>();
        final fakeApi = FakeTurboFetchHostApi(
          onExecute: (_) => completer.future,
        );
        final adapter = TurboHttpAdapter(hostApi: fakeApi);

        final future = adapter.fetch(
          RequestOptions(path: 'https://example.com/inflight'),
          null,
          null,
        );

        adapter.close(force: false);

        expect(fakeApi.cancelledRequestIds, isEmpty);

        completer.complete(
          TurboHttpResponse(
            statusCode: 200,
            body: Uint8List(0),
          ),
        );
        final response = await future;
        expect(response.statusCode, 200);
      });

      test('close(force: true) cancels in-flight requests via cancelRequest', () async {
        final completers = <String, Completer<TurboHttpResponse>>{};
        late FakeTurboFetchHostApi fakeApi;
        fakeApi = FakeTurboFetchHostApi(
          onExecute: (req) {
            final c = Completer<TurboHttpResponse>();
            completers[req.requestId] = c;
            return c.future;
          },
          onCancel: (id) {
            final c = completers[id];
            if (c != null && !c.isCompleted) {
              c.complete(
                TurboHttpResponse(
                  errorCode: 'cancel',
                  errorMessage: 'Request cancelled by force close',
                ),
              );
            }
          },
        );
        final adapter = TurboHttpAdapter(hostApi: fakeApi);

        final future1 = adapter.fetch(
          RequestOptions(path: 'https://example.com/1'),
          null,
          null,
        );
        final future2 = adapter.fetch(
          RequestOptions(path: 'https://example.com/2'),
          null,
          null,
        );

        expect(fakeApi.requests, hasLength(2));
        final id1 = fakeApi.requests[0].requestId;
        final id2 = fakeApi.requests[1].requestId;

        adapter.close(force: true);

        expect(fakeApi.cancelledRequestIds, containsAll(<String>[id1, id2]));

        await expectLater(
          future1,
          throwsA(
            isA<DioException>().having(
              (e) => e.type,
              'type',
              DioExceptionType.cancel,
            ),
          ),
        );
        await expectLater(
          future2,
          throwsA(
            isA<DioException>().having(
              (e) => e.type,
              'type',
              DioExceptionType.cancel,
            ),
          ),
        );
      });

      test('close(force: true) during requestStream aggregation cancels before executeRequest, while close(force: false) completes', () async {
        // 1. force: true during requestStream -> cancels without calling executeRequest
        final fakeApiForce = FakeTurboFetchHostApi();
        final adapterForce = TurboHttpAdapter(hostApi: fakeApiForce);
        final controllerForce = StreamController<Uint8List>();

        final futureForce = adapterForce.fetch(
          RequestOptions(path: 'https://example.com/upload', method: 'POST'),
          controllerForce.stream,
          null,
        );

        final expectation = expectLater(
          futureForce,
          throwsA(
            isA<DioException>().having(
              (e) => e.type,
              'type',
              DioExceptionType.cancel,
            ),
          ),
        );

        adapterForce.close(force: true);
        controllerForce.add(Uint8List.fromList(<int>[1, 2, 3]));
        await controllerForce.close();

        await expectation;
        expect(fakeApiForce.requests, isEmpty);

        // 2. force: false during requestStream -> allows in-flight request to complete
        final fakeApiGraceful = FakeTurboFetchHostApi();
        final adapterGraceful = TurboHttpAdapter(hostApi: fakeApiGraceful);
        final controllerGraceful = StreamController<Uint8List>();

        final futureGraceful = adapterGraceful.fetch(
          RequestOptions(path: 'https://example.com/upload', method: 'POST'),
          controllerGraceful.stream,
          null,
        );

        adapterGraceful.close(force: false);
        controllerGraceful.add(Uint8List.fromList(<int>[4, 5, 6]));
        await controllerGraceful.close();

        final response = await futureGraceful;
        expect(response.statusCode, 200);
        expect(fakeApiGraceful.requests, hasLength(1));
      });
    });

    group('Cancellation', () {
      test('CancelToken triggers cancelRequest and throws DioExceptionType.cancel', () async {
        final completer = Completer<TurboHttpResponse>();
        late FakeTurboFetchHostApi fakeApi;
        final cancelToken = CancelToken();

        fakeApi = FakeTurboFetchHostApi(
          onExecute: (_) {
            // Trigger cancellation synchronously upon request arrival without timers
            scheduleMicrotask(() => cancelToken.cancel('User cancelled'));
            return completer.future;
          },
          onCancel: (_) {
            if (!completer.isCompleted) {
              completer.complete(
                TurboHttpResponse(
                  errorCode: 'cancel',
                  errorMessage: 'Request cancelled by user',
                ),
              );
            }
          },
        );

        final dio = createTestDio(fakeApi);

        await expectLater(
          dio.get<dynamic>(
            'https://example.com/slow',
            cancelToken: cancelToken,
          ),
          throwsA(
            isA<DioException>().having(
              (e) => e.type,
              'type',
              DioExceptionType.cancel,
            ),
          ),
        );
        expect(fakeApi.cancelledRequestIds, hasLength(1));
        expect(
          fakeApi.cancelledRequestIds.first,
          equals(fakeApi.lastRequest?.requestId),
        );
      });

      test('throws DioExceptionType.cancel when response succeeded but request was cancelled (race condition)', () async {
        final cancelToken = CancelToken();
        final fakeApi = FakeTurboFetchHostApi(
          onExecute: (_) async {
            // Simulate cancellation arriving just before returning response
            cancelToken.cancel('Cancelled during response arrival');
            return TurboHttpResponse(
              statusCode: 200,
              body: Uint8List.fromList(utf8.encode('{"ok":true}')),
            );
          },
        );
        final dio = createTestDio(fakeApi);

        await expectLater(
          dio.get<dynamic>(
            'https://example.com/race-cancel',
            cancelToken: cancelToken,
          ),
          throwsA(
            isA<DioException>().having(
              (e) => e.type,
              'type',
              DioExceptionType.cancel,
            ),
          ),
        );
      });

      test('swallows errors thrown by hostApi.cancelRequest without leaking unhandled exceptions', () async {
        final completer = Completer<TurboHttpResponse>();
        final cancelToken = CancelToken();
        final fakeApi = FakeTurboFetchHostApi(
          onExecute: (_) {
            scheduleMicrotask(() => cancelToken.cancel('User cancelled'));
            return completer.future;
          },
          onCancel: (_) {
            if (!completer.isCompleted) {
              completer.complete(
                TurboHttpResponse(
                  errorCode: 'cancel',
                  errorMessage: 'Cancelled',
                ),
              );
            }
            throw Exception('Simulated cancelRequest channel error');
          },
        );
        final dio = createTestDio(fakeApi);

        await expectLater(
          dio.get<dynamic>(
            'https://example.com/cancel-error',
            cancelToken: cancelToken,
          ),
          throwsA(
            isA<DioException>().having(
              (e) => e.type,
              'type',
              DioExceptionType.cancel,
            ),
          ),
        );
      });

      test('handles cancelFuture completing with an error without leaking unhandled exceptions', () async {
        final responseCompleter = Completer<TurboHttpResponse>();
        final cancelCompleter = Completer<void>();
        final fakeApi = FakeTurboFetchHostApi(
          onExecute: (_) {
            scheduleMicrotask(
              () => cancelCompleter.completeError(
                Exception('Cancel trigger error'),
              ),
            );
            return responseCompleter.future;
          },
          onCancel: (_) {
            if (!responseCompleter.isCompleted) {
              responseCompleter.complete(
                TurboHttpResponse(
                  errorCode: 'cancel',
                  errorMessage: 'Cancelled',
                ),
              );
            }
          },
        );
        final adapter = TurboHttpAdapter(hostApi: fakeApi);

        await expectLater(
          adapter.fetch(
            RequestOptions(path: 'https://example.com/cancel-future-error'),
            null,
            cancelCompleter.future,
          ),
          throwsA(
            isA<DioException>().having(
              (e) => e.type,
              'type',
              DioExceptionType.cancel,
            ),
          ),
        );
        expect(fakeApi.cancelledRequestIds, hasLength(1));
      });
    });

    group('Error handling & DioException mapping', () {
      test('maps connectionTimeout, sendTimeout, and receiveTimeout accurately', () async {
        final cases = <String, DioExceptionType>{
          'connectionTimeout': DioExceptionType.connectionTimeout,
          'sendTimeout': DioExceptionType.sendTimeout,
          'receiveTimeout': DioExceptionType.receiveTimeout,
        };

        for (final entry in cases.entries) {
          final fakeApi = FakeTurboFetchHostApi(
            onExecute: (_) async => TurboHttpResponse(
              errorCode: entry.key,
              errorMessage: 'Simulated ${entry.key}',
            ),
          );
          final dio = createTestDio(fakeApi);

          await expectLater(
            dio.get<dynamic>('https://example.com/timeout'),
            throwsA(
              isA<DioException>()
                  .having((e) => e.type, 'type', entry.value)
                  .having((e) => e.message, 'message', 'Simulated ${entry.key}'),
            ),
          );
        }
      });

      test('maps badCertificate, connectionError, and unknown accurately', () async {
        final cases = <String, DioExceptionType>{
          'badCertificate': DioExceptionType.badCertificate,
          'connectionError': DioExceptionType.connectionError,
          'unknown': DioExceptionType.unknown,
        };

        for (final entry in cases.entries) {
          final fakeApi = FakeTurboFetchHostApi(
            onExecute: (_) async => TurboHttpResponse(
              errorCode: entry.key,
              errorMessage: 'Simulated ${entry.key}',
            ),
          );
          final dio = createTestDio(fakeApi);

          await expectLater(
            dio.get<dynamic>('https://example.com/error'),
            throwsA(
              isA<DioException>()
                  .having((e) => e.type, 'type', entry.value)
                  .having((e) => e.message, 'message', 'Simulated ${entry.key}'),
            ),
          );
        }
      });

      test('forwards maxResponseBytes and maps maxResponseBytesExceeded to DioExceptionType.unknown with limit in message', () async {
        final fakeApi = FakeTurboFetchHostApi(
          onExecute: (req) async => TurboHttpResponse(
            errorCode: 'maxResponseBytesExceeded',
            errorMessage:
                'Response body exceeded maxResponseBytes limit (${req.maxResponseBytes} bytes)',
          ),
        );
        final dio = createTestDio(fakeApi);

        await expectLater(
          dio.get<dynamic>(
            'https://example.com/large',
            options: TurboOptions(maxResponseBytes: 4096),
          ),
          throwsA(
            isA<DioException>()
                .having((e) => e.type, 'type', DioExceptionType.unknown)
                .having((e) => e.message, 'message', contains('4096 bytes')),
          ),
        );
        expect(fakeApi.lastRequest?.maxResponseBytes, 4096);
      });

      test('uses fallback message when native errorCode has null errorMessage', () async {
        final fakeApi = FakeTurboFetchHostApi(
          onExecute: (_) async => TurboHttpResponse(
            errorCode: 'maxResponseBytesExceeded',
            errorMessage: null, // null message triggers fallback resolver
          ),
        );
        final dio = createTestDio(fakeApi);

        await expectLater(
          dio.get<dynamic>(
            'https://example.com/exceeded-null-msg',
            options: TurboOptions(maxResponseBytes: 8192),
          ),
          throwsA(
            isA<DioException>()
                .having((e) => e.type, 'type', DioExceptionType.unknown)
                .having(
                  (e) => e.message,
                  'fallback message',
                  'Response body exceeded maxResponseBytes limit (8192 bytes)',
                ),
          ),
        );
      });

      test('handles non-200 status codes (404 / 500) via Dio validateStatus as badResponse', () async {
        final errorJson = Uint8List.fromList(
          utf8.encode('{"error":"Not Found"}'),
        );
        final fakeApi = FakeTurboFetchHostApi(
          onExecute: (_) async => TurboHttpResponse(
            statusCode: 404,
            statusMessage: 'Not Found',
            headers: <String?, Object?>{
              'content-type': <String>['application/json'],
            },
            body: errorJson,
          ),
        );
        final dio = createTestDio(fakeApi);

        await expectLater(
          dio.get<dynamic>('https://example.com/missing'),
          throwsA(
            isA<DioException>()
                .having((e) => e.type, 'type', DioExceptionType.badResponse)
                .having((e) => e.response?.statusCode, 'statusCode', 404)
                .having(
                  (e) => e.response?.data,
                  'decoded error body',
                  {'error': 'Not Found'},
                ),
          ),
        );

        final allowedResponse = await dio.get<Map<String, dynamic>>(
          'https://example.com/missing',
          options: TurboOptions(
            validateStatus: (status) => status != null && status < 500,
          ),
        );
        expect(allowedResponse.statusCode, 404);
        expect(allowedResponse.data, {'error': 'Not Found'});
      });

      test('wraps unexpected hostApi exceptions into DioException (unknown and cancel)', () async {
        final throwingApi = FakeTurboFetchHostApi(
          onExecute: (_) async => throw Exception('Pigeon bridge failure'),
        );
        final dio = createTestDio(throwingApi);

        await expectLater(
          dio.get<dynamic>('https://example.com/bridge-error'),
          throwsA(
            isA<DioException>()
                .having((e) => e.type, 'type', DioExceptionType.unknown)
                .having((e) => e.message, 'message', contains('Pigeon bridge failure')),
          ),
        );

        final cancelToken = CancelToken();
        final cancelCompleter = Completer<TurboHttpResponse>();
        final cancelThrowingApi = FakeTurboFetchHostApi(
          onExecute: (_) async {
            scheduleMicrotask(() => cancelToken.cancel('User aborted'));
            await cancelCompleter.future;
            throw Exception('Pigeon canceled error');
          },
          onCancel: (_) {
            if (!cancelCompleter.isCompleted) {
              cancelCompleter.completeError(Exception('Pigeon canceled error'));
            }
          },
        );
        final cancelDio = createTestDio(cancelThrowingApi);

        await expectLater(
          cancelDio.get<dynamic>(
            'https://example.com/cancel-bridge-error',
            cancelToken: cancelToken,
          ),
          throwsA(
            isA<DioException>().having(
              (e) => e.type,
              'type',
              DioExceptionType.cancel,
            ),
          ),
        );
      });
    });

    group('Timeline tracing', () {
      List<TurboTimelineEvent> captureEvents() {
        final events = <TurboTimelineEvent>[];
        debugTurboTimelineObserver = events.add;
        addTearDown(() => debugTurboTimelineObserver = null);
        return events;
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

      test('records TurboFetch.nativeFetch start/finish pair without leaking sensitive data', () async {
        final events = captureEvents();
        const secretUrlToken = 'secret-query-token-123';
        const secretHeader = 'Bearer super-secret-auth-token';
        const secretReqBody = 'sensitive-request-payload';
        const secretResBody = 'sensitive-response-payload';

        final fakeApi = FakeTurboFetchHostApi(
          onExecute: (_) async => TurboHttpResponse(
            statusCode: 201,
            headers: <String?, Object?>{
              'set-cookie': <String>['session=top-secret-cookie'],
            },
            body: Uint8List.fromList(utf8.encode(secretResBody)),
          ),
        );
        final adapter = TurboHttpAdapter(hostApi: fakeApi);

        await adapter.fetch(
          RequestOptions(
            path: 'https://example.com/private?token=$secretUrlToken',
            method: 'POST',
            headers: <String, Object?>{'Authorization': secretHeader},
          ),
          Stream<Uint8List>.value(
            Uint8List.fromList(utf8.encode(secretReqBody)),
          ),
          null,
        );

        final nativeStarts = events
            .where((e) => e.name == 'TurboFetch.nativeFetch' && e.phase == 'start')
            .toList();
        final nativeFinishes = events
            .where((e) => e.name == 'TurboFetch.nativeFetch' && e.phase == 'finish')
            .toList();
        expect(nativeStarts, hasLength(1));
        expect(nativeFinishes, hasLength(1));
        expect(nativeStarts.single.arguments?['method'], 'POST');
        expect(nativeFinishes.single.arguments?['statusCode'], 201);
        expect(
          nativeFinishes.single.arguments?['bytes'],
          utf8.encode(secretResBody).length,
        );
        expectNoSensitiveData(events, <String>[
          secretUrlToken,
          secretHeader,
          secretReqBody,
          secretResBody,
          'top-secret-cookie',
          'example.com',
        ]);
      });

      test('always finishes TurboFetch.nativeFetch on native error, host exception, and cancellation', () async {
        // 1. Native errorCode response
        var events = captureEvents();
        final errorAdapter = TurboHttpAdapter(
          hostApi: FakeTurboFetchHostApi(
            onExecute: (_) async => TurboHttpResponse(
              errorCode: 'receiveTimeout',
              errorMessage: 'Timed out',
            ),
          ),
        );
        await expectLater(
          errorAdapter.fetch(
            RequestOptions(path: 'https://example.com/timeout?secret=abc'),
            null,
            null,
          ),
          throwsA(isA<DioException>()),
        );
        expect(
          events.where((e) => e.name == 'TurboFetch.nativeFetch' && e.phase == 'start'),
          hasLength(1),
        );
        expect(
          events.where((e) => e.name == 'TurboFetch.nativeFetch' && e.phase == 'finish'),
          hasLength(1),
        );
        expectNoSensitiveData(events, <String>['secret=abc', 'example.com']);

        // 2. Unexpected hostApi exception
        events = captureEvents();
        final throwingAdapter = TurboHttpAdapter(
          hostApi: FakeTurboFetchHostApi(
            onExecute: (_) async => throw Exception('Bridge failure'),
          ),
        );
        await expectLater(
          throwingAdapter.fetch(
            RequestOptions(path: 'https://example.com/error?secret=def'),
            null,
            null,
          ),
          throwsA(isA<DioException>()),
        );
        expect(
          events.where((e) => e.name == 'TurboFetch.nativeFetch' && e.phase == 'start'),
          hasLength(1),
        );
        expect(
          events.where((e) => e.name == 'TurboFetch.nativeFetch' && e.phase == 'finish'),
          hasLength(1),
        );
        expectNoSensitiveData(events, <String>['secret=def', 'example.com']);

        // 3. Cancellation while in-flight
        events = captureEvents();
        final cancelCompleter = Completer<void>();
        final executeCompleter = Completer<TurboHttpResponse>();
        final cancelAdapter = TurboHttpAdapter(
          hostApi: FakeTurboFetchHostApi(
            onExecute: (_) {
              scheduleMicrotask(cancelCompleter.complete);
              return executeCompleter.future;
            },
            onCancel: (_) {
              if (!executeCompleter.isCompleted) {
                executeCompleter.complete(
                  TurboHttpResponse(
                    errorCode: 'cancel',
                    errorMessage: 'Cancelled',
                  ),
                );
              }
            },
          ),
        );
        await expectLater(
          cancelAdapter.fetch(
            RequestOptions(path: 'https://example.com/cancel?secret=ghi'),
            null,
            cancelCompleter.future,
          ),
          throwsA(
            isA<DioException>().having(
              (e) => e.type,
              'type',
              DioExceptionType.cancel,
            ),
          ),
        );
        expect(
          events.where((e) => e.name == 'TurboFetch.nativeFetch' && e.phase == 'start'),
          hasLength(1),
        );
        expect(
          events.where((e) => e.name == 'TurboFetch.nativeFetch' && e.phase == 'finish'),
          hasLength(1),
        );
        expectNoSensitiveData(events, <String>['secret=ghi', 'example.com']);
      });
    });
  });
}
