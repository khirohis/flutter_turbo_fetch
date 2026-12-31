#if os(iOS)
  import Flutter
#elseif os(macOS)
  import FlutterMacOS
#endif
import Foundation
import XCTest

@testable import flutter_turbo_fetch

final class FlutterTurboFetchPluginTest: XCTestCase {
  override func setUp() {
    super.setUp()
    MockURLProtocol.setHandler(nil)
    TurboSessionManager.resetSharedForTesting()
  }

  override func tearDown() {
    MockURLProtocol.setHandler(nil)
    TurboSessionManager.resetSharedForTesting()
    super.tearDown()
  }

  private func createRequest(
    requestId: String = "req-1"
  ) -> TurboHttpRequest {
    return TurboHttpRequest(
      requestId: requestId,
      url: "https://example.com/data",
      method: "GET",
      headers: [:],
      body: nil,
      connectTimeoutMs: 5000,
      receiveTimeoutMs: 5000,
      sendTimeoutMs: 5000,
      followRedirects: true,
      allowBadCertificates: false,
      maxResponseBytes: nil
    )
  }

  func testPluginInstance_canBeCreated() {
    let plugin = FlutterTurboFetchPlugin()
    XCTAssertNotNil(plugin)
  }

  func testExecuteRequest_andCancelRequest_delegateToExecutor_andInvokeCallbackExactlyOnce() throws {
    final class FakeTurboHttpExecutor: TurboHttpExecutor {
      var capturedRequest: TurboHttpRequest?
      var capturedOnResult: ((TurboHttpResponse) -> Void)?
      var canceledRequestId: String?

      override func execute(
        request: TurboHttpRequest,
        onResult: @escaping (TurboHttpResponse) -> Void
      ) {
        capturedRequest = request
        capturedOnResult = onResult
      }

      override func cancel(requestId: String) {
        canceledRequestId = requestId
      }
    }

    let fakeExecutor = FakeTurboHttpExecutor()
    let plugin = FlutterTurboFetchPlugin(executor: fakeExecutor)

    let completionExp = expectation(description: "Plugin completion callback")
    var receivedResponse: TurboHttpResponse?
    var callbackCount = 0

    let request = createRequest(requestId: "req-cancel-test")
    plugin.executeRequest(request: request) { result in
      callbackCount += 1
      if case .success(let response) = result {
        receivedResponse = response
      }
      completionExp.fulfill()
    }

    XCTAssertEqual("req-cancel-test", fakeExecutor.capturedRequest?.requestId)
    XCTAssertNil(receivedResponse)
    XCTAssertEqual(0, callbackCount)

    // cancelRequest delegates to executor.cancel(requestId:)
    try plugin.cancelRequest(requestId: "req-cancel-test")
    XCTAssertEqual("req-cancel-test", fakeExecutor.canceledRequestId)

    // When executor finishes and invokes onResult, completion receives the response on main thread
    let expectedResponse = TurboHttpResponse(
      errorCode: "cancel",
      errorMessage: "Canceled"
    )
    fakeExecutor.capturedOnResult?(expectedResponse)

    wait(for: [completionExp], timeout: 5.0)
    XCTAssertEqual("cancel", receivedResponse?.errorCode)
    XCTAssertEqual(1, callbackCount, "Plugin completion must be invoked exactly once")
  }

  func testPostToMain_executesImmediatelyOnMainThread() {
    var executed = false
    FlutterTurboFetchPlugin.postToMain {
      executed = true
    }
    XCTAssertTrue(executed, "postToMain should execute synchronously when already on main thread")
  }

  func testExecuteRequest_invokesCompletionOnMainThreadWhenExecutorCompletesOnBackgroundThread() {
    final class BackgroundCompletingExecutor: TurboHttpExecutor {
      override func execute(
        request: TurboHttpRequest,
        onResult: @escaping (TurboHttpResponse) -> Void
      ) {
        DispatchQueue.global(qos: .userInitiated).async {
          onResult(
            TurboHttpResponse(
              statusCode: 200,
              statusMessage: "OK",
              headers: [:],
              body: FlutterStandardTypedData(bytes: Data("bg".utf8))
            )
          )
        }
      }
    }

    let plugin = FlutterTurboFetchPlugin(executor: BackgroundCompletingExecutor())
    let exp = expectation(description: "Background completion dispatched to main thread")
    var completedOnMainThread = false
    var capturedStatus: Int64?

    plugin.executeRequest(request: createRequest(requestId: "req-bg-main")) { result in
      completedOnMainThread = Thread.isMainThread
      if case .success(let response) = result {
        capturedStatus = response.statusCode
      }
      exp.fulfill()
    }

    wait(for: [exp], timeout: 5.0)
    XCTAssertTrue(completedOnMainThread, "Pigeon completion must be dispatched on the main thread")
    XCTAssertEqual(200, capturedStatus)
  }

  func testExecuteRequest_stillDeliversCallbackOnMainThreadAfterPluginDeallocation() {
    final class DeferredExecutor: TurboHttpExecutor {
      var capturedOnResult: ((TurboHttpResponse) -> Void)?

      override func execute(
        request: TurboHttpRequest,
        onResult: @escaping (TurboHttpResponse) -> Void
      ) {
        capturedOnResult = onResult
      }
    }

    let deferredExecutor = DeferredExecutor()
    weak var weakPlugin: FlutterTurboFetchPlugin?
    let exp = expectation(description: "Completion delivered even after plugin deallocation")
    var callbackCount = 0
    var completedOnMainThread = false
    var receivedCode: String?

    autoreleasepool {
      let plugin = FlutterTurboFetchPlugin(executor: deferredExecutor)
      weakPlugin = plugin
      plugin.executeRequest(request: createRequest(requestId: "req-dealloc")) { result in
        callbackCount += 1
        completedOnMainThread = Thread.isMainThread
        if case .success(let response) = result {
          receivedCode = response.errorCode
        }
        exp.fulfill()
      }
    }

    XCTAssertNil(weakPlugin, "Plugin instance should be deallocated before executor finishes")

    DispatchQueue.global().async {
      deferredExecutor.capturedOnResult?(
        TurboHttpResponse(errorCode: "cancel", errorMessage: "Detached")
      )
    }

    wait(for: [exp], timeout: 5.0)
    XCTAssertEqual(1, callbackCount, "Completion must still be invoked once after plugin deallocation")
    XCTAssertTrue(completedOnMainThread, "Completion must be dispatched on the main thread")
    XCTAssertEqual("cancel", receivedCode)
  }

  func testDetach_clearsPigeonHandlersAndDelegatesShutdownToExecutor() {
    final class LifecycleTrackingExecutor: TurboHttpExecutor {
      var shutdownCalled = false

      override func shutdown() {
        shutdownCalled = true
      }
    }

    let executeChannel = "dev.flutter.pigeon.flutter_turbo_fetch.TurboFetchHostApi.executeRequest"
    let cancelChannel = "dev.flutter.pigeon.flutter_turbo_fetch.TurboFetchHostApi.cancelRequest"

    let fakeMessenger = FakeFlutterBinaryMessenger()
    let fakeExecutor = LifecycleTrackingExecutor()
    let plugin = FlutterTurboFetchPlugin(executor: fakeExecutor)

    TurboFetchHostApiSetup.setUp(binaryMessenger: fakeMessenger, api: plugin)
    XCTAssertEqual(true, fakeMessenger.registeredHandlers[executeChannel])
    XCTAssertEqual(true, fakeMessenger.registeredHandlers[cancelChannel])

    plugin.detach(binaryMessenger: fakeMessenger)

    XCTAssertTrue(fakeExecutor.shutdownCalled, "Executor shutdown must be invoked on detach")
    XCTAssertEqual(
      false,
      fakeMessenger.registeredHandlers[executeChannel],
      "executeRequest Pigeon channel handler must be cleared on detach"
    )
    XCTAssertEqual(
      false,
      fakeMessenger.registeredHandlers[cancelChannel],
      "cancelRequest Pigeon channel handler must be cleared on detach"
    )
  }

  func testSetSessionFactory_isDeferredUntilFirstRequestAndReusesSingleSharedSessionAcrossPlugins() throws {
    final class TrackingMockFactory: TurboURLSessionFactory {
      private let lock = NSLock()
      private var _configureCount = 0

      var configureCount: Int {
        lock.lock()
        defer { lock.unlock() }
        return _configureCount
      }

      func configure(_ configuration: URLSessionConfiguration) throws {
        lock.lock()
        _configureCount += 1
        lock.unlock()
        configuration.protocolClasses = [MockURLProtocol.self]
        configuration.httpAdditionalHeaders = ["X-Factory-Header": "darwin-factory"]
      }
    }

    let factory = TrackingMockFactory()
    try FlutterTurboFetchPlugin.setSessionFactory(factory)

    // Creating plugin instances must not trigger eager URLSession creation.
    let firstPlugin = FlutterTurboFetchPlugin()
    XCTAssertEqual(0, factory.configureCount, "Factory must not be invoked before the first request")
    XCTAssertFalse(TurboSessionManager.shared.isInitialized)

    MockURLProtocol.setHandler { request in
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      return (response, Data("first-engine".utf8))
    }

    let firstExp = expectation(description: "First plugin request completes")
    var firstResponse: TurboHttpResponse?
    firstPlugin.executeRequest(request: createRequest(requestId: "plugin-shared-1")) { result in
      if case .success(let response) = result {
        firstResponse = response
      }
      firstExp.fulfill()
    }
    wait(for: [firstExp], timeout: 5.0)

    XCTAssertEqual(1, factory.configureCount, "Factory must be invoked lazily on first request")
    XCTAssertTrue(TurboSessionManager.shared.isInitialized)
    XCTAssertNil(firstResponse?.errorCode)
    XCTAssertEqual(Data("first-engine".utf8), firstResponse?.body?.data)

    let sessionBeforeDetach = try TurboSessionManager.shared.acquireSession()
    XCTAssertEqual(
      "darwin-factory",
      sessionBeforeDetach.configuration.httpAdditionalHeaders?["X-Factory-Header"] as? String
    )

    // Detaching the first Flutter engine must not invalidate the process-wide URLSession.
    let fakeMessenger = FakeFlutterBinaryMessenger()
    firstPlugin.detach(binaryMessenger: fakeMessenger)
    XCTAssertTrue(TurboSessionManager.shared.isInitialized)

    // A subsequent plugin instance (simulating engine re-attach) reuses the same URLSession.
    MockURLProtocol.setHandler { request in
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      return (response, Data("second-engine".utf8))
    }

    let secondPlugin = FlutterTurboFetchPlugin()
    let secondExp = expectation(description: "Second plugin request completes")
    var secondResponse: TurboHttpResponse?
    secondPlugin.executeRequest(request: createRequest(requestId: "plugin-shared-2")) { result in
      if case .success(let response) = result {
        secondResponse = response
      }
      secondExp.fulfill()
    }
    wait(for: [secondExp], timeout: 5.0)

    XCTAssertEqual(1, factory.configureCount, "Factory must not be invoked again after initialization")
    XCTAssertNil(secondResponse?.errorCode)
    XCTAssertEqual(Data("second-engine".utf8), secondResponse?.body?.data)
    let sessionAfterReattach = try TurboSessionManager.shared.acquireSession()
    XCTAssertTrue(sessionBeforeDetach === sessionAfterReattach)
  }

  func testSetSessionFactory_allowsOverwriteAndNilResetBeforeInitialization() throws {
    final class MarkerFactory: TurboURLSessionFactory {
      let marker: String
      var configureCalls = 0

      init(marker: String) {
        self.marker = marker
      }

      func configure(_ configuration: URLSessionConfiguration) {
        configureCalls += 1
        configuration.httpAdditionalHeaders = ["X-Marker": marker]
      }
    }

    // 1. Overwriting multiple times before initialization applies only the last registered factory.
    let first = MarkerFactory(marker: "first")
    let second = MarkerFactory(marker: "second")
    try FlutterTurboFetchPlugin.setSessionFactory(first)
    try FlutterTurboFetchPlugin.setSessionFactory(second)
    try FlutterTurboFetchPlugin.setSessionFactory(nil)

    let third = MarkerFactory(marker: "third")
    try FlutterTurboFetchPlugin.setSessionFactory(third)

    let session = try TurboSessionManager.shared.acquireSession()
    XCTAssertEqual(0, first.configureCalls)
    XCTAssertEqual(0, second.configureCalls)
    XCTAssertEqual(1, third.configureCalls)
    XCTAssertEqual("third", session.configuration.httpAdditionalHeaders?["X-Marker"] as? String)

    // 2. Clearing with nil restores default configuration without invoking the cleared factory.
    TurboSessionManager.resetSharedForTesting()
    let cleared = MarkerFactory(marker: "cleared")
    try FlutterTurboFetchPlugin.setSessionFactory(cleared)
    try FlutterTurboFetchPlugin.setSessionFactory(nil)

    let defaultSession = try TurboSessionManager.shared.acquireSession()
    XCTAssertEqual(0, cleared.configureCalls)
    XCTAssertNil(defaultSession.configuration.httpAdditionalHeaders?["X-Marker"])
    XCTAssertNil(defaultSession.configuration.urlCache)
  }

  func testSetSessionFactory_throwsAlreadyInitializedAfterFirstSessionCreation() throws {
    struct NoopFactory: TurboURLSessionFactory {}

    let initialSession = try TurboSessionManager.shared.acquireSession()
    XCTAssertTrue(TurboSessionManager.shared.isInitialized)

    XCTAssertThrowsError(try FlutterTurboFetchPlugin.setSessionFactory(NoopFactory())) { error in
      XCTAssertEqual(TurboSessionFactoryError.alreadyInitialized, error as? TurboSessionFactoryError)
      XCTAssertFalse(error.localizedDescription.isEmpty)
    }

    XCTAssertThrowsError(try FlutterTurboFetchPlugin.setSessionFactory(nil)) { error in
      XCTAssertEqual(TurboSessionFactoryError.alreadyInitialized, error as? TurboSessionFactoryError)
    }

    let currentSession = try TurboSessionManager.shared.acquireSession()
    XCTAssertTrue(initialSession === currentSession)
  }

  func testSetSessionFactory_afterConfigureThrows_remainsUninitializedAndAllowsRecoveryThroughPlugin() throws {
    enum StartupError: Error, LocalizedError {
      case missingPinData

      var errorDescription: String? {
        return "Pinned certificate bundle missing"
      }
    }

    struct FailingStartupFactory: TurboURLSessionFactory {
      func configure(_ configuration: URLSessionConfiguration) throws {
        throw StartupError.missingPinData
      }
    }

    struct RecoveringMockFactory: TurboURLSessionFactory {
      func configure(_ configuration: URLSessionConfiguration) {
        configuration.protocolClasses = [MockURLProtocol.self]
      }
    }

    try FlutterTurboFetchPlugin.setSessionFactory(FailingStartupFactory())

    let plugin = FlutterTurboFetchPlugin()
    let failExp = expectation(description: "Failed startup request completes with unknown error")
    var failedResponse: TurboHttpResponse?
    plugin.executeRequest(request: createRequest(requestId: "plugin-fail-init")) { result in
      if case .success(let response) = result {
        failedResponse = response
      }
      failExp.fulfill()
    }
    wait(for: [failExp], timeout: 5.0)

    XCTAssertEqual("unknown", failedResponse?.errorCode)
    XCTAssertTrue(failedResponse?.errorMessage?.contains("Pinned certificate bundle missing") ?? false)
    XCTAssertFalse(TurboSessionManager.shared.isInitialized)

    // Because initialization failed, registering a replacement factory succeeds and recovers cleanly.
    MockURLProtocol.setHandler { request in
      let response = HTTPURLResponse(
        url: request.url!,
        statusCode: 200,
        httpVersion: "HTTP/2.0",
        headerFields: nil
      )!
      return (response, Data("recovered".utf8))
    }
    try FlutterTurboFetchPlugin.setSessionFactory(RecoveringMockFactory())

    let recoverExp = expectation(description: "Recovered plugin request completes")
    var recoveredResponse: TurboHttpResponse?
    plugin.executeRequest(request: createRequest(requestId: "plugin-recover-init")) { result in
      if case .success(let response) = result {
        recoveredResponse = response
      }
      recoverExp.fulfill()
    }
    wait(for: [recoverExp], timeout: 5.0)

    XCTAssertNil(recoveredResponse?.errorCode)
    XCTAssertEqual(200, recoveredResponse?.statusCode)
    XCTAssertEqual(Data("recovered".utf8), recoveredResponse?.body?.data)
    XCTAssertTrue(TurboSessionManager.shared.isInitialized)
  }

  func testSetSessionFactory_defaultProtocolExtensionAllowsPartialStructConformance() throws {
    struct ConfigureOnlyFactory: TurboURLSessionFactory {
      func configure(_ configuration: URLSessionConfiguration) {
        configuration.httpAdditionalHeaders = ["X-Partial": "configure-only"]
      }
    }

    struct ChallengeOnlyFactory: TurboURLSessionFactory {
      func handleAuthenticationChallenge(
        _ challenge: URLAuthenticationChallenge,
        for task: URLSessionTask,
        completionHandler: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void
      ) {
        completionHandler(.cancelAuthenticationChallenge, nil)
      }
    }

    func evaluateBasicChallenge(on session: URLSession) throws -> URLSession.AuthChallengeDisposition {
      let delegate = try XCTUnwrap(session.delegate as? URLSessionTaskDelegate)
      let task = session.dataTask(with: URL(string: "https://example.com/partial")!)
      let context = TurboTaskContext(
        followRedirects: true,
        allowBadCertificates: false,
        hasRequestBody: false
      )
      TurboSessionManager.shared.registerTask(task: task, context: context)
      defer {
        TurboSessionManager.shared.removeTask(for: task)
        task.cancel()
      }
      let protectionSpace = StubURLProtectionSpace(
        host: "example.com",
        port: 443,
        protocol: NSURLProtectionSpaceHTTPS,
        realm: nil,
        authenticationMethod: NSURLAuthenticationMethodHTTPBasic,
        serverTrust: nil
      )
      let challenge = URLAuthenticationChallenge(
        protectionSpace: protectionSpace,
        proposedCredential: nil,
        previousFailureCount: 0,
        failureResponse: nil,
        error: nil,
        sender: StubAuthenticationChallengeSender()
      )
      let exp = expectation(description: "Partial conformance challenge completion")
      var captured: URLSession.AuthChallengeDisposition?
      delegate.urlSession?(session, task: task, didReceive: challenge) { disposition, _ in
        captured = disposition
        exp.fulfill()
      }
      wait(for: [exp], timeout: 1.0)
      return try XCTUnwrap(captured)
    }

    try FlutterTurboFetchPlugin.setSessionFactory(ConfigureOnlyFactory())
    let configuredSession = try TurboSessionManager.shared.acquireSession()
    XCTAssertEqual(
      "configure-only",
      configuredSession.configuration.httpAdditionalHeaders?["X-Partial"] as? String
    )
    XCTAssertEqual(.performDefaultHandling, try evaluateBasicChallenge(on: configuredSession))

    TurboSessionManager.resetSharedForTesting()

    try FlutterTurboFetchPlugin.setSessionFactory(ChallengeOnlyFactory())
    let challengeOnlySession = try TurboSessionManager.shared.acquireSession()
    XCTAssertNil(challengeOnlySession.configuration.urlCache)
    XCTAssertFalse(challengeOnlySession.configuration.httpShouldSetCookies)
    XCTAssertEqual(.cancelAuthenticationChallenge, try evaluateBasicChallenge(on: challengeOnlySession))
  }

  func testDetach_rejectsSubsequentRequestsWithCancelOnMainThreadWithoutInitializingSession() {
    let fakeMessenger = FakeFlutterBinaryMessenger()
    let plugin = FlutterTurboFetchPlugin()

    TurboFetchHostApiSetup.setUp(binaryMessenger: fakeMessenger, api: plugin)
    plugin.detach(binaryMessenger: fakeMessenger)

    let exp = expectation(description: "Post-detach executeRequest returns cancel")
    var capturedResponse: TurboHttpResponse?
    var completedOnMainThread = false
    var callCount = 0

    // Even invalid parameters must return cancel after detach without running validation or session init.
    let invalidAfterDetach = TurboHttpRequest(
      requestId: "",
      url: "ftp://invalid.example.com",
      method: " GET ",
      headers: [:],
      body: nil,
      connectTimeoutMs: nil,
      receiveTimeoutMs: nil,
      sendTimeoutMs: nil,
      followRedirects: true,
      allowBadCertificates: false,
      maxResponseBytes: nil
    )

    plugin.executeRequest(request: invalidAfterDetach) { result in
      callCount += 1
      completedOnMainThread = Thread.isMainThread
      if case .success(let response) = result {
        capturedResponse = response
      }
      exp.fulfill()
    }

    wait(for: [exp], timeout: 5.0)
    XCTAssertEqual(1, callCount)
    XCTAssertTrue(completedOnMainThread)
    XCTAssertEqual("cancel", capturedResponse?.errorCode)
    XCTAssertFalse(TurboSessionManager.shared.isInitialized)
  }
}

private final class FakeFlutterBinaryMessenger: NSObject, FlutterBinaryMessenger {
  private(set) var registeredHandlers: [String: Bool] = [:]
  private var nextConnectionId: FlutterBinaryMessengerConnection = 1

  func send(onChannel channel: String, message: Data?) {}

  func send(
    onChannel channel: String,
    message: Data?,
    binaryReply callback: FlutterBinaryReply?
  ) {}

  func setMessageHandlerOnChannel(
    _ channel: String,
    binaryMessageHandler handler: FlutterBinaryMessageHandler?
  ) -> FlutterBinaryMessengerConnection {
    registeredHandlers[channel] = (handler != nil)
    let connection = nextConnectionId
    nextConnectionId += 1
    return connection
  }

  func cleanUpConnection(_ connection: FlutterBinaryMessengerConnection) {}
}

