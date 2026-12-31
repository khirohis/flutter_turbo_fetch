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

    // 5. OS NSURLErrorTimedOut after connection established must NOT misclassify as connectionTimeout
    let establishedGetSnapshot = TurboTaskContextSnapshot(
      followRedirects: true,
      allowBadCertificates: false,
      hasRequestBody: false,
      isBodySendCompleted: true,
      timedOutErrorCode: nil,
      timedOutTimeoutMs: nil,
      didEstablishConnection: true
    )
    XCTAssertEqual(
      "receiveTimeout",
      TurboUrlSessionHelpers.classifyError(
        nsTimedOut,
        task: nil,
        context: establishedGetSnapshot,
        request: createRequest(connectTimeoutMs: 3000, receiveTimeoutMs: 5000, sendTimeoutMs: nil)
      ).code
    )

    let establishedSendingSnapshot = TurboTaskContextSnapshot(
      followRedirects: true,
      allowBadCertificates: false,
      hasRequestBody: true,
      isBodySendCompleted: false,
      timedOutErrorCode: nil,
      timedOutTimeoutMs: nil,
      didEstablishConnection: true
    )
    XCTAssertEqual(
      "sendTimeout",
      TurboUrlSessionHelpers.classifyError(
        nsTimedOut,
        task: nil,
        context: establishedSendingSnapshot,
        request: createRequest(connectTimeoutMs: 3000, receiveTimeoutMs: 5000, sendTimeoutMs: 2000)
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
      NSURLErrorBadServerResponse,
      NSURLErrorZeroByteResource,
      NSURLErrorCannotDecodeRawData,
      NSURLErrorCannotDecodeContentData,
      NSURLErrorCannotParseResponse,
      NSURLErrorAppTransportSecurityRequiresSecureConnection,
      NSURLErrorRequestBodyStreamExhausted,
    ]
    for errCode in connectionErrorCodes {
      let err = NSError(domain: NSURLErrorDomain, code: errCode)
      XCTAssertEqual(
        "connectionError",
        TurboUrlSessionHelpers.classifyError(err, task: nil, context: nil, request: req).code,
        "Expected NSURLError code \(errCode) to map to connectionError"
      )
    }

    let unknownUrlError = NSError(domain: NSURLErrorDomain, code: NSURLErrorUnknown)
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
    // Blank / malformed HTTP methods (including leading/trailing whitespace and non-tchar) are rejected
    for invalidMethod in [
      "",
      "   ",
      " GET",
      "GET ",
      " post ",
      "GET\r\n",
      "G E T",
      "G:T",
      "G(T)",
      "GÉ",
      "POST/1",
      "PUT;evil",
    ] {
      XCTAssertThrowsError(
        try TurboUrlSessionHelpers.buildUrlRequest(from: createRequest(method: invalidMethod)),
        "Expected invalid HTTP method '\(invalidMethod)' to be rejected"
      )
    }

    // Valid RFC 9110 tchar methods are uppercased without trimming
    for (rawMethod, expectedMethod) in [
      ("get", "GET"),
      ("post", "POST"),
      ("CUSTOM-METHOD_1", "CUSTOM-METHOD_1"),
    ] {
      let built = try TurboUrlSessionHelpers.buildUrlRequest(from: createRequest(method: rawMethod))
      XCTAssertEqual(expectedMethod, built.normalizedMethod)
      XCTAssertEqual(expectedMethod, built.urlRequest.httpMethod)
    }

    // Empty requestId is rejected pre-flight
    XCTAssertThrowsError(
      try TurboUrlSessionHelpers.buildUrlRequest(from: createRequest(requestId: ""))
    )

    // URL containing control characters is rejected
    XCTAssertThrowsError(
      try TurboUrlSessionHelpers.buildUrlRequest(
        from: createRequest(url: "https://example.com/path\u{0007}bad")
      )
    )

    // Header names with RFC 9110 delimiter characters, spaces, empty string, or non-ASCII are rejected
    for badName in [
      "",
      ":path",
      "X-日本語",
      "X-Bad(Header)",
      "X-Bad/Header",
      "X-Bad,Header",
      "X-Bad=Header",
      "X-Bad:Header",
      "X-Bad Header",
      "X\r\n",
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

    // Header values with forbidden control characters (other than HTAB) or non-ASCII are rejected
    for badValue in [
      "a\r\nb",
      "a\nb",
      "val\0null",
      "a\u{0001}b",
      "val\u{0007}bell",
      "val\u{001F}us",
      "val\u{007F}del",
      "日本語",
    ] {
      XCTAssertThrowsError(
        try TurboUrlSessionHelpers.buildUrlRequest(
          from: createRequest(headers: ["X-Test": badValue])
        ),
        "Expected forbidden header value '\(badValue)' to be rejected"
      )
    }

    // Header value containing horizontal tab (HTAB) or empty string is permitted and preserved
    let tabAndEmptyBuilt = try TurboUrlSessionHelpers.buildUrlRequest(
      from: createRequest(headers: ["X-Tab": "a\tb", "X-Empty": ""])
    )
    XCTAssertEqual("a\tb", tabAndEmptyBuilt.urlRequest.value(forHTTPHeaderField: "X-Tab"))
    XCTAssertEqual("", tabAndEmptyBuilt.urlRequest.value(forHTTPHeaderField: "X-Empty"))

    // GET / HEAD with non-empty body are rejected pre-flight; empty / nil bodies are allowed
    for method in ["GET", "HEAD", "get", "head"] {
      XCTAssertThrowsError(
        try TurboUrlSessionHelpers.buildUrlRequest(
          from: createRequest(method: method, body: Data([0x01]))
        ),
        "Expected non-empty body on \(method) to be rejected"
      )
      let nilBodyBuilt = try TurboUrlSessionHelpers.buildUrlRequest(
        from: createRequest(method: method, body: nil)
      )
      XCTAssertFalse(nilBodyBuilt.hasRequestBody)
      let emptyBodyBuilt = try TurboUrlSessionHelpers.buildUrlRequest(
        from: createRequest(method: method, body: Data())
      )
      XCTAssertFalse(emptyBodyBuilt.hasRequestBody)
    }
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

    // Custom RFC token method (strict, no surrounding whitespace)
    let customBuilt = try TurboUrlSessionHelpers.buildUrlRequest(
      from: createRequest(method: "propfind")
    )
    XCTAssertEqual("PROPFIND", customBuilt.normalizedMethod)

    // #fragment is stripped before transmission
    let strippedFragment = try TurboUrlSessionHelpers.buildUrlRequest(
      from: createRequest(url: "https://example.com/a?b=1#sec")
    )
    XCTAssertEqual("https://example.com/a?b=1", strippedFragment.urlRequest.url?.absoluteString)
    XCTAssertNil(strippedFragment.urlRequest.url?.fragment)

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
      "",
      "ftp://example.com",
      "file:///etc/passwd",
      "ws://example.com",
      "wss://example.com",
      "https://",
      "https:///path",
      "https://example.com:99999/test",
      "https://example.com:65536/test",
      "https://example.com:0/test",
      "https://example.com:abc/test",
      "https://example.com:/test",
      "https://999.999.999.999/",
      "https://127.1/",
      "https://0177.0.0.1/",
      "https://0x7f.0.0.1/",
      "https://2130706433/",
      "https://[not-ipv6]/",
      "https://例え.jp/",
      "https://exa mple.com/test",
      "https://example.com/\r\n",
      "https://example.com/path with space",
      "https://example.com/test?q=a b",
    ] {
      XCTAssertThrowsError(
        try TurboUrlSessionHelpers.buildUrlRequest(from: createRequest(url: invalidUrl)),
        "Expected invalid URL '\(invalidUrl)' to be rejected"
      )
    }

    // URL userinfo must be rejected and credentials must never leak into the error message
    for userinfoUrl in [
      "https://secretuser:secretpass@example.com:8080/ok?q=a%20b",
      "https://secretuser@example.com/",
    ] {
      XCTAssertThrowsError(
        try TurboUrlSessionHelpers.buildUrlRequest(from: createRequest(url: userinfoUrl)),
        "Expected URL with userinfo '\(userinfoUrl)' to be rejected"
      ) { error in
        let msg = String(describing: error)
        XCTAssertFalse(msg.contains("secretuser"), "Error message must not leak userinfo username")
        XCTAssertFalse(msg.contains("secretpass"), "Error message must not leak userinfo password")
        XCTAssertFalse(msg.contains("@"), "Error message must not echo raw userinfo URL")
      }
    }

    // Valid ports, standard IPv4, IPv6, and percent-encoded paths are accepted
    for validUrl in [
      "https://example.com:443/path%20encoded",
      "https://127.0.0.1:8443/ok",
      "https://[::1]:65535/ok",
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

    // Unknown status codes must return empty string (never OS-locale HTTPURLResponse.localizedString)
    let unknownStatusRes = HTTPURLResponse(
      url: url,
      statusCode: 599,
      httpVersion: "HTTP/2.0",
      headerFields: nil
    )!
    let unknownStatusBuilt = TurboUrlSessionHelpers.buildResponse(
      httpResponse: unknownStatusRes,
      data: nil,
      requestMethod: "GET",
      maxResponseBytes: nil
    )
    XCTAssertEqual("", unknownStatusBuilt.statusMessage)
  }

  func testBuildResponse_sanitizesEmbeddedNulAndLoneSurrogatesInHeaders() {
    let url = URL(string: "https://example.com/sanitize")!
    let loneSurrogateKey = NSString(characters: [0x0078, 0x002D, 0xD800], length: 3) as String
    let loneSurrogateValue = NSString(characters: [0x0061, 0xD800, 0x0062], length: 3) as String
    let httpResponse = HTTPURLResponse(
      url: url,
      statusCode: 200,
      httpVersion: "HTTP/2.0",
      headerFields: [
        "X-Nul\0Key": "val\0ue",
        loneSurrogateKey: loneSurrogateValue,
      ]
    )!

    let response = TurboUrlSessionHelpers.buildResponse(
      httpResponse: httpResponse,
      data: Data(),
      requestMethod: "GET",
      maxResponseBytes: nil
    )

    XCTAssertNil(response.errorCode)
    let headers = response.headers ?? [:]
    XCTAssertEqual(["val\u{FFFD}ue"], headers["x-nul\u{FFFD}key"] as? [String])
    XCTAssertEqual(["a\u{FFFD}b"], headers["x-\u{FFFD}"] as? [String])
    for (rawKey, rawVal) in headers {
      if let key = rawKey {
        XCTAssertFalse(key.contains("\0"))
      }
      if let values = rawVal as? [String] {
        for v in values {
          XCTAssertFalse(v.contains("\0"))
        }
      }
    }
  }

  func testBuildResponse_maxResponseBytesStage1ExclusionsAndStrictContentLengthParsing() {
    let url = URL(string: "https://example.com/limits")!

    // 1. Excluded statuses (1xx, 204, 304, 401, 407) with large Content-Length and 0-byte actual body succeed
    for status in [100, 102, 204, 304, 401, 407] {
      let res = HTTPURLResponse(
        url: url,
        statusCode: status,
        httpVersion: "HTTP/2.0",
        headerFields: ["Content-Length": "1048576"]
      )!
      let built = TurboUrlSessionHelpers.buildResponse(
        httpResponse: res,
        data: Data(),
        requestMethod: "GET",
        maxResponseBytes: 10
      )
      XCTAssertNil(
        built.errorCode,
        "Status \(status) must skip stage-1 Content-Length check when actual body fits within limit"
      )
      XCTAssertEqual(Int64(status), built.statusCode)
    }

    // 2. Final 401 / 407 with actual body exceeding maxResponseBytes must still fail in stage 2
    for status in [401, 407] {
      let res = HTTPURLResponse(
        url: url,
        statusCode: status,
        httpVersion: "HTTP/2.0",
        headerFields: ["Content-Length": "100"]
      )!
      let built = TurboUrlSessionHelpers.buildResponse(
        httpResponse: res,
        data: Data(repeating: 0x41, count: 11),
        requestMethod: "GET",
        maxResponseBytes: 10
      )
      XCTAssertEqual("maxResponseBytesExceeded", built.errorCode)
      XCTAssertTrue(built.errorMessage?.contains("10") ?? false)
      XCTAssertTrue(built.errorMessage?.contains("11") ?? false)
    }

    // 3. Final 3xx without Location must evaluate stage-1 Content-Length
    let final3xx = HTTPURLResponse(
      url: url,
      statusCode: 302,
      httpVersion: "HTTP/2.0",
      headerFields: ["Content-Length": "100"]
    )!
    let final3xxBuilt = TurboUrlSessionHelpers.buildResponse(
      httpResponse: final3xx,
      data: Data("tiny".utf8),
      requestMethod: "GET",
      maxResponseBytes: 10
    )
    XCTAssertEqual("maxResponseBytesExceeded", final3xxBuilt.errorCode)
    XCTAssertTrue(final3xxBuilt.errorMessage?.contains("10") ?? false)
    XCTAssertTrue(final3xxBuilt.errorMessage?.contains("100") ?? false)

    // 4. Invalid / comma-separated / overflow Content-Length skips stage 1 and enforces stage 2
    for malformedCL in ["abc", "-5", "10, 10", "10, 20", "99999999999999999999999999999"] {
      let res = HTTPURLResponse(
        url: url,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: ["Content-Length": malformedCL]
      )!
      let withinLimit = TurboUrlSessionHelpers.buildResponse(
        httpResponse: res,
        data: Data(repeating: 0x42, count: 5),
        requestMethod: "GET",
        maxResponseBytes: 8
      )
      XCTAssertNil(
        withinLimit.errorCode,
        "Malformed Content-Length '\(malformedCL)' must skip stage 1 when actual body is within limit"
      )

      let overLimit = TurboUrlSessionHelpers.buildResponse(
        httpResponse: res,
        data: Data(repeating: 0x42, count: 9),
        requestMethod: "GET",
        maxResponseBytes: 8
      )
      XCTAssertEqual(
        "maxResponseBytesExceeded",
        overLimit.errorCode,
        "Malformed Content-Length '\(malformedCL)' must still enforce stage 2"
      )
      XCTAssertTrue(overLimit.errorMessage?.contains("actual: 9") ?? false)
    }

    // 5. Remaining Content-Encoding + Content-Length still evaluates stage 1 against declared length (option 5-A)
    let compressedRes = HTTPURLResponse(
      url: url,
      statusCode: 200,
      httpVersion: "HTTP/2.0",
      headerFields: ["Content-Encoding": "gzip", "Content-Length": "100"]
    )!
    let compressedBuilt = TurboUrlSessionHelpers.buildResponse(
      httpResponse: compressedRes,
      data: Data(repeating: 0x43, count: 5),
      requestMethod: "GET",
      maxResponseBytes: 50
    )
    XCTAssertEqual("maxResponseBytesExceeded", compressedBuilt.errorCode)
    XCTAssertTrue(compressedBuilt.errorMessage?.contains("50") ?? false)
    XCTAssertTrue(compressedBuilt.errorMessage?.contains("100") ?? false)

    // 6. maxResponseBytes == 0 allows empty body and rejects 1-byte body
    let okRes = HTTPURLResponse(url: url, statusCode: 200, httpVersion: "HTTP/2.0", headerFields: nil)!
    XCTAssertNil(
      TurboUrlSessionHelpers.buildResponse(
        httpResponse: okRes,
        data: Data(),
        requestMethod: "GET",
        maxResponseBytes: 0
      ).errorCode
    )
    let oneByteAtZero = TurboUrlSessionHelpers.buildResponse(
      httpResponse: okRes,
      data: Data([0x01]),
      requestMethod: "GET",
      maxResponseBytes: 0
    )
    XCTAssertEqual("maxResponseBytesExceeded", oneByteAtZero.errorCode)
    XCTAssertTrue(oneByteAtZero.errorMessage?.contains("0") ?? false)
    XCTAssertTrue(oneByteAtZero.errorMessage?.contains("1") ?? false)

    // 7. Unbounded (maxResponseBytes == nil) with huge declared Content-Length (64MiB) and small body succeeds
    let hugeDeclaredRes = HTTPURLResponse(
      url: url,
      statusCode: 200,
      httpVersion: "HTTP/2.0",
      headerFields: ["Content-Length": "67108864"]
    )!
    let unboundedBuilt = TurboUrlSessionHelpers.buildResponse(
      httpResponse: hugeDeclaredRes,
      data: Data("small".utf8),
      requestMethod: "GET",
      maxResponseBytes: nil
    )
    XCTAssertNil(unboundedBuilt.errorCode)
    XCTAssertEqual(Data("small".utf8), unboundedBuilt.body?.data)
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
    XCTAssertEqual(2, executor.activeTaskCount, "Both duplicate requestId tasks must be tracked concurrently")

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

  func testShutdown_isIrreversibleAndTakesPrecedenceOverPreFlightValidationAndSessionInit() {
    final class NeverCalledFactory: TurboURLSessionFactory {
      var configureCalled = false
      func configure(_ configuration: URLSessionConfiguration) {
        configureCalled = true
      }
    }

    let manager = TurboSessionManager()
    let factory = NeverCalledFactory()
    try! manager.setSessionFactory(factory)
    createdSessionManagers.append(manager)

    let executor = TurboHttpExecutor(sessionManager: manager)
    executor.shutdown()

    // Invalid parameters (empty requestId, bad scheme, GET with body) must still return cancel after shutdown
    let invalidReq = createRequest(
      requestId: "",
      url: "ftp://example.com/blocked",
      method: " GET ",
      body: Data([0x01])
    )
    let response = executeSync(executor: executor, request: invalidReq)
    XCTAssertEqual("cancel", response.errorCode)
    XCTAssertFalse(factory.configureCalled, "Factory must not run after shutdown")
    XCTAssertFalse(manager.isInitialized, "Session must not initialize after shutdown")
  }

  func testShutdown_concurrentExternalCallersWaitForInFlightCallbackCompletion() {
    let callbackEntered = expectation(description: "Completion callback entered")
    let allowCallbackExit = DispatchSemaphore(value: 0)

    let executor = createMockedExecutor { request in
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      return (response, Data("ok".utf8))
    }

    executor.execute(request: createRequest(requestId: "wait-shutdown")) { _ in
      callbackEntered.fulfill()
      _ = allowCallbackExit.wait(timeout: .now() + 5.0)
    }

    wait(for: [callbackEntered], timeout: 5.0)

    let shutdownThreadsReady = DispatchSemaphore(value: 0)
    let shutdown1Returned = expectation(description: "External shutdown 1 returned")
    let shutdown2Returned = expectation(description: "External shutdown 2 returned")
    let lock = NSLock()
    var callbackHasExited = false
    var shutdown1ObservedExit = false
    var shutdown2ObservedExit = false

    DispatchQueue.global().async {
      shutdownThreadsReady.signal()
      executor.shutdown()
      lock.lock()
      shutdown1ObservedExit = callbackHasExited
      lock.unlock()
      shutdown1Returned.fulfill()
    }
    DispatchQueue.global().async {
      shutdownThreadsReady.signal()
      executor.shutdown()
      lock.lock()
      shutdown2ObservedExit = callbackHasExited
      lock.unlock()
      shutdown2Returned.fulfill()
    }

    // Confirm both external threads have started before releasing the in-flight callback.
    XCTAssertEqual(.success, shutdownThreadsReady.wait(timeout: .now() + 5.0))
    XCTAssertEqual(.success, shutdownThreadsReady.wait(timeout: .now() + 5.0))

    DispatchQueue.global().asyncAfter(deadline: .now() + 0.05) {
      lock.lock()
      callbackHasExited = true
      lock.unlock()
      allowCallbackExit.signal()
    }

    wait(for: [shutdown1Returned, shutdown2Returned], timeout: 5.0)
    XCTAssertTrue(shutdown1ObservedExit, "External shutdown 1 must wait for in-flight callback completion")
    XCTAssertTrue(shutdown2ObservedExit, "External shutdown 2 must wait for in-flight callback completion")
    XCTAssertEqual(0, executor.activeTaskCount)
  }

  func testShutdown_reentrantFromCompletionCallback_returnsWithoutDeadlock() {
    let executor = createMockedExecutor { request in
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      return (response, Data("ok".utf8))
    }

    let exp = expectation(description: "Callback with reentrant shutdown completes")
    var receivedStatus: Int64?
    executor.execute(request: createRequest(requestId: "reentrant-cb-shutdown")) { response in
      receivedStatus = response.statusCode
      executor.shutdown()
      exp.fulfill()
    }
    wait(for: [exp], timeout: 5.0)
    XCTAssertEqual(200, receivedStatus)

    // Subsequent requests must see irreversible shutdown state.
    let postResponse = executeSync(executor: executor, request: createRequest(requestId: "after-reentrant"))
    XCTAssertEqual("cancel", postResponse.errorCode)
  }

  func testShutdown_reentrantFromSessionFactoryConfigure_returnsWithoutDeadlockAndCancelsRequest() throws {
    final class ReentrantShutdownFactory: TurboURLSessionFactory {
      weak var executor: TurboHttpExecutor?

      func configure(_ configuration: URLSessionConfiguration) {
        configuration.protocolClasses = [MockURLProtocol.self]
        executor?.shutdown()
      }
    }

    let manager = TurboSessionManager()
    let factory = ReentrantShutdownFactory()
    try manager.setSessionFactory(factory)
    createdSessionManagers.append(manager)

    let executor = TurboHttpExecutor(sessionManager: manager)
    factory.executor = executor

    MockURLProtocol.setHandler { request in
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      return (response, Data("should-not-deliver".utf8))
    }

    let response = executeSync(executor: executor, request: createRequest(requestId: "reentrant-cfg"))
    XCTAssertEqual("cancel", response.errorCode)
    XCTAssertEqual(0, executor.activeTaskCount)
  }

  func testDuplicateRequestId_cancelAndShutdownCancelAllMatchingTasks() {
    // 1. cancel(requestId:) cancels ALL matching duplicate entries
    do {
      let firstStarted = expectation(description: "Duplicate req 1 started")
      let secondStarted = expectation(description: "Duplicate req 2 started")
      let allowFinish = DispatchSemaphore(value: 0)
      let firstCompleted = expectation(description: "Duplicate req 1 completed")
      let secondCompleted = expectation(description: "Duplicate req 2 completed")

      let executor = createMockedExecutor { request in
        if request.url?.path == "/dup-1" {
          firstStarted.fulfill()
        } else {
          secondStarted.fulfill()
        }
        _ = allowFinish.wait(timeout: .now() + 5.0)
        let response = HTTPURLResponse(
          url: request.url!,
          statusCode: 200,
          httpVersion: "HTTP/2.0",
          headerFields: nil
        )!
        return (response, Data("ok".utf8))
      }
      defer {
        allowFinish.signal()
        allowFinish.signal()
        executor.shutdown()
      }

      var response1: TurboHttpResponse?
      var response2: TurboHttpResponse?
      executor.execute(
        request: createRequest(requestId: "dup-id", url: "https://example.com/dup-1")
      ) { res in
        response1 = res
        firstCompleted.fulfill()
      }
      executor.execute(
        request: createRequest(requestId: "dup-id", url: "https://example.com/dup-2")
      ) { res in
        response2 = res
        secondCompleted.fulfill()
      }

      wait(for: [firstStarted, secondStarted], timeout: 5.0)
      XCTAssertEqual(2, executor.activeTaskCount)

      // Empty requestId cancel must be a no-op and must not affect tracked requests.
      executor.cancel(requestId: "")
      XCTAssertEqual(2, executor.activeTaskCount)

      // Cancelling the duplicate requestId must cancel ALL matching entries.
      executor.cancel(requestId: "dup-id")
      wait(for: [firstCompleted, secondCompleted], timeout: 5.0)

      XCTAssertEqual("cancel", response1?.errorCode)
      XCTAssertEqual("cancel", response2?.errorCode)
      XCTAssertEqual(0, executor.activeTaskCount)
      XCTAssertFalse(executor.hasActiveTask(requestId: "dup-id"))
    }

    // 2. shutdown() also cancels ALL matching duplicate entries
    do {
      let firstStarted = expectation(description: "Shutdown dup req 1 started")
      let secondStarted = expectation(description: "Shutdown dup req 2 started")
      let allowFinish = DispatchSemaphore(value: 0)
      let firstCompleted = expectation(description: "Shutdown dup req 1 completed")
      let secondCompleted = expectation(description: "Shutdown dup req 2 completed")

      let executor = createMockedExecutor { request in
        if request.url?.path == "/sdup-1" {
          firstStarted.fulfill()
        } else {
          secondStarted.fulfill()
        }
        _ = allowFinish.wait(timeout: .now() + 5.0)
        let response = HTTPURLResponse(
          url: request.url!,
          statusCode: 200,
          httpVersion: "HTTP/2.0",
          headerFields: nil
        )!
        return (response, Data("ok".utf8))
      }
      defer {
        allowFinish.signal()
        allowFinish.signal()
      }

      var response1: TurboHttpResponse?
      var response2: TurboHttpResponse?
      executor.execute(
        request: createRequest(requestId: "dup-shutdown-id", url: "https://example.com/sdup-1")
      ) { res in
        response1 = res
        firstCompleted.fulfill()
      }
      executor.execute(
        request: createRequest(requestId: "dup-shutdown-id", url: "https://example.com/sdup-2")
      ) { res in
        response2 = res
        secondCompleted.fulfill()
      }

      wait(for: [firstStarted, secondStarted], timeout: 5.0)
      XCTAssertEqual(2, executor.activeTaskCount)

      executor.shutdown()
      wait(for: [firstCompleted, secondCompleted], timeout: 5.0)

      XCTAssertEqual("cancel", response1?.errorCode)
      XCTAssertEqual("cancel", response2?.errorCode)
      XCTAssertEqual(0, executor.activeTaskCount)
    }
  }

  func testExecute_inheritsSessionConfigurationTimeoutIntervalForRequestAndExtendsOnlyWhenExceeded() throws {
    struct CustomTimeoutFactory: TurboURLSessionFactory {
      func configure(_ configuration: URLSessionConfiguration) {
        configuration.timeoutIntervalForRequest = 120.0
        configuration.protocolClasses = [MockURLProtocol.self]
      }
    }

    let manager = TurboSessionManager()
    try manager.setSessionFactory(CustomTimeoutFactory())
    createdSessionManagers.append(manager)
    let executor = TurboHttpExecutor(sessionManager: manager)
    defer { executor.shutdown() }

    var observedTimeout: TimeInterval = -1
    MockURLProtocol.setHandler { request in
      observedTimeout = request.timeoutInterval
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      return (response, Data())
    }

    // 1. Nil timeouts inherit configuration.timeoutIntervalForRequest (120s), not 60s
    let nilTimeoutRes = executeSync(
      executor: executor,
      request: createRequest(
        requestId: "inherit-nil",
        connectTimeoutMs: nil,
        receiveTimeoutMs: nil,
        sendTimeoutMs: nil
      )
    )
    XCTAssertNil(nilTimeoutRes.errorCode)
    XCTAssertEqual(120.0, observedTimeout, accuracy: 0.001)

    // 2. Explicit timeouts <= 120s keep session configuration default (120s)
    let withinConfigRes = executeSync(
      executor: executor,
      request: createRequest(
        requestId: "inherit-within",
        connectTimeoutMs: 5_000,
        receiveTimeoutMs: 90_000,
        sendTimeoutMs: nil
      )
    )
    XCTAssertNil(withinConfigRes.errorCode)
    XCTAssertEqual(120.0, observedTimeout, accuracy: 0.001)

    // 3. Explicit timeout > 120s extends URLRequest.timeoutInterval to 180s
    let extendedRes = executeSync(
      executor: executor,
      request: createRequest(
        requestId: "inherit-extend",
        connectTimeoutMs: 5_000,
        receiveTimeoutMs: 180_000,
        sendTimeoutMs: nil
      )
    )
    XCTAssertNil(extendedRes.errorCode)
    XCTAssertEqual(180.0, observedTimeout, accuracy: 0.001)
  }

  func testExecute_deferredReceiveTimerFiresImmediatelyWhenConnectExpiresAfterResponseStarts() throws {
    let scheduler = FakeTurboTimerScheduler()
    let progressLock = NSLock()
    var simulatedProgress = TurboTaskProgress(bytesSent: 0, bytesReceived: 0, responseId: nil)
    let setSimulatedProgress: (TurboTaskProgress) -> Void = { next in
      progressLock.lock()
      simulatedProgress = next
      progressLock.unlock()
    }
    let readSimulatedProgress: (URLSessionTask) -> TurboTaskProgress = { _ in
      progressLock.lock()
      defer { progressLock.unlock() }
      return simulatedProgress
    }

    struct ScriptedFactory: TurboURLSessionFactory {
      func configure(_ configuration: URLSessionConfiguration) {
        configuration.protocolClasses = [ScriptedURLProtocol.self]
      }
    }

    let manager = TurboSessionManager(
      timerScheduler: scheduler,
      taskProgressProvider: readSimulatedProgress
    )
    try manager.setSessionFactory(ScriptedFactory())
    createdSessionManagers.append(manager)
    let executor = TurboHttpExecutor(sessionManager: manager)
    defer {
      ScriptedURLProtocol.setScript(nil)
      executor.shutdown()
    }

    // 1. Immediate receiveTimeout when traffic has already started (!taskIdle) before receive fires.
    let partialReceived = expectation(description: "Partial response received by task")
    let allowFinish = DispatchSemaphore(value: 0)
    let resultReceived = expectation(description: "Receive timeout result received")

    ScriptedURLProtocol.setScript { proto, request in
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      setSimulatedProgress(
        TurboTaskProgress(
          bytesSent: 0,
          bytesReceived: 13,
          responseId: ObjectIdentifier(response)
        )
      )
      proto.client?.urlProtocol(proto, didReceive: response, cacheStoragePolicy: .notAllowed)
      proto.client?.urlProtocol(proto, didLoad: Data("partial-bytes".utf8))
      partialReceived.fulfill()
      _ = allowFinish.wait(timeout: .now() + 5.0)
      if !proto.isStoppedFlag {
        proto.client?.urlProtocolDidFinishLoading(proto)
      }
    }
    defer { allowFinish.signal() }

    var capturedResponse: TurboHttpResponse?
    executor.execute(
      request: createRequest(
        requestId: "defer-recv-fix",
        connectTimeoutMs: 5_000,
        receiveTimeoutMs: 1_000,
        sendTimeoutMs: nil
      )
    ) { response in
      capturedResponse = response
      resultReceived.fulfill()
    }

    wait(for: [partialReceived], timeout: 5.0)
    XCTAssertTrue(scheduler.fireNext(delayMs: 1_000))
    wait(for: [resultReceived], timeout: 5.0)
    XCTAssertEqual("receiveTimeout", capturedResponse?.errorCode)

    // 2. Deferred path: 1_000ms fires while taskIdle, then partial response arrives, then 5_000ms connect fires.
    setSimulatedProgress(TurboTaskProgress(bytesSent: 0, bytesReceived: 0, responseId: nil))
    let requestEntered = expectation(description: "Deferred test request entered")
    let allowPartial = DispatchSemaphore(value: 0)
    let deferredPartialSent = expectation(description: "Deferred test partial response sent")
    let allowDeferredFinish = DispatchSemaphore(value: 0)
    let deferredResultReceived = expectation(description: "Deferred receiveTimeout received immediately")

    ScriptedURLProtocol.setScript { proto, request in
      requestEntered.fulfill()
      _ = allowPartial.wait(timeout: .now() + 5.0)
      guard !proto.isStoppedFlag else { return }
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      setSimulatedProgress(
        TurboTaskProgress(
          bytesSent: 0,
          bytesReceived: 5,
          responseId: ObjectIdentifier(response)
        )
      )
      proto.client?.urlProtocol(proto, didReceive: response, cacheStoragePolicy: .notAllowed)
      proto.client?.urlProtocol(proto, didLoad: Data("chunk".utf8))
      deferredPartialSent.fulfill()
      _ = allowDeferredFinish.wait(timeout: .now() + 5.0)
      if !proto.isStoppedFlag {
        proto.client?.urlProtocolDidFinishLoading(proto)
      }
    }
    defer {
      allowPartial.signal()
      allowDeferredFinish.signal()
    }

    var deferredResponse: TurboHttpResponse?
    executor.execute(
      request: createRequest(
        requestId: "defer-recv-no-delay",
        connectTimeoutMs: 5_000,
        receiveTimeoutMs: 1_000,
        sendTimeoutMs: nil
      )
    ) { response in
      deferredResponse = response
      deferredResultReceived.fulfill()
    }

    wait(for: [requestEntered], timeout: 5.0)
    // Fire 1_000ms receive timer while task is still idle -> deferred, does NOT abort yet.
    XCTAssertTrue(scheduler.fireNext(delayMs: 1_000))
    XCTAssertEqual(1, executor.activeTaskCount)

    // Response headers + bytes arrive (!taskIdle).
    allowPartial.signal()
    wait(for: [deferredPartialSent], timeout: 5.0)

    // Fire 5_000ms connect timer -> must immediately conclude receiveTimeout without re-arming +1_000ms.
    XCTAssertTrue(scheduler.fireNext(delayMs: 5_000))
    wait(for: [deferredResultReceived], timeout: 5.0)
    XCTAssertEqual("receiveTimeout", deferredResponse?.errorCode)
    XCTAssertTrue(deferredResponse?.errorMessage?.contains("1000") ?? false)
    XCTAssertEqual(0, scheduler.activeCount, "No additional deferred receive timer may remain armed")
  }

  func testExecute_redirectNextHopTimeoutUsesHopBaselineInsteadOfZeroBytes() throws {
    let scheduler = FakeTurboTimerScheduler()
    let secondHopEntered = expectation(description: "Second hop started")
    let allowSecondHopFinish = DispatchSemaphore(value: 0)
    let resultReceived = expectation(description: "Redirect hop connect timeout received")

    struct ScriptedFactory: TurboURLSessionFactory {
      func configure(_ configuration: URLSessionConfiguration) {
        configuration.protocolClasses = [ScriptedURLProtocol.self]
      }
    }

    ScriptedURLProtocol.setScript { proto, request in
      if request.url?.path == "/hop1" {
        let redirectUrl = URL(string: "https://example.com/hop2")!
        let redirectRes = HTTPURLResponse(
          url: request.url!,
          statusCode: 302,
          httpVersion: "HTTP/2.0",
          headerFields: ["Location": redirectUrl.absoluteString]
        )!
        proto.client?.urlProtocol(proto, wasRedirectedTo: URLRequest(url: redirectUrl), redirectResponse: redirectRes)
        return
      }
      secondHopEntered.fulfill()
      _ = allowSecondHopFinish.wait(timeout: .now() + 5.0)
      if !proto.isStoppedFlag {
        let ok = HTTPURLResponse(
          url: request.url!,
          statusCode: 200,
          httpVersion: "HTTP/2.0",
          headerFields: nil
        )!
        proto.client?.urlProtocol(proto, didReceive: ok, cacheStoragePolicy: .notAllowed)
        proto.client?.urlProtocolDidFinishLoading(proto)
      }
    }
    defer {
      allowSecondHopFinish.signal()
      ScriptedURLProtocol.setScript(nil)
    }

    let manager = TurboSessionManager(timerScheduler: scheduler)
    try manager.setSessionFactory(ScriptedFactory())
    createdSessionManagers.append(manager)
    let executor = TurboHttpExecutor(sessionManager: manager)
    defer { executor.shutdown() }

    var capturedResponse: TurboHttpResponse?
    executor.execute(
      request: createRequest(
        requestId: "redirect-hop-timeout",
        url: "https://example.com/hop1",
        connectTimeoutMs: 1_500,
        receiveTimeoutMs: 5_000,
        sendTimeoutMs: nil
      )
    ) { response in
      capturedResponse = response
      resultReceived.fulfill()
    }

    wait(for: [secondHopEntered], timeout: 5.0)
    // Firing the re-armed 1_500ms connect timer on hop 2 must classify as connectionTimeout.
    XCTAssertTrue(scheduler.fireNext(delayMs: 1_500))
    wait(for: [resultReceived], timeout: 5.0)
    XCTAssertEqual("connectionTimeout", capturedResponse?.errorCode)
    XCTAssertTrue(capturedResponse?.errorMessage?.contains("1500") ?? false)
  }

  func testExecute_nonHttpRedirectScheme_stopsFollowingAndReturnsOriginal3xx() throws {
    struct ScriptedFactory: TurboURLSessionFactory {
      func configure(_ configuration: URLSessionConfiguration) {
        configuration.protocolClasses = [ScriptedURLProtocol.self]
      }
    }

    ScriptedURLProtocol.setScript { proto, request in
      let ftpUrl = URL(string: "ftp://example.com/secret")!
      let redirectRes = HTTPURLResponse(
        url: request.url!,
        statusCode: 302,
        httpVersion: "HTTP/2.0",
        headerFields: ["Location": ftpUrl.absoluteString]
      )!
      proto.client?.urlProtocol(proto, wasRedirectedTo: URLRequest(url: ftpUrl), redirectResponse: redirectRes)
      // When the task delegate blocks the redirect by returning nil, CFNetwork expects the
      // protocol to deliver the terminal 3xx response and finish loading.
      if !proto.isStoppedFlag {
        proto.client?.urlProtocol(proto, didReceive: redirectRes, cacheStoragePolicy: .notAllowed)
        proto.client?.urlProtocol(proto, didLoad: Data("blocked-redirect-body".utf8))
        proto.client?.urlProtocolDidFinishLoading(proto)
      }
    }
    defer { ScriptedURLProtocol.setScript(nil) }

    let manager = TurboSessionManager()
    try manager.setSessionFactory(ScriptedFactory())
    createdSessionManagers.append(manager)
    let executor = TurboHttpExecutor(sessionManager: manager)
    defer { executor.shutdown() }

    let response = executeSync(
      executor: executor,
      request: createRequest(requestId: "non-http-redirect", url: "https://example.com/start")
    )
    XCTAssertNil(response.errorCode)
    XCTAssertEqual(302, response.statusCode)
    XCTAssertEqual(["ftp://example.com/secret"], response.headers?["location"] as? [String])
    XCTAssertEqual(Data("blocked-redirect-body".utf8), response.body?.data)
  }

  func testExecute_cancelPrecedesDelayedNonCancelErrorAndTimedOutPrecedesCancel() throws {
    let scheduler = FakeTurboTimerScheduler()

    struct ScriptedFactory: TurboURLSessionFactory {
      func configure(_ configuration: URLSessionConfiguration) {
        configuration.protocolClasses = [ScriptedURLProtocol.self]
      }
    }

    let manager = TurboSessionManager(timerScheduler: scheduler)
    try manager.setSessionFactory(ScriptedFactory())
    createdSessionManagers.append(manager)
    let executor = TurboHttpExecutor(sessionManager: manager)
    defer {
      ScriptedURLProtocol.setScript(nil)
      executor.shutdown()
    }

    // 1. After cancelRequest, even if protocol delivers a non-cancel network error (or late 200), result must be cancel.
    let started1 = expectation(description: "Race cancel request started")
    let allowDeliver1 = DispatchSemaphore(value: 0)
    let completed1 = expectation(description: "Race cancel completed")
    ScriptedURLProtocol.setScript { proto, _ in
      started1.fulfill()
      _ = allowDeliver1.wait(timeout: .now() + 5.0)
      proto.client?.urlProtocol(
        proto,
        didFailWithError: NSError(domain: NSURLErrorDomain, code: NSURLErrorNetworkConnectionLost)
      )
    }
    defer { allowDeliver1.signal() }

    var response1: TurboHttpResponse?
    executor.execute(request: createRequest(requestId: "cancel-priority")) { res in
      response1 = res
      completed1.fulfill()
    }
    wait(for: [started1], timeout: 5.0)
    executor.cancel(requestId: "cancel-priority")
    allowDeliver1.signal()
    wait(for: [completed1], timeout: 5.0)
    XCTAssertEqual("cancel", response1?.errorCode)

    // 2. If phase timer fires first, subsequent cancelRequest must NOT downgrade the timeout to cancel.
    let started2 = expectation(description: "Timer priority request started")
    let allowDeliver2 = DispatchSemaphore(value: 0)
    let completed2 = expectation(description: "Timer priority completed")
    ScriptedURLProtocol.setScript { proto, _ in
      started2.fulfill()
      _ = allowDeliver2.wait(timeout: .now() + 5.0)
      if !proto.isStoppedFlag {
        proto.client?.urlProtocol(
          proto,
          didFailWithError: NSError(domain: NSURLErrorDomain, code: NSURLErrorCancelled)
        )
      }
    }
    defer { allowDeliver2.signal() }

    var response2: TurboHttpResponse?
    executor.execute(
      request: createRequest(
        requestId: "timer-priority",
        connectTimeoutMs: 1_200,
        receiveTimeoutMs: 5_000,
        sendTimeoutMs: nil
      )
    ) { res in
      response2 = res
      completed2.fulfill()
    }
    wait(for: [started2], timeout: 5.0)
    XCTAssertTrue(scheduler.fireNext(delayMs: 1_200))
    executor.cancel(requestId: "timer-priority")
    allowDeliver2.signal()
    wait(for: [completed2], timeout: 5.0)
    XCTAssertEqual("connectionTimeout", response2?.errorCode)

    // 3. After cancelRequest, even if protocol delivers a late 200 OK normal response, result must be cancel.
    let started3 = expectation(description: "Late 200 after cancel started")
    let allowDeliver3 = DispatchSemaphore(value: 0)
    let completed3 = expectation(description: "Late 200 after cancel completed")
    ScriptedURLProtocol.setScript { proto, request in
      started3.fulfill()
      _ = allowDeliver3.wait(timeout: .now() + 5.0)
      let ok = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      proto.client?.urlProtocol(proto, didReceive: ok, cacheStoragePolicy: .notAllowed)
      proto.client?.urlProtocol(proto, didLoad: Data("late-ok".utf8))
      proto.client?.urlProtocolDidFinishLoading(proto)
    }
    defer { allowDeliver3.signal() }

    var response3: TurboHttpResponse?
    executor.execute(request: createRequest(requestId: "cancel-beats-late-200")) { res in
      response3 = res
      completed3.fulfill()
    }
    wait(for: [started3], timeout: 5.0)
    executor.cancel(requestId: "cancel-beats-late-200")
    allowDeliver3.signal()
    wait(for: [completed3], timeout: 5.0)
    XCTAssertEqual("cancel", response3?.errorCode)

    // 4. After phase timer fires, even if protocol delivers a late 200 OK normal response, timeout must win.
    let started4 = expectation(description: "Late 200 after timeout started")
    let allowDeliver4 = DispatchSemaphore(value: 0)
    let completed4 = expectation(description: "Late 200 after timeout completed")
    ScriptedURLProtocol.setScript { proto, request in
      started4.fulfill()
      _ = allowDeliver4.wait(timeout: .now() + 5.0)
      let ok = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      proto.client?.urlProtocol(proto, didReceive: ok, cacheStoragePolicy: .notAllowed)
      proto.client?.urlProtocol(proto, didLoad: Data("late-ok".utf8))
      proto.client?.urlProtocolDidFinishLoading(proto)
    }
    defer { allowDeliver4.signal() }

    var response4: TurboHttpResponse?
    executor.execute(
      request: createRequest(
        requestId: "timer-beats-late-200",
        connectTimeoutMs: 1_300,
        receiveTimeoutMs: 5_000,
        sendTimeoutMs: nil
      )
    ) { res in
      response4 = res
      completed4.fulfill()
    }
    wait(for: [started4], timeout: 5.0)
    XCTAssertTrue(scheduler.fireNext(delayMs: 1_300))
    allowDeliver4.signal()
    wait(for: [completed4], timeout: 5.0)
    XCTAssertEqual("connectionTimeout", response4?.errorCode)
  }

  func testExecute_cancelWhileInFailingSessionFactoryConfigure_prioritizesCancelOverUnknown() throws {
    enum ConfigureBoom: Error {
      case boom
    }

    let enteredConfigure = expectation(description: "Entered failing configure(_:)")
    let releaseConfigure = DispatchSemaphore(value: 0)
    let resultReceived = expectation(description: "Cancelled failing configure completed")

    final class GatedFailingFactory: TurboURLSessionFactory {
      let entered: XCTestExpectation
      let release: DispatchSemaphore

      init(entered: XCTestExpectation, release: DispatchSemaphore) {
        self.entered = entered
        self.release = release
      }

      func configure(_ configuration: URLSessionConfiguration) throws {
        entered.fulfill()
        _ = release.wait(timeout: .now() + 5.0)
        throw ConfigureBoom.boom
      }
    }

    let manager = TurboSessionManager()
    try manager.setSessionFactory(GatedFailingFactory(entered: enteredConfigure, release: releaseConfigure))
    createdSessionManagers.append(manager)
    let executor = TurboHttpExecutor(sessionManager: manager)
    defer {
      releaseConfigure.signal()
      executor.shutdown()
    }

    var capturedResponse: TurboHttpResponse?
    let req = createRequest(requestId: "cancel-vs-configure-throw")
    DispatchQueue.global().async {
      executor.execute(request: req) { response in
        capturedResponse = response
        resultReceived.fulfill()
      }
    }

    wait(for: [enteredConfigure], timeout: 5.0)
    executor.cancel(requestId: "cancel-vs-configure-throw")
    releaseConfigure.signal()

    wait(for: [resultReceived], timeout: 5.0)
    XCTAssertEqual("cancel", capturedResponse?.errorCode)
    XCTAssertFalse(manager.isInitialized)
    XCTAssertEqual(0, executor.activeTaskCount)
  }

  func testExecute_cancelWhileInSessionFactoryConfigure_doesNotStartTaskAndReturnsCancel() throws {
    let enteredConfigure = expectation(description: "Entered configure(_:)")
    let releaseConfigure = DispatchSemaphore(value: 0)
    let resultReceived = expectation(description: "Cancelled request completed")
    var protocolWasInvoked = false

    final class GatedFactory: TurboURLSessionFactory {
      let entered: XCTestExpectation
      let release: DispatchSemaphore

      init(entered: XCTestExpectation, release: DispatchSemaphore) {
        self.entered = entered
        self.release = release
      }

      func configure(_ configuration: URLSessionConfiguration) {
        configuration.protocolClasses = [MockURLProtocol.self]
        entered.fulfill()
        _ = release.wait(timeout: .now() + 5.0)
      }
    }

    MockURLProtocol.setHandler { request in
      protocolWasInvoked = true
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      return (response, Data("unexpected".utf8))
    }

    let manager = TurboSessionManager()
    try manager.setSessionFactory(GatedFactory(entered: enteredConfigure, release: releaseConfigure))
    createdSessionManagers.append(manager)
    let executor = TurboHttpExecutor(sessionManager: manager)
    defer {
      releaseConfigure.signal()
      executor.shutdown()
    }

    var capturedResponse: TurboHttpResponse?
    let cancelReq = createRequest(requestId: "cancel-during-init")
    DispatchQueue.global().async {
      executor.execute(request: cancelReq) { response in
        capturedResponse = response
        resultReceived.fulfill()
      }
    }

    wait(for: [enteredConfigure], timeout: 5.0)
    XCTAssertTrue(
      executor.hasActiveTask(requestId: "cancel-during-init"),
      "Request must be registered as active before session factory configure(_:) runs"
    )
    executor.cancel(requestId: "cancel-during-init")
    releaseConfigure.signal()

    wait(for: [resultReceived], timeout: 5.0)
    XCTAssertEqual("cancel", capturedResponse?.errorCode)
    XCTAssertFalse(protocolWasInvoked, "Cancelled task must never be resumed after configure(_:)")
    XCTAssertEqual(0, executor.activeTaskCount)
  }

  func testExecute_deferredSendTimerFiresImmediatelyWhenConnectExpiresAfterTrafficStarts() throws {
    let scheduler = FakeTurboTimerScheduler()
    let progressLock = NSLock()
    var simulatedProgress = TurboTaskProgress(bytesSent: 0, bytesReceived: 0, responseId: nil)
    let requestEntered = expectation(description: "POST request entered")
    let allowPartial = DispatchSemaphore(value: 0)
    let partialSent = expectation(description: "Traffic started to clear taskIdle")
    let allowFinish = DispatchSemaphore(value: 0)
    let resultReceived = expectation(description: "Deferred sendTimeout received immediately")

    struct ScriptedFactory: TurboURLSessionFactory {
      func configure(_ configuration: URLSessionConfiguration) {
        configuration.protocolClasses = [ScriptedURLProtocol.self]
      }
    }

    ScriptedURLProtocol.setScript { proto, _ in
      requestEntered.fulfill()
      _ = allowPartial.wait(timeout: .now() + 5.0)
      guard !proto.isStoppedFlag else { return }
      progressLock.lock()
      simulatedProgress = TurboTaskProgress(bytesSent: 4, bytesReceived: 0, responseId: nil)
      progressLock.unlock()
      partialSent.fulfill()
      _ = allowFinish.wait(timeout: .now() + 5.0)
      if !proto.isStoppedFlag {
        proto.client?.urlProtocolDidFinishLoading(proto)
      }
    }
    defer {
      allowPartial.signal()
      allowFinish.signal()
      ScriptedURLProtocol.setScript(nil)
    }

    let manager = TurboSessionManager(
      timerScheduler: scheduler,
      taskProgressProvider: { _ in
        progressLock.lock()
        defer { progressLock.unlock() }
        return simulatedProgress
      }
    )
    try manager.setSessionFactory(ScriptedFactory())
    createdSessionManagers.append(manager)
    let executor = TurboHttpExecutor(sessionManager: manager)
    defer { executor.shutdown() }

    var capturedResponse: TurboHttpResponse?
    executor.execute(
      request: createRequest(
        requestId: "defer-send-no-delay",
        method: "POST",
        body: Data("payload".utf8),
        connectTimeoutMs: 5_000,
        receiveTimeoutMs: 4_000,
        sendTimeoutMs: 1_000
      )
    ) { response in
      capturedResponse = response
      resultReceived.fulfill()
    }

    wait(for: [requestEntered], timeout: 5.0)
    // 1. Fire 1_000ms send timer while task is idle -> deferred.
    XCTAssertTrue(scheduler.fireNext(delayMs: 1_000))
    XCTAssertEqual(1, executor.activeTaskCount)

    // 2. Traffic starts (!taskIdle) without didSendBodyData completing upload.
    allowPartial.signal()
    wait(for: [partialSent], timeout: 5.0)

    // 3. Firing 5_000ms connect timer must immediately conclude sendTimeout without re-arming +1_000ms.
    XCTAssertTrue(scheduler.fireNext(delayMs: 5_000))
    wait(for: [resultReceived], timeout: 5.0)
    XCTAssertEqual("sendTimeout", capturedResponse?.errorCode)
    XCTAssertTrue(capturedResponse?.errorMessage?.contains("1000") ?? false)
    XCTAssertEqual(0, scheduler.activeCount)
  }
}

internal final class ScriptedURLProtocol: URLProtocol {
  private static let lock = NSLock()
  private static var _script: ((ScriptedURLProtocol, URLRequest) -> Void)?

  static func setScript(_ script: ((ScriptedURLProtocol, URLRequest) -> Void)?) {
    lock.lock()
    _script = script
    lock.unlock()
  }

  private static func currentScript() -> ((ScriptedURLProtocol, URLRequest) -> Void)? {
    lock.lock()
    defer { lock.unlock() }
    return _script
  }

  private let stopLock = NSLock()
  private var _stopped = false

  var isStoppedFlag: Bool {
    stopLock.lock()
    defer { stopLock.unlock() }
    return _stopped
  }

  override class func canInit(with request: URLRequest) -> Bool { true }
  override class func canonicalRequest(for request: URLRequest) -> URLRequest { request }

  override func startLoading() {
    guard let script = Self.currentScript() else {
      client?.urlProtocol(
        self,
        didFailWithError: NSError(domain: NSURLErrorDomain, code: NSURLErrorUnknown)
      )
      return
    }
    DispatchQueue.global().async { [weak self] in
      guard let self = self else { return }
      script(self, self.request)
    }
  }

  override func stopLoading() {
    stopLock.lock()
    _stopped = true
    stopLock.unlock()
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

