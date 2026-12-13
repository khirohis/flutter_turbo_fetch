#if os(iOS)
  import Flutter
#elseif os(macOS)
  import FlutterMacOS
#endif
import Foundation
import XCTest

@testable import flutter_turbo_fetch

final class TurboHttpExecutorTest: XCTestCase {
  private struct MockProtocolSessionFactory: TurboURLSessionFactory {
    func configure(_ configuration: URLSessionConfiguration) {
      configuration.protocolClasses = [MockURLProtocol.self]
    }
  }

  private var createdSessionManagers: [TurboSessionManager] = []

  override func setUp() {
    super.setUp()
    MockURLProtocol.setHandler(nil)
    TurboSessionManager.resetSharedForTesting()
  }

  override func tearDown() {
    MockURLProtocol.setHandler(nil)
    for manager in createdSessionManagers {
      manager.resetForTesting()
    }
    createdSessionManagers.removeAll()
    TurboSessionManager.resetSharedForTesting()
    super.tearDown()
  }

  private func createRequest(
    requestId: String = "test-req",
    url: String = "https://example.com/api",
    method: String = "GET",
    headers: [String?: String?] = [:],
    body: Data? = nil,
    connectTimeoutMs: Int64? = 5000,
    receiveTimeoutMs: Int64? = 5000,
    sendTimeoutMs: Int64? = 5000,
    maxResponseBytes: Int64? = nil
  ) -> TurboHttpRequest {
    return TurboHttpRequest(
      requestId: requestId,
      url: url,
      method: method,
      headers: headers,
      body: body.map { FlutterStandardTypedData(bytes: $0) },
      connectTimeoutMs: connectTimeoutMs,
      receiveTimeoutMs: receiveTimeoutMs,
      sendTimeoutMs: sendTimeoutMs,
      followRedirects: true,
      allowBadCertificates: false,
      maxResponseBytes: maxResponseBytes
    )
  }

  private func createMockedExecutor(
    timerScheduler: TurboTimerScheduler = DispatchTurboTimerScheduler.shared,
    handler: @escaping (URLRequest) throws -> (URLResponse, Data?)
  ) -> TurboHttpExecutor {
    MockURLProtocol.setHandler(handler)
    let sessionManager = TurboSessionManager(timerScheduler: timerScheduler)
    try! sessionManager.setSessionFactory(MockProtocolSessionFactory())
    createdSessionManagers.append(sessionManager)
    return TurboHttpExecutor(sessionManager: sessionManager)
  }

  private func executeSync(
    executor: TurboHttpExecutor,
    request: TurboHttpRequest
  ) -> TurboHttpResponse {
    let exp = expectation(description: "TurboHttpExecutor.execute completion")
    var capturedResponse: TurboHttpResponse?
    var callCount = 0
    executor.execute(request: request) { response in
      callCount += 1
      capturedResponse = response
      exp.fulfill()
    }
    wait(for: [exp], timeout: 5.0)
    XCTAssertEqual(1, callCount, "Callback must be invoked exactly once")
    XCTAssertEqual(0, executor.activeTaskCount, "activeTasks must be empty after execution")
    XCTAssertFalse(executor.hasActiveTask(requestId: request.requestId), "activeTasks must not retain finished request")
    return capturedResponse!
  }

  func testClassifyError_classifiesCanceledRequest() {
    let cancelError = NSError(domain: NSURLErrorDomain, code: NSURLErrorCancelled)
    let (code, _) = TurboUrlSessionHelpers.classifyError(
      cancelError,
      task: nil,
      context: nil,
      request: createRequest()
    )
    XCTAssertEqual("cancel", code)
  }

  func testClassifyError_classifiesTimeoutsCorrectly() {
    let nsTimedOut = NSError(domain: NSURLErrorDomain, code: NSURLErrorTimedOut)

    // 1. Explicit phase timer fired in TurboTaskContextSnapshot takes precedence and reports ms
    let connectSnapshot = TurboTaskContextSnapshot(
      followRedirects: true,
      allowBadCertificates: false,
      hasRequestBody: false,
      isBodySendCompleted: true,
      timedOutErrorCode: "connectionTimeout",
      timedOutTimeoutMs: 1_500
    )
    let connectResult = TurboUrlSessionHelpers.classifyError(
      NSError(domain: NSURLErrorDomain, code: NSURLErrorCancelled),
      task: nil,
      context: connectSnapshot,
      request: createRequest()
    )
    XCTAssertEqual("connectionTimeout", connectResult.code)
    XCTAssertTrue(connectResult.message.contains("1500"))

    // 2. OS NSURLErrorTimedOut with 0 bytes sent/received and connectTimeoutMs > 0 -> connectionTimeout
    XCTAssertEqual(
      "connectionTimeout",
      TurboUrlSessionHelpers.classifyError(
        nsTimedOut,
        task: nil,
        context: nil,
        request: createRequest(connectTimeoutMs: 3000)
      ).code
    )

    // 2b. Non-positive connectTimeoutMs (0 or negative) must NOT classify as connectionTimeout
    XCTAssertEqual(
      "receiveTimeout",
      TurboUrlSessionHelpers.classifyError(
        nsTimedOut,
        task: nil,
        context: nil,
        request: createRequest(connectTimeoutMs: 0, receiveTimeoutMs: 5000, sendTimeoutMs: nil)
      ).code
    )

    // 3. OS NSURLErrorTimedOut while body send is incomplete and sendTimeoutMs > 0 -> sendTimeout
    let sendingSnapshot = TurboTaskContextSnapshot(
      followRedirects: true,
      allowBadCertificates: false,
      hasRequestBody: true,
      isBodySendCompleted: false,
      timedOutErrorCode: nil,
      timedOutTimeoutMs: nil
    )
    XCTAssertEqual(
      "sendTimeout",
      TurboUrlSessionHelpers.classifyError(
        nsTimedOut,
        task: nil,
        context: sendingSnapshot,
        request: createRequest(connectTimeoutMs: nil, sendTimeoutMs: 3000)
      ).code
    )

    // 3b. Non-positive sendTimeoutMs must NOT classify as sendTimeout
    XCTAssertEqual(
      "receiveTimeout",
      TurboUrlSessionHelpers.classifyError(
        nsTimedOut,
        task: nil,
        context: sendingSnapshot,
        request: createRequest(connectTimeoutMs: nil, sendTimeoutMs: 0)
      ).code
    )

    // 4. OS NSURLErrorTimedOut after body send completed -> receiveTimeout
    let completedSendSnapshot = TurboTaskContextSnapshot(
      followRedirects: true,
      allowBadCertificates: false,
      hasRequestBody: true,
      isBodySendCompleted: true,
      timedOutErrorCode: nil,
      timedOutTimeoutMs: nil
    )
    XCTAssertEqual(
      "receiveTimeout",
      TurboUrlSessionHelpers.classifyError(
        nsTimedOut,
        task: nil,
        context: completedSendSnapshot,
        request: createRequest(connectTimeoutMs: nil, sendTimeoutMs: 3000)
      ).code
    )
  }

  func testClassifyError_classifiesCertificateAndConnectionErrors() {
    let req = createRequest()

    let certErrorCodes = [
      NSURLErrorServerCertificateHasBadDate,
      NSURLErrorServerCertificateUntrusted,
      NSURLErrorServerCertificateHasUnknownRoot,
      NSURLErrorServerCertificateNotYetValid,
      NSURLErrorClientCertificateRejected,
      NSURLErrorClientCertificateRequired,
      NSURLErrorSecureConnectionFailed,
    ]
    for errCode in certErrorCodes {
      let err = NSError(domain: NSURLErrorDomain, code: errCode)
      XCTAssertEqual(
        "badCertificate",
        TurboUrlSessionHelpers.classifyError(err, task: nil, context: nil, request: req).code
      )
    }

    let connectionErrorCodes = [
      NSURLErrorNotConnectedToInternet,
      NSURLErrorCannotFindHost,
      NSURLErrorCannotConnectToHost,
      NSURLErrorNetworkConnectionLost,
      NSURLErrorDNSLookupFailed,
      NSURLErrorHTTPTooManyRedirects,
      NSURLErrorResourceUnavailable,
      NSURLErrorRedirectToNonExistentLocation,
      NSURLErrorInternationalRoamingOff,
      NSURLErrorCallIsActive,
      NSURLErrorDataNotAllowed,
      NSURLErrorBadURL,
      NSURLErrorUnsupportedURL,
    ]
    for errCode in connectionErrorCodes {
      let err = NSError(domain: NSURLErrorDomain, code: errCode)
      XCTAssertEqual(
        "connectionError",
        TurboUrlSessionHelpers.classifyError(err, task: nil, context: nil, request: req).code
      )
    }

    let unknownUrlError = NSError(domain: NSURLErrorDomain, code: NSURLErrorCannotDecodeRawData)
    XCTAssertEqual(
      "unknown",
      TurboUrlSessionHelpers.classifyError(unknownUrlError, task: nil, context: nil, request: req).code
    )

    let customDomainError = NSError(domain: "CustomDomain", code: 999)
    XCTAssertEqual(
      "unknown",
      TurboUrlSessionHelpers.classifyError(customDomainError, task: nil, context: nil, request: req).code
    )
  }

  func testBuildUrlRequest_validatesHttpMethodUrlAndHeadersStrictly() throws {
    // Blank / malformed HTTP methods are rejected
    for invalidMethod in ["", "   ", "GET\r\n", "G E T", "POST/1", "PUT;evil"] {
      XCTAssertThrowsError(
        try TurboUrlSessionHelpers.buildUrlRequest(from: createRequest(method: invalidMethod)),
        "Expected invalid HTTP method '\(invalidMethod)' to be rejected"
      )
    }

    // Method with leading/trailing whitespace is trimmed and uppercased
    let built = try TurboUrlSessionHelpers.buildUrlRequest(from: createRequest(method: " post "))
    XCTAssertEqual("POST", built.normalizedMethod)
    XCTAssertEqual("POST", built.urlRequest.httpMethod)

    // URL containing control characters is rejected
    XCTAssertThrowsError(
      try TurboUrlSessionHelpers.buildUrlRequest(
        from: createRequest(url: "https://example.com/path\u{0007}bad")
      )
    )

    // Header names with RFC 9110 delimiter characters or spaces are rejected
    for badName in [
      "X-Bad(Header)",
      "X-Bad/Header",
      "X-Bad,Header",
      "X-Bad=Header",
      "X-Bad:Header",
      "X-Bad Header",
    ] {
      XCTAssertThrowsError(
        try TurboUrlSessionHelpers.buildUrlRequest(
          from: createRequest(headers: [badName: "value"])
        ),
        "Expected invalid RFC 9110 header name '\(badName)' to be rejected"
      )
    }

    // Valid RFC 9110 tchar header names are accepted
    let validTokenHeader = try TurboUrlSessionHelpers.buildUrlRequest(
      from: createRequest(headers: ["X-Custom_Header.1": "ok"])
    )
    XCTAssertEqual("ok", validTokenHeader.urlRequest.value(forHTTPHeaderField: "X-Custom_Header.1"))

    // Header values with forbidden control characters (other than HTAB) are rejected
    for badValue in ["val\0null", "val\u{0007}bell", "val\u{001F}us", "val\u{007F}del"] {
      XCTAssertThrowsError(
        try TurboUrlSessionHelpers.buildUrlRequest(
          from: createRequest(headers: ["X-Test": badValue])
        ),
        "Expected control character in header value to be rejected"
      )
    }

    // Header value containing horizontal tab (HTAB) is permitted by RFC 9110
    let tabBuilt = try TurboUrlSessionHelpers.buildUrlRequest(
      from: createRequest(headers: ["X-Tab": "a\tb"])
    )
    XCTAssertEqual("a\tb", tabBuilt.urlRequest.value(forHTTPHeaderField: "X-Tab"))
  }

  func testBuildUrlRequest_timeoutIntervalNeverShortensBelowOsDefault() throws {
    // connectTimeoutMs only (receiveTimeoutMs == nil) must NOT shorten timeoutInterval to 1.0s
    let connectOnly = try TurboUrlSessionHelpers.buildUrlRequest(
      from: createRequest(connectTimeoutMs: 1_000, receiveTimeoutMs: nil, sendTimeoutMs: nil)
    )
    XCTAssertEqual(60.0, connectOnly.urlRequest.timeoutInterval, accuracy: 0.001)

    // All timeouts <= 60s retain OS default 60.0s so phase timers remain authoritative
    let subMinute = try TurboUrlSessionHelpers.buildUrlRequest(
      from: createRequest(connectTimeoutMs: 1_000, receiveTimeoutMs: 3_000, sendTimeoutMs: 2_000)
    )
    XCTAssertEqual(60.0, subMinute.urlRequest.timeoutInterval, accuracy: 0.001)

    // Timeout > 60s extends timeoutInterval so OS does not abort early
    let longReceive = try TurboUrlSessionHelpers.buildUrlRequest(
      from: createRequest(connectTimeoutMs: 5_000, receiveTimeoutMs: 120_000, sendTimeoutMs: nil)
    )
    XCTAssertEqual(120.0, longReceive.urlRequest.timeoutInterval, accuracy: 0.001)

    // Nil / non-positive timeouts keep OS default 60.0s
    let nonPositive = try TurboUrlSessionHelpers.buildUrlRequest(
      from: createRequest(connectTimeoutMs: 0, receiveTimeoutMs: -1, sendTimeoutMs: nil)
    )
    XCTAssertEqual(60.0, nonPositive.urlRequest.timeoutInterval, accuracy: 0.001)
  }

  func testBuildUrlRequest_fastPathMethodsAndUrlEdgeCases() throws {
    // Common HTTP methods hit fast path and normalize cleanly
    for method in ["GET", "POST", "PUT", "DELETE", "PATCH", "HEAD", "OPTIONS"] {
      let built = try TurboUrlSessionHelpers.buildUrlRequest(from: createRequest(method: method))
      XCTAssertEqual(method, built.normalizedMethod)
      XCTAssertEqual(method, built.urlRequest.httpMethod)
    }

    // Custom RFC token method with surrounding ASCII spaces
    let customBuilt = try TurboUrlSessionHelpers.buildUrlRequest(
      from: createRequest(method: " propfind ")
    )
    XCTAssertEqual("PROPFIND", customBuilt.normalizedMethod)

    // Uppercase HTTP/HTTPS scheme and IPv6 host with port and query
    let upperScheme = try TurboUrlSessionHelpers.buildUrlRequest(
      from: createRequest(url: "HTTPS://example.com/resource")
    )
    XCTAssertEqual("HTTPS://example.com/resource", upperScheme.urlRequest.url?.absoluteString)

    let ipv6 = try TurboUrlSessionHelpers.buildUrlRequest(
      from: createRequest(url: "https://[::1]:8443/api?a=1&b=2")
    )
    XCTAssertEqual("/api", ipv6.urlRequest.url?.path)

    // Missing host with path must still be rejected
    XCTAssertThrowsError(
      try TurboUrlSessionHelpers.buildUrlRequest(from: createRequest(url: "https:///only-path"))
    )
  }

  func testBuildUrlRequest_rejectsInvalidPortsAndUnencodedWhitespaceUrls() throws {
    for invalidUrl in [
      "https://example.com:99999/test",
      "https://example.com:0/test",
      "https://example.com:abc/test",
      "https://example.com:/test",
      "https://exa mple.com/test",
      "https://example.com/path with space",
      "https://example.com/test?q=a b",
    ] {
      XCTAssertThrowsError(
        try TurboUrlSessionHelpers.buildUrlRequest(from: createRequest(url: invalidUrl)),
        "Expected invalid URL '\(invalidUrl)' to be rejected"
      )
    }

    // Valid ports, userinfo, IPv6, and percent-encoded paths are accepted
    for validUrl in [
      "https://example.com:443/path%20encoded",
      "https://[::1]:65535/ok",
      "https://user:pass@example.com:8080/ok?q=a%20b",
    ] {
      XCTAssertNoThrow(
        try TurboUrlSessionHelpers.buildUrlRequest(from: createRequest(url: validUrl)),
        "Expected valid URL '\(validUrl)' to be accepted"
      )
    }
  }

  func testBuildResponse_normalizesLowercaseAndMixedCaseHeadersAndReasonPhrases() {
    let url = URL(string: "https://example.com/items")!
    let httpResponse = HTTPURLResponse(
      url: url,
      statusCode: 201,
      httpVersion: "HTTP/2.0",
      headerFields: [
        "content-type": "application/json",
        "x-request-id": "req-42",
        "X-Custom-Header": "MixedValue",
        "Cache-Control": "no-store",
      ]
    )!

    let response = TurboUrlSessionHelpers.buildResponse(
      httpResponse: httpResponse,
      data: Data("{\"ok\":true}".utf8),
      requestMethod: "POST",
      maxResponseBytes: nil
    )

    XCTAssertNil(response.errorCode)
    XCTAssertEqual(201, response.statusCode)
    XCTAssertEqual("Created", response.statusMessage)
    XCTAssertEqual(["application/json"], response.headers?["content-type"] as? [String])
    XCTAssertEqual(["req-42"], response.headers?["x-request-id"] as? [String])
    XCTAssertEqual(["MixedValue"], response.headers?["x-custom-header"] as? [String])
    XCTAssertEqual(["no-store"], response.headers?["cache-control"] as? [String])

    // Common status codes return standard English reason phrases; uncommon codes fall back safely
    for (code, expectedPhrase) in [(200, "OK"), (204, "No Content"), (404, "Not Found"), (500, "Internal Server Error")] {
      let res = HTTPURLResponse(url: url, statusCode: code, httpVersion: "HTTP/2.0", headerFields: nil)!
      let built = TurboUrlSessionHelpers.buildResponse(
        httpResponse: res,
        data: nil,
        requestMethod: "GET",
        maxResponseBytes: nil
      )
      XCTAssertEqual(expectedPhrase, built.statusMessage)
    }

    let uncommonRes = HTTPURLResponse(url: url, statusCode: 418, httpVersion: "HTTP/2.0", headerFields: nil)!
    let uncommonBuilt = TurboUrlSessionHelpers.buildResponse(
      httpResponse: uncommonRes,
      data: nil,
      requestMethod: "GET",
      maxResponseBytes: nil
    )
    XCTAssertFalse((uncommonBuilt.statusMessage ?? "").isEmpty)
  }

  func testExecute_invalidUrl_returnsConnectionError() {
    let executor = TurboHttpExecutor()
    defer { executor.shutdown() }

    // Malformed URL
    let malformedResponse = executeSync(
      executor: executor,
      request: createRequest(url: "http://[::1")
    )
    XCTAssertEqual("connectionError", malformedResponse.errorCode)
    XCTAssertNotNil(malformedResponse.errorMessage)

    // Unsupported scheme
    let ftpResponse = executeSync(
      executor: executor,
      request: createRequest(url: "ftp://example.com/file")
    )
    XCTAssertEqual("connectionError", ftpResponse.errorCode)

    // Missing host
    let emptyHostResponse = executeSync(
      executor: executor,
      request: createRequest(url: "https://")
    )
    XCTAssertEqual("connectionError", emptyHostResponse.errorCode)
    XCTAssertFalse(
      TurboSessionManager.shared.isInitialized,
      "Pre-validation URL failures must not lazily initialize the shared URLSession"
    )
  }

  func testExecute_invalidHeaderCharacters_returnsConnectionErrorSafelyWithoutCrash() {
    let executor = TurboHttpExecutor()
    defer { executor.shutdown() }

    let crlfHeaders: [String?: String?] = [
      "X-Invalid\r\nHeader": "value\r\ninjection"
    ]
    let crlfResponse = executeSync(
      executor: executor,
      request: createRequest(headers: crlfHeaders)
    )
    XCTAssertEqual("connectionError", crlfResponse.errorCode)

    let emptyKeyHeaders: [String?: String?] = [
      "   ": "value"
    ]
    let emptyKeyResponse = executeSync(
      executor: executor,
      request: createRequest(headers: emptyKeyHeaders)
    )
    XCTAssertEqual("connectionError", emptyKeyResponse.errorCode)
    XCTAssertFalse(
      TurboSessionManager.shared.isInitialized,
      "Pre-validation header failures must not lazily initialize the shared URLSession"
    )
  }

  func testCancel_cancelsInFlightRequest() {
    let requestStarted = expectation(description: "Request started in URLProtocol")
    let allowFinish = XCTestExpectation(description: "Allow URLProtocol to finish")
    let resultReceived = expectation(description: "Cancel result received")

    let executor = createMockedExecutor { request in
      requestStarted.fulfill()
      _ = XCTWaiter.wait(for: [allowFinish], timeout: 5.0)
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      return (response, Data("ok".utf8))
    }
    defer { executor.shutdown() }
    defer { allowFinish.fulfill() }

    var capturedResponse: TurboHttpResponse?
    var callCount = 0
    executor.execute(request: createRequest(requestId: "cancel-target")) { response in
      callCount += 1
      capturedResponse = response
      resultReceived.fulfill()
    }

    wait(for: [requestStarted], timeout: 5.0)
    executor.cancel(requestId: "cancel-target")

    wait(for: [resultReceived], timeout: 5.0)
    XCTAssertEqual("cancel", capturedResponse?.errorCode)
    XCTAssertEqual(1, callCount, "Callback must be invoked exactly once on cancel")
    XCTAssertEqual(0, executor.activeTaskCount, "activeTasks must be cleared after cancellation")
    XCTAssertFalse(executor.hasActiveTask(requestId: "cancel-target"))
  }

  func testCancel_immediatelyAfterExecute_cancelsSafelyAndInvokesCallbackExactlyOnce() {
    let allowFinish = XCTestExpectation(description: "Allow URLProtocol to finish")
    let resultReceived = expectation(description: "Immediate cancel result received")

    let executor = createMockedExecutor { request in
      _ = XCTWaiter.wait(for: [allowFinish], timeout: 5.0)
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      return (response, Data("ok".utf8))
    }
    defer { executor.shutdown() }
    defer { allowFinish.fulfill() }

    var capturedResponse: TurboHttpResponse?
    var callCount = 0

    executor.execute(request: createRequest(requestId: "race-cancel")) { response in
      callCount += 1
      capturedResponse = response
      resultReceived.fulfill()
    }

    // Cancel immediately right after execute (testing race before/during request dispatch)
    executor.cancel(requestId: "race-cancel")

    wait(for: [resultReceived], timeout: 5.0)
    XCTAssertEqual("cancel", capturedResponse?.errorCode)
    XCTAssertEqual(1, callCount, "Callback must be invoked exactly once under immediate cancellation")
    XCTAssertEqual(0, executor.activeTaskCount)
    XCTAssertFalse(executor.hasActiveTask(requestId: "race-cancel"))
  }

  func testShutdown_cancelsInFlightRequestsAndCleansUpActiveTasks() {
    let requestStarted = expectation(description: "Request started in URLProtocol")
    let allowFinish = XCTestExpectation(description: "Allow URLProtocol to finish")
    let resultReceived = expectation(description: "Shutdown cancel result received")

    let executor = createMockedExecutor { request in
      requestStarted.fulfill()
      _ = XCTWaiter.wait(for: [allowFinish], timeout: 5.0)
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      return (response, Data("ok".utf8))
    }
    defer { allowFinish.fulfill() }

    var capturedResponse: TurboHttpResponse?
    var callCount = 0

    executor.execute(request: createRequest(requestId: "shutdown-target")) { response in
      callCount += 1
      capturedResponse = response
      resultReceived.fulfill()
    }

    wait(for: [requestStarted], timeout: 5.0)
    // Shutdown cancels all active tasks and cleans up state
    executor.shutdown()

    wait(for: [resultReceived], timeout: 5.0)
    XCTAssertEqual("cancel", capturedResponse?.errorCode)
    XCTAssertEqual(1, callCount, "Callback must be invoked exactly once on shutdown cancellation")
    XCTAssertEqual(0, executor.activeTaskCount)
    XCTAssertFalse(executor.hasActiveTask(requestId: "shutdown-target"))
  }

  func testExecute_maxResponseBytesNil_returnsFullBodyAndHeaders() {
    let expectedBytes = Data("turbo-fetch-payload".utf8)

    let executor = createMockedExecutor { request in
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 201,
        httpVersion: "HTTP/2.0",
        headerFields: ["X-Custom": "v1"]
      )!
      return (response, expectedBytes)
    }
    defer { executor.shutdown() }

    let response = executeSync(
      executor: executor,
      request: createRequest(maxResponseBytes: nil)
    )
    XCTAssertNil(response.errorCode)
    XCTAssertEqual(201, response.statusCode)
    XCTAssertEqual(expectedBytes, response.body?.data)
    XCTAssertEqual(["v1"], response.headers?["x-custom"] as? [String])
  }

  func testExecute_maxResponseBytesExceededByContentLength_returnsExceededError() {
    let payload = Data(repeating: 1, count: 100)

    let executor = createMockedExecutor { request in
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: ["Content-Length": "100"]
      )!
      return (response, payload)
    }
    defer { executor.shutdown() }

    let response = executeSync(
      executor: executor,
      request: createRequest(maxResponseBytes: 50)
    )
    XCTAssertEqual("maxResponseBytesExceeded", response.errorCode)
    XCTAssertNil(response.body)
  }

  func testExecute_maxResponseBytesExceededWhenContentLengthUnknown_returnsExceededError() {
    let payload = Data(repeating: 2, count: 64)

    let executor = createMockedExecutor { request in
      // No Content-Length header -> expectedContentLength is -1
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      return (response, payload)
    }
    defer { executor.shutdown() }

    let response = executeSync(
      executor: executor,
      request: createRequest(maxResponseBytes: 32)
    )
    XCTAssertEqual("maxResponseBytesExceeded", response.errorCode)
    XCTAssertNil(response.body)
  }

  func testExecute_maxResponseBytesExactBoundary_succeeds() {
    let payload = Data(repeating: 3, count: 32)

    let executor = createMockedExecutor { request in
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: ["Content-Length": "32"]
      )!
      return (response, payload)
    }
    defer { executor.shutdown() }

    let response = executeSync(
      executor: executor,
      request: createRequest(maxResponseBytes: 32)
    )
    XCTAssertNil(response.errorCode)
    XCTAssertEqual(payload, response.body?.data)
  }

  func testExecute_maxResponseBytesInt64Max_returnsFullBodyWithoutTruncation() {
    let payload = Data("full-body-at-int64-max-value".utf8)

    let executor = createMockedExecutor { request in
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      return (response, payload)
    }
    defer { executor.shutdown() }

    let response = executeSync(
      executor: executor,
      request: createRequest(maxResponseBytes: Int64.max)
    )
    XCTAssertNil(response.errorCode)
    XCTAssertEqual(payload, response.body?.data)
  }

  func testExecute_postWithRequestBody_transmitsPayloadCorrectly() {
    let requestPayload = Data("turbo-post-payload".utf8)
    var capturedPayload: Data?

    let executor = createMockedExecutor { request in
      XCTAssertEqual("POST", request.httpMethod)
      capturedPayload = MockURLProtocol.extractBodyData(from: request)

      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      return (response, Data("response-ok".utf8))
    }
    defer { executor.shutdown() }

    let response = executeSync(
      executor: executor,
      request: createRequest(method: "POST", body: requestPayload)
    )

    XCTAssertNil(response.errorCode)
    XCTAssertEqual(200, response.statusCode)
    XCTAssertEqual(requestPayload, capturedPayload)
  }

  func testExecute_postWithNullBody_fallsBackSafely() {
    var capturedBodyLength: Int?

    let executor = createMockedExecutor { request in
      XCTAssertEqual("POST", request.httpMethod)
      let bodyData = MockURLProtocol.extractBodyData(from: request)
      capturedBodyLength = bodyData?.count ?? 0

      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 204,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      return (response, nil)
    }
    defer { executor.shutdown() }

    let response = executeSync(
      executor: executor,
      request: createRequest(method: "POST", body: nil)
    )

    XCTAssertNil(response.errorCode)
    XCTAssertEqual(204, response.statusCode)
    XCTAssertEqual(0, capturedBodyLength)
    XCTAssertEqual(Data(), response.body?.data)
  }

  func testExecute_emptyResponseBody_returnsEmptyByteArraySafely() {
    let executor = createMockedExecutor { request in
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      return (response, Data())
    }
    defer { executor.shutdown() }

    let response = executeSync(executor: executor, request: createRequest())
    XCTAssertNil(response.errorCode)
    XCTAssertEqual(200, response.statusCode)
    XCTAssertEqual(Data(), response.body?.data)
  }

  func testExecute_headRequestWithLargeContentLength_doesNotFailMaxResponseBytes() {
    let executor = createMockedExecutor { request in
      XCTAssertEqual("HEAD", request.httpMethod)
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: ["Content-Length": "10485760"]
      )!
      return (response, nil)
    }
    defer { executor.shutdown() }

    let response = executeSync(
      executor: executor,
      request: createRequest(method: "HEAD", maxResponseBytes: 50)
    )
    XCTAssertNil(response.errorCode)
    XCTAssertEqual(200, response.statusCode)
    XCTAssertEqual(Data(), response.body?.data)
  }

  func testExecute_negativeMaxResponseBytes_clampedToZero() {
    let emptyExecutor = createMockedExecutor { request in
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      return (response, Data())
    }
    defer { emptyExecutor.shutdown() }

    let emptyResponse = executeSync(
      executor: emptyExecutor,
      request: createRequest(maxResponseBytes: -10)
    )
    XCTAssertNil(emptyResponse.errorCode)

    let nonEmptyExecutor = createMockedExecutor { request in
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      return (response, Data([0x01]))
    }
    defer { nonEmptyExecutor.shutdown() }

    let nonEmptyResponse = executeSync(
      executor: nonEmptyExecutor,
      request: createRequest(maxResponseBytes: -10)
    )
    XCTAssertEqual("maxResponseBytesExceeded", nonEmptyResponse.errorCode)
    XCTAssertTrue(nonEmptyResponse.errorMessage?.contains("(0 bytes") ?? false)
  }

  func testExecute_phaseTimeoutViaInjectedScheduler_cancelsTaskAndReturnsExpectedErrorCode() {
    let scheduler = FakeTurboTimerScheduler()
    let requestStarted = expectation(description: "Request started in URLProtocol")
    let allowFinish = XCTestExpectation(description: "Release mock handler")
    let resultReceived = expectation(description: "Timeout result received")

    let executor = createMockedExecutor(timerScheduler: scheduler) { request in
      requestStarted.fulfill()
      _ = XCTWaiter.wait(for: [allowFinish], timeout: 5.0)
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      return (response, Data("late".utf8))
    }
    defer { executor.shutdown() }
    defer { allowFinish.fulfill() }

    var capturedResponse: TurboHttpResponse?
    var callCount = 0
    executor.execute(
      request: createRequest(
        requestId: "timeout-e2e",
        connectTimeoutMs: 1_250,
        receiveTimeoutMs: 5_000,
        sendTimeoutMs: nil
      )
    ) { response in
      callCount += 1
      capturedResponse = response
      resultReceived.fulfill()
    }

    wait(for: [requestStarted], timeout: 5.0)
    XCTAssertTrue(scheduler.fireNext(delayMs: 1_250))

    wait(for: [resultReceived], timeout: 5.0)
    XCTAssertEqual(1, callCount)
    XCTAssertEqual("connectionTimeout", capturedResponse?.errorCode)
    XCTAssertTrue(capturedResponse?.errorMessage?.contains("1250") ?? false)
    XCTAssertEqual(0, executor.activeTaskCount)
    XCTAssertFalse(executor.hasActiveTask(requestId: "timeout-e2e"))

    // Receive timeout via injected scheduler
    let recvStarted = expectation(description: "Receive timeout request started")
    let allowRecvFinish = XCTestExpectation(description: "Release receive mock handler")
    let recvResultReceived = expectation(description: "Receive timeout result received")
    MockURLProtocol.setHandler { request in
      recvStarted.fulfill()
      _ = XCTWaiter.wait(for: [allowRecvFinish], timeout: 5.0)
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      return (response, Data("late".utf8))
    }
    defer { allowRecvFinish.fulfill() }

    var recvResponse: TurboHttpResponse?
    var recvCallCount = 0
    executor.execute(
      request: createRequest(
        requestId: "recv-timeout-e2e",
        connectTimeoutMs: nil,
        receiveTimeoutMs: 2_500,
        sendTimeoutMs: nil
      )
    ) { response in
      recvCallCount += 1
      recvResponse = response
      recvResultReceived.fulfill()
    }

    wait(for: [recvStarted], timeout: 5.0)
    XCTAssertTrue(scheduler.fireNext(delayMs: 2_500))

    wait(for: [recvResultReceived], timeout: 5.0)
    XCTAssertEqual(1, recvCallCount)
    XCTAssertEqual("receiveTimeout", recvResponse?.errorCode)
    XCTAssertTrue(recvResponse?.errorMessage?.contains("2500") ?? false)
    XCTAssertEqual(0, executor.activeTaskCount)
    XCTAssertFalse(executor.hasActiveTask(requestId: "recv-timeout-e2e"))
  }

  func testExecute_reusingRequestId_doesNotRemoveNewerActiveTaskOnOldCompletion() {
    let firstStarted = expectation(description: "First request started")
    let secondStarted = expectation(description: "Second request started")
    let allowFirst = XCTestExpectation(description: "Allow first request to complete")
    let allowSecond = XCTestExpectation(description: "Allow second request to complete")
    let firstCompleted = expectation(description: "First request completed")
    let secondCompleted = expectation(description: "Second request completed")

    let executor = createMockedExecutor { request in
      if request.url?.path == "/first" {
        firstStarted.fulfill()
        _ = XCTWaiter.wait(for: [allowFirst], timeout: 5.0)
        let response = HTTPURLResponse(
          url: request.url!,
          statusCode: 200,
          httpVersion: "HTTP/2.0",
          headerFields: nil
        )!
        return (response, Data("first".utf8))
      } else {
        secondStarted.fulfill()
        _ = XCTWaiter.wait(for: [allowSecond], timeout: 5.0)
        let response = HTTPURLResponse(
          url: request.url!,
          statusCode: 200,
          httpVersion: "HTTP/2.0",
          headerFields: nil
        )!
        return (response, Data("second".utf8))
      }
    }
    defer { executor.shutdown() }
    var releasedFirst = false
    var releasedSecond = false
    defer {
      if !releasedFirst {
        releasedFirst = true
        allowFirst.fulfill()
      }
      if !releasedSecond {
        releasedSecond = true
        allowSecond.fulfill()
      }
    }

    var firstResponse: TurboHttpResponse?
    executor.execute(
      request: createRequest(requestId: "shared-id", url: "https://example.com/first")
    ) { response in
      firstResponse = response
      firstCompleted.fulfill()
    }
    wait(for: [firstStarted], timeout: 5.0)

    var secondResponse: TurboHttpResponse?
    executor.execute(
      request: createRequest(requestId: "shared-id", url: "https://example.com/second")
    ) { response in
      secondResponse = response
      secondCompleted.fulfill()
    }
    wait(for: [secondStarted], timeout: 5.0)

    releasedFirst = true
    allowFirst.fulfill()
    wait(for: [firstCompleted], timeout: 5.0)
    XCTAssertEqual(Data("first".utf8), firstResponse?.body?.data)

    // The newer task registered under "shared-id" must remain tracked until it finishes itself
    XCTAssertTrue(executor.hasActiveTask(requestId: "shared-id"))
    XCTAssertEqual(1, executor.activeTaskCount)

    releasedSecond = true
    allowSecond.fulfill()
    wait(for: [secondCompleted], timeout: 5.0)
    XCTAssertEqual(Data("second".utf8), secondResponse?.body?.data)
    XCTAssertFalse(executor.hasActiveTask(requestId: "shared-id"))
    XCTAssertEqual(0, executor.activeTaskCount)
  }

  func testExecute_stillDeliversCallbackAfterExecutorDeallocation() {
    let requestStarted = expectation(description: "Request started")
    let allowFinish = XCTestExpectation(description: "Allow finish after deallocation")
    let resultReceived = expectation(description: "Callback delivered after deallocation")

    MockURLProtocol.setHandler { request in
      requestStarted.fulfill()
      _ = XCTWaiter.wait(for: [allowFinish], timeout: 5.0)
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      return (response, Data("still-delivered".utf8))
    }
    defer { allowFinish.fulfill() }

    weak var weakExecutor: TurboHttpExecutor?
    let sessionManager = TurboSessionManager()
    try! sessionManager.setSessionFactory(MockProtocolSessionFactory())
    defer { sessionManager.resetForTesting() }
    var capturedResponse: TurboHttpResponse?
    var callCount = 0

    autoreleasepool {
      let executor = TurboHttpExecutor(sessionManager: sessionManager)
      weakExecutor = executor
      executor.execute(request: createRequest(requestId: "dealloc-exec")) { response in
        callCount += 1
        capturedResponse = response
        resultReceived.fulfill()
      }
      wait(for: [requestStarted], timeout: 5.0)
    }

    XCTAssertNil(weakExecutor, "Executor should be deallocated while request is still in-flight")
    allowFinish.fulfill()

    wait(for: [resultReceived], timeout: 5.0)
    XCTAssertEqual(1, callCount)
    XCTAssertEqual(200, capturedResponse?.statusCode)
    XCTAssertEqual(Data("still-delivered".utf8), capturedResponse?.body?.data)
  }

  func testExecute_concurrentBurstCompletesAllRequestsSafely() {
    let requestCount = 24
    let executor = createMockedExecutor { request in
      let path = request.url?.path ?? ""
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: ["content-type": "text/plain", "x-path": path]
      )!
      return (response, Data(path.utf8))
    }
    defer { executor.shutdown() }

    let allCompleted = expectation(description: "All concurrent requests completed")
    allCompleted.expectedFulfillmentCount = requestCount

    let resultsLock = NSLock()
    var responsesById: [String: TurboHttpResponse] = [:]

    DispatchQueue.concurrentPerform(iterations: requestCount) { idx in
      let reqId = "burst-\(idx)"
      let url = "https://example.com/item/\(idx)"
      executor.execute(request: createRequest(requestId: reqId, url: url)) { response in
        resultsLock.lock()
        responsesById[reqId] = response
        resultsLock.unlock()
        allCompleted.fulfill()
      }
    }

    wait(for: [allCompleted], timeout: 10.0)
    XCTAssertEqual(requestCount, responsesById.count)
    XCTAssertEqual(0, executor.activeTaskCount)

    for idx in 0..<requestCount {
      let reqId = "burst-\(idx)"
      let expectedPath = "/item/\(idx)"
      let response = responsesById[reqId]
      XCTAssertNil(response?.errorCode)
      XCTAssertEqual(200, response?.statusCode)
      XCTAssertEqual(Data(expectedPath.utf8), response?.body?.data)
      XCTAssertEqual([expectedPath], response?.headers?["x-path"] as? [String])
    }
  }

  func testExecute_interleavedWithConcurrentShutdown_alwaysCompletesOnceWithNoLeak() {
    let requestCount = 24
    let executor = createMockedExecutor { request in
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      return (response, Data("ok".utf8))
    }
    defer { executor.shutdown() }

    let allCompleted = expectation(description: "All requests complete even under interleaved shutdowns")
    allCompleted.expectedFulfillmentCount = requestCount

    let countsLock = NSLock()
    var completionCounts: [String: Int] = [:]

    DispatchQueue.concurrentPerform(iterations: requestCount) { idx in
      let reqId = "shutdown-race-\(idx)"
      if idx % 6 == 3 {
        executor.shutdown()
      }
      executor.execute(
        request: createRequest(requestId: reqId, url: "https://example.com/race/\(idx)")
      ) { _ in
        countsLock.lock()
        completionCounts[reqId, default: 0] += 1
        countsLock.unlock()
        allCompleted.fulfill()
      }
    }

    wait(for: [allCompleted], timeout: 10.0)
    XCTAssertEqual(requestCount, completionCounts.count)
    for idx in 0..<requestCount {
      XCTAssertEqual(
        1,
        completionCounts["shutdown-race-\(idx)"],
        "Each request must invoke its callback exactly once under interleaved shutdown"
      )
    }
    XCTAssertEqual(0, executor.activeTaskCount)
  }

  func testShutdown_cancelsOnlyOwnActiveTasksWithoutInvalidatingSharedSessionOrOtherExecutor() throws {
    let firstStarted = expectation(description: "Executor A request started")
    let secondStarted = expectation(description: "Executor B request started")
    let allowFirst = XCTestExpectation(description: "Release Executor A mock handler")
    let allowSecond = XCTestExpectation(description: "Release Executor B mock handler")
    let firstCompleted = expectation(description: "Executor A request completed")
    let secondCompleted = expectation(description: "Executor B request completed")

    MockURLProtocol.setHandler { request in
      if request.url?.path == "/engine-a" {
        firstStarted.fulfill()
        _ = XCTWaiter.wait(for: [allowFirst], timeout: 5.0)
        let response = HTTPURLResponse(
          url: request.url!,
          statusCode: 200,
          httpVersion: "HTTP/2.0",
          headerFields: nil
        )!
        return (response, Data("a".utf8))
      } else if request.url?.path == "/engine-b" {
        secondStarted.fulfill()
        _ = XCTWaiter.wait(for: [allowSecond], timeout: 5.0)
        let response = HTTPURLResponse(
          url: request.url!,
          statusCode: 200,
          httpVersion: "HTTP/2.0",
          headerFields: nil
        )!
        return (response, Data("b".utf8))
      } else {
        let response = HTTPURLResponse(
          url: request.url!,
          statusCode: 200,
          httpVersion: "HTTP/2.0",
          headerFields: nil
        )!
        return (response, Data("c".utf8))
      }
    }
    var releasedFirst = false
    var releasedSecond = false
    defer {
      if !releasedFirst {
        releasedFirst = true
        allowFirst.fulfill()
      }
      if !releasedSecond {
        releasedSecond = true
        allowSecond.fulfill()
      }
    }

    let sharedManager = TurboSessionManager()
    try sharedManager.setSessionFactory(MockProtocolSessionFactory())
    createdSessionManagers.append(sharedManager)

    let executorA = TurboHttpExecutor(sessionManager: sharedManager)
    let executorB = TurboHttpExecutor(sessionManager: sharedManager)

    var responseA: TurboHttpResponse?
    var callCountA = 0
    executorA.execute(
      request: createRequest(requestId: "req-a", url: "https://example.com/engine-a")
    ) { response in
      callCountA += 1
      responseA = response
      firstCompleted.fulfill()
    }

    var responseB: TurboHttpResponse?
    var callCountB = 0
    executorB.execute(
      request: createRequest(requestId: "req-b", url: "https://example.com/engine-b")
    ) { response in
      callCountB += 1
      responseB = response
      secondCompleted.fulfill()
    }

    wait(for: [firstStarted, secondStarted], timeout: 5.0)
    let sessionBeforeShutdown = try sharedManager.acquireSession()

    // Shutting down executorA must cancel only executorA's tasks without invalidating the shared session
    executorA.shutdown()
    wait(for: [firstCompleted], timeout: 5.0)

    XCTAssertEqual(1, callCountA)
    XCTAssertEqual("cancel", responseA?.errorCode)
    XCTAssertEqual(0, executorA.activeTaskCount)
    XCTAssertTrue(sharedManager.isInitialized)
    XCTAssertEqual(1, executorB.activeTaskCount, "Other executor's active tasks must remain untouched")

    // Executor B completes normally on the still-alive shared URLSession
    releasedSecond = true
    allowSecond.fulfill()
    wait(for: [secondCompleted], timeout: 5.0)
    XCTAssertEqual(1, callCountB)
    XCTAssertNil(responseB?.errorCode)
    XCTAssertEqual(Data("b".utf8), responseB?.body?.data)
    XCTAssertEqual(0, executorB.activeTaskCount)

    // A new executor (simulating re-attached engine) continues using the exact same URLSession
    let executorC = TurboHttpExecutor(sessionManager: sharedManager)
    let responseC = executeSync(
      executor: executorC,
      request: createRequest(requestId: "req-c", url: "https://example.com/engine-c")
    )
    XCTAssertNil(responseC.errorCode)
    XCTAssertEqual(Data("c".utf8), responseC.body?.data)
    let sessionAfterShutdown = try sharedManager.acquireSession()
    XCTAssertTrue(sessionBeforeShutdown === sessionAfterShutdown)
  }

  func testExecute_whenSessionFactoryConfigureThrows_returnsUnknownErrorWithoutLeakingActiveTasks() throws {
    enum CustomConfigError: Error, LocalizedError {
      case invalidCertificate

      var errorDescription: String? {
        return "Failed to load pinned certificate"
      }
    }

    struct FailingConfigFactory: TurboURLSessionFactory {
      func configure(_ configuration: URLSessionConfiguration) throws {
        throw CustomConfigError.invalidCertificate
      }
    }

    let manager = TurboSessionManager()
    try manager.setSessionFactory(FailingConfigFactory())
    createdSessionManagers.append(manager)

    let executor = TurboHttpExecutor(sessionManager: manager)
    let response = executeSync(
      executor: executor,
      request: createRequest(requestId: "factory-fail-req")
    )

    XCTAssertEqual("unknown", response.errorCode)
    XCTAssertTrue(response.errorMessage?.contains("Failed to load pinned certificate") ?? false)
    XCTAssertFalse(manager.isInitialized, "Failed session creation must leave manager uninitialized")
    XCTAssertEqual(0, executor.activeTaskCount)
  }
}

internal final class MockURLProtocol: URLProtocol {
  private static let handlerLock = NSLock()
  private static var _requestHandler: ((URLRequest) throws -> (URLResponse, Data?))?

  static func setHandler(_ handler: ((URLRequest) throws -> (URLResponse, Data?))?) {
    handlerLock.lock()
    _requestHandler = handler
    handlerLock.unlock()
  }

  private static func currentHandler() -> ((URLRequest) throws -> (URLResponse, Data?))? {
    handlerLock.lock()
    defer { handlerLock.unlock() }
    return _requestHandler
  }

  private let stateLock = NSLock()
  private var isStopped = false

  static func extractBodyData(from request: URLRequest) -> Data? {
    if let body = request.httpBody {
      return body
    }
    guard let stream = request.httpBodyStream else { return nil }
    stream.open()
    defer { stream.close() }
    var buffer = [UInt8](repeating: 0, count: 1024)
    var data = Data()
    while stream.hasBytesAvailable {
      let read = stream.read(&buffer, maxLength: buffer.count)
      if read > 0 {
        data.append(buffer, count: read)
      } else {
        break
      }
    }
    return data
  }

  override class func canInit(with request: URLRequest) -> Bool {
    return true
  }

  override class func canonicalRequest(for request: URLRequest) -> URLRequest {
    return request
  }

  private func checkStopped() -> Bool {
    stateLock.lock()
    defer { stateLock.unlock() }
    return isStopped
  }

  override func startLoading() {
    guard let handler = MockURLProtocol.currentHandler() else {
      client?.urlProtocol(
        self,
        didFailWithError: NSError(domain: NSURLErrorDomain, code: NSURLErrorUnknown)
      )
      return
    }

    DispatchQueue.global().async { [weak self] in
      guard let self = self, !self.checkStopped() else { return }
      do {
        let (response, data) = try handler(self.request)
        guard !self.checkStopped() else { return }
        self.client?.urlProtocol(self, didReceive: response, cacheStoragePolicy: .notAllowed)
        if let data = data {
          self.client?.urlProtocol(self, didLoad: data)
        }
        self.client?.urlProtocolDidFinishLoading(self)
      } catch {
        guard !self.checkStopped() else { return }
        self.client?.urlProtocol(self, didFailWithError: error)
      }
    }
  }

  override func stopLoading() {
    stateLock.lock()
    isStopped = true
    stateLock.unlock()
  }
}

