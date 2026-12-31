import Foundation
import Security
import XCTest

@testable import flutter_turbo_fetch

final class TurboSessionManagerTest: XCTestCase {
  func testAcquireSession_reusesSingleSharedSessionWithCachelessConfigAndConcurrentQueue() throws {
    let manager = TurboSessionManager()
    defer { manager.resetForTesting() }

    XCTAssertFalse(manager.isInitialized)
    let session1 = try manager.acquireSession()
    XCTAssertTrue(manager.isInitialized)
    XCTAssertEqual(
      URLSessionConfiguration.default.httpMaximumConnectionsPerHost,
      session1.configuration.httpMaximumConnectionsPerHost
    )
    XCTAssertNil(session1.configuration.urlCache, "HTTP URLCache must be disabled")
    XCTAssertEqual(
      .reloadIgnoringLocalCacheData,
      session1.configuration.requestCachePolicy
    )
    XCTAssertFalse(session1.configuration.httpShouldSetCookies)
    XCTAssertNil(session1.configuration.httpCookieStorage)
    XCTAssertNil(session1.configuration.urlCredentialStorage)
    XCTAssertGreaterThan(
      session1.delegateQueue.maxConcurrentOperationCount,
      1,
      "delegateQueue must be concurrent rather than the default serial queue"
    )
    XCTAssertNotEqual(
      OperationQueue.defaultMaxConcurrentOperationCount,
      session1.delegateQueue.maxConcurrentOperationCount,
      "delegateQueue concurrency should be bounded"
    )

    // Repeated acquisition reuses the same URLSession instance
    let session2 = try manager.acquireSession()
    XCTAssertTrue(session1 === session2)
  }

  func testDispatchTimerScheduler_firesAndCancelsSafelyAndIdempotently() {
    let scheduler = DispatchTurboTimerScheduler(label: "test.turbo.timer.scheduler")

    // 1. Scheduled timer fires
    let firedExp = expectation(description: "DispatchSourceTimer fires")
    let fireHandle = scheduler.schedule(afterMs: 15) {
      firedExp.fulfill()
    }
    wait(for: [firedExp], timeout: 2.0)
    // Cancelling an already-fired timer must be a safe no-op
    fireHandle.cancel()

    // 2. Cancelled timer does not fire, and repeated cancel is idempotent
    var cancelledTimerFired = false
    let cancelHandle = scheduler.schedule(afterMs: 20) {
      cancelledTimerFired = true
    }
    cancelHandle.cancel()
    cancelHandle.cancel()

    let waitExp = expectation(description: "Wait past cancelled timer deadline")
    let waitHandle = scheduler.schedule(afterMs: 60) {
      waitExp.fulfill()
    }
    wait(for: [waitExp], timeout: 2.0)
    waitHandle.cancel()
    XCTAssertFalse(cancelledTimerFired, "Cancelled timer must never fire")
  }

  func testDispatchTimerScheduler_clampsInt64MaxDelayWithoutImmediateFireOrCrash() {
    let scheduler = DispatchTurboTimerScheduler(label: "test.turbo.timer.overflow")
    var firedPrematurely = false
    let extremeHandle = scheduler.schedule(afterMs: Int64.max) {
      firedPrematurely = true
    }
    defer { extremeHandle.cancel() }

    let waitExp = expectation(description: "Ensure Int64.max timer does not fire prematurely")
    let waitHandle = scheduler.schedule(afterMs: 40) {
      waitExp.fulfill()
    }
    wait(for: [waitExp], timeout: 2.0)
    waitHandle.cancel()
    XCTAssertFalse(firedPrematurely, "Int64.max delay must be safely clamped without overflow fire")
  }

  func testTaskContext_withSynchronouslyFiringScheduler_doesNotDeadlockAndTimesOutCleanly() {
    final class SyncFiringTimerScheduler: TurboTimerScheduler {
      private final class NoopHandle: TurboTimerHandle {
        func cancel() {}
      }

      func schedule(afterMs delayMs: Int64, execute work: @escaping () -> Void) -> TurboTimerHandle {
        // Fires synchronously on the caller's thread to verify non-reentrant locks are never held
        // across scheduler invocations.
        work()
        return NoopHandle()
      }
    }

    let scheduler = SyncFiringTimerScheduler()
    let delegate = TurboSessionTaskDelegate(timerScheduler: scheduler)
    let session = URLSession(configuration: .ephemeral)
    defer {
      delegate.removeAll()
      session.invalidateAndCancel()
    }

    let url = URL(string: "https://example.com/sync-fire")!

    // 1. Synchronous connect timeout inside startTimers must not deadlock
    let task1 = session.dataTask(with: url)
    let ctx1 = delegate.registerTask(
      task: task1,
      followRedirects: true,
      allowBadCertificates: false,
      hasRequestBody: false,
      connectTimeoutMs: 500,
      sendTimeoutMs: nil,
      receiveTimeoutMs: 1_000
    )
    ctx1.startTimers(for: task1)
    let snap1 = delegate.removeTask(for: task1)
    XCTAssertEqual("connectionTimeout", snap1?.timedOutErrorCode)
    XCTAssertEqual(500, snap1?.timedOutTimeoutMs)

    // 2. Synchronous receive timeout inside handleRedirectReceived must not deadlock
    let task2 = session.dataTask(with: url)
    let ctx2 = delegate.registerTask(
      task: task2,
      followRedirects: true,
      allowBadCertificates: false,
      hasRequestBody: true,
      connectTimeoutMs: nil,
      sendTimeoutMs: nil,
      receiveTimeoutMs: 750
    )
    ctx2.handleRedirectReceived(for: task2)
    let snap2 = delegate.removeTask(for: task2)
    XCTAssertEqual("receiveTimeout", snap2?.timedOutErrorCode)
    XCTAssertEqual(750, snap2?.timedOutTimeoutMs)
  }

  func testSetSessionFactory_customizesDefaultEphemeralConfigurationInPlace() throws {
    final class CustomizingFactory: TurboURLSessionFactory {
      var receivedUrlCacheWasNil = false
      var receivedCachePolicy: URLRequest.CachePolicy?
      var receivedShouldSetCookies = true
      var receivedCookieStorageWasNil = false
      var receivedCredentialStorageWasNil = false

      func configure(_ configuration: URLSessionConfiguration) {
        receivedUrlCacheWasNil = (configuration.urlCache == nil)
        receivedCachePolicy = configuration.requestCachePolicy
        receivedShouldSetCookies = configuration.httpShouldSetCookies
        receivedCookieStorageWasNil = (configuration.httpCookieStorage == nil)
        receivedCredentialStorageWasNil = (configuration.urlCredentialStorage == nil)

        configuration.httpAdditionalHeaders = ["X-Custom-Agent": "turbo-test"]
        configuration.httpMaximumConnectionsPerHost = 12
      }
    }

    let manager = TurboSessionManager()
    defer { manager.resetForTesting() }

    let factory = CustomizingFactory()
    try manager.setSessionFactory(factory)
    XCTAssertFalse(manager.isInitialized)

    let session = try manager.acquireSession()
    XCTAssertTrue(manager.isInitialized)
    XCTAssertTrue(factory.receivedUrlCacheWasNil)
    XCTAssertEqual(.reloadIgnoringLocalCacheData, factory.receivedCachePolicy)
    XCTAssertFalse(factory.receivedShouldSetCookies)
    XCTAssertTrue(factory.receivedCookieStorageWasNil)
    XCTAssertTrue(factory.receivedCredentialStorageWasNil)

    // Customized fields are reflected while untouched defaults remain intact
    XCTAssertEqual(
      "turbo-test",
      session.configuration.httpAdditionalHeaders?["X-Custom-Agent"] as? String
    )
    XCTAssertEqual(12, session.configuration.httpMaximumConnectionsPerHost)
    XCTAssertNil(session.configuration.urlCache)
    XCTAssertFalse(session.configuration.httpShouldSetCookies)
  }

  func testAcquireSession_whenConfigureThrows_keepsUninitializedAndAllowsRecovery() throws {
    enum TestFactoryError: Error, Equatable {
      case certificateLoadFailed
    }

    struct FailingFactory: TurboURLSessionFactory {
      func configure(_ configuration: URLSessionConfiguration) throws {
        throw TestFactoryError.certificateLoadFailed
      }
    }

    struct SucceedingFactory: TurboURLSessionFactory {
      func configure(_ configuration: URLSessionConfiguration) {
        configuration.httpAdditionalHeaders = ["X-Recovered": "yes"]
      }
    }

    let manager = TurboSessionManager()
    defer { manager.resetForTesting() }

    try manager.setSessionFactory(FailingFactory())
    XCTAssertThrowsError(try manager.acquireSession()) { error in
      XCTAssertEqual(TestFactoryError.certificateLoadFailed, error as? TestFactoryError)
    }
    XCTAssertFalse(
      manager.isInitialized,
      "Failed configure(_:) must leave the session uninitialized"
    )

    // Re-registering a working factory after a failed initialization must succeed
    try manager.setSessionFactory(SucceedingFactory())
    let session = try manager.acquireSession()
    XCTAssertTrue(manager.isInitialized)
    XCTAssertEqual("yes", session.configuration.httpAdditionalHeaders?["X-Recovered"] as? String)
  }

  func testAcquireSession_reentrantSetSessionFactoryInsideConfigure_throwsAlreadyInitializedWithoutDeadlock() throws {
    final class ReentrantFactory: TurboURLSessionFactory {
      unowned let manager: TurboSessionManager
      var reentrantError: Error?

      init(manager: TurboSessionManager) {
        self.manager = manager
      }

      func configure(_ configuration: URLSessionConfiguration) {
        do {
          try manager.setSessionFactory(nil)
        } catch {
          reentrantError = error
        }
      }
    }

    let manager = TurboSessionManager()
    defer { manager.resetForTesting() }

    let factory = ReentrantFactory(manager: manager)
    try manager.setSessionFactory(factory)

    _ = try manager.acquireSession()
    XCTAssertEqual(
      TurboSessionFactoryError.alreadyInitialized,
      factory.reentrantError as? TurboSessionFactoryError
    )
  }

  func testAcquireSession_concurrentFirstAccess_invokesConfigureExactlyOnce() throws {
    final class CountingFactory: TurboURLSessionFactory {
      private let lock = NSLock()
      private var _count = 0

      var count: Int {
        lock.lock()
        defer { lock.unlock() }
        return _count
      }

      func configure(_ configuration: URLSessionConfiguration) {
        lock.lock()
        _count += 1
        lock.unlock()
      }
    }

    let manager = TurboSessionManager()
    defer { manager.resetForTesting() }

    let factory = CountingFactory()
    try manager.setSessionFactory(factory)

    let workerCount = 8
    let concurrentQueue = DispatchQueue(
      label: "test.flutter_turbo_fetch.concurrent_init",
      attributes: .concurrent
    )
    let readySemaphore = DispatchSemaphore(value: 0)
    let startGate = DispatchSemaphore(value: 0)
    let doneGroup = DispatchGroup()

    let sessionsLock = NSLock()
    var acquiredSessions: [URLSession] = []
    var releasedWorkers = 0
    defer {
      while releasedWorkers < workerCount {
        startGate.signal()
        releasedWorkers += 1
      }
    }

    for _ in 0..<workerCount {
      doneGroup.enter()
      concurrentQueue.async {
        readySemaphore.signal()
        startGate.wait()
        if let session = try? manager.acquireSession() {
          sessionsLock.lock()
          acquiredSessions.append(session)
          sessionsLock.unlock()
        }
        doneGroup.leave()
      }
    }

    for _ in 0..<workerCount {
      XCTAssertEqual(.success, readySemaphore.wait(timeout: .now() + 5.0))
    }
    while releasedWorkers < workerCount {
      startGate.signal()
      releasedWorkers += 1
    }
    XCTAssertEqual(.success, doneGroup.wait(timeout: .now() + 5.0))

    XCTAssertEqual(1, factory.count, "configure(_:) must run strictly once under concurrent first access")
    XCTAssertEqual(workerCount, acquiredSessions.count)
    let first = try XCTUnwrap(acquiredSessions.first)
    for session in acquiredSessions {
      XCTAssertTrue(first === session, "All callers must receive the single shared URLSession")
    }
  }

  func testAcquireSession_wiresRegisteredFactoryToSessionDelegateForAuthChallenges() throws {
    final class WiredChallengeFactory: TurboURLSessionFactory {
      var challengeCount = 0

      func handleAuthenticationChallenge(
        _ challenge: URLAuthenticationChallenge,
        for task: URLSessionTask,
        completionHandler: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void
      ) {
        challengeCount += 1
        completionHandler(.cancelAuthenticationChallenge, nil)
      }
    }

    let manager = TurboSessionManager()
    defer { manager.resetForTesting() }

    let factory = WiredChallengeFactory()
    try manager.setSessionFactory(factory)

    let session = try manager.acquireSession()
    let taskDelegate = try XCTUnwrap(session.delegate as? URLSessionTaskDelegate)

    let url = URL(string: "https://test.example.local/wired")!
    let task = session.dataTask(with: url)
    let context = TurboTaskContext(
      followRedirects: true,
      allowBadCertificates: false,
      hasRequestBody: false
    )
    manager.registerTask(task: task, context: context)
    defer {
      manager.removeTask(for: task)
      task.cancel()
    }

    let serverTrust = try createTestServerTrust(host: "test.example.local")
    let protectionSpace = StubURLProtectionSpace(
      host: "test.example.local",
      port: 443,
      protocol: NSURLProtectionSpaceHTTPS,
      realm: nil,
      authenticationMethod: NSURLAuthenticationMethodServerTrust,
      serverTrust: serverTrust
    )
    let challenge = URLAuthenticationChallenge(
      protectionSpace: protectionSpace,
      proposedCredential: nil,
      previousFailureCount: 0,
      failureResponse: nil,
      error: nil,
      sender: StubAuthenticationChallengeSender()
    )

    let exp = expectation(description: "Wired session delegate handles challenge via factory")
    var capturedDisposition: URLSession.AuthChallengeDisposition?
    taskDelegate.urlSession?(session, task: task, didReceive: challenge) { disposition, _ in
      capturedDisposition = disposition
      exp.fulfill()
    }
    wait(for: [exp], timeout: 1.0)

    XCTAssertEqual(1, factory.challengeCount)
    XCTAssertEqual(.cancelAuthenticationChallenge, capturedDisposition)
  }

  func testTaskContext_usesObjectIdentifierToPreventCrossSessionTaskIdCollision() {
    let delegate = TurboSessionTaskDelegate()
    let sessionA = URLSession(configuration: .ephemeral)
    let sessionB = URLSession(configuration: .ephemeral)
    defer {
      delegate.removeAll()
      sessionA.invalidateAndCancel()
      sessionB.invalidateAndCancel()
    }

    let url = URL(string: "https://example.com/test")!
    let taskA = sessionA.dataTask(with: url)
    let taskB = sessionB.dataTask(with: url)
    XCTAssertEqual(taskA.taskIdentifier, taskB.taskIdentifier)

    delegate.registerTask(
      task: taskA,
      followRedirects: false,
      allowBadCertificates: false,
      hasRequestBody: false,
      connectTimeoutMs: nil,
      sendTimeoutMs: nil,
      receiveTimeoutMs: nil
    )
    delegate.registerTask(
      task: taskB,
      followRedirects: true,
      allowBadCertificates: true,
      hasRequestBody: false,
      connectTimeoutMs: nil,
      sendTimeoutMs: nil,
      receiveTimeoutMs: nil
    )

    let contextA = delegate.removeTask(for: taskA)
    let contextB = delegate.removeTask(for: taskB)

    XCTAssertNotNil(contextA)
    XCTAssertNotNil(contextB)
    XCTAssertEqual(false, contextA?.followRedirects)
    XCTAssertEqual(false, contextA?.allowBadCertificates)
    XCTAssertEqual(true, contextB?.followRedirects)
    XCTAssertEqual(true, contextB?.allowBadCertificates)

    taskA.cancel()
    taskB.cancel()
  }

  func testDelegate_willPerformHTTPRedirection_respectsFollowRedirectsPolicyAndAllowedSchemes() {
    let delegate = TurboSessionTaskDelegate()
    let session = URLSession(configuration: .ephemeral)
    defer {
      delegate.removeAll()
      session.invalidateAndCancel()
    }

    let originalUrl = URL(string: "https://example.com/start")!
    let redirectUrl = URL(string: "https://example.com/redirected")!
    let httpResponse = HTTPURLResponse(
      url: originalUrl,
      statusCode: 302,
      httpVersion: "HTTP/2.0",
      headerFields: ["Location": redirectUrl.absoluteString]
    )!
    let redirectRequest = URLRequest(url: redirectUrl)

    func evaluateRedirect(
      for task: URLSessionTask,
      newRequest: URLRequest = redirectRequest
    ) -> URLRequest? {
      let exp = expectation(description: "Redirect completion invoked")
      var result: URLRequest?
      var callCount = 0
      delegate.urlSession(
        session,
        task: task,
        willPerformHTTPRedirection: httpResponse,
        newRequest: newRequest
      ) { nextRequest in
        callCount += 1
        result = nextRequest
        exp.fulfill()
      }
      wait(for: [exp], timeout: 1.0)
      XCTAssertEqual(1, callCount, "Redirect completion handler must be called once")
      return result
    }

    let noRedirectTask = session.dataTask(with: originalUrl)
    delegate.registerTask(
      task: noRedirectTask,
      followRedirects: false,
      allowBadCertificates: false,
      hasRequestBody: false,
      connectTimeoutMs: nil,
      sendTimeoutMs: nil,
      receiveTimeoutMs: nil
    )
    XCTAssertNil(evaluateRedirect(for: noRedirectTask))

    let followRedirectTask = session.dataTask(with: originalUrl)
    delegate.registerTask(
      task: followRedirectTask,
      followRedirects: true,
      allowBadCertificates: false,
      hasRequestBody: false,
      connectTimeoutMs: nil,
      sendTimeoutMs: nil,
      receiveTimeoutMs: nil
    )
    XCTAssertEqual(redirectUrl, evaluateRedirect(for: followRedirectTask)?.url)

    // Non-HTTP(S) redirect targets must be rejected even when followRedirects == true
    let fileRedirectRequest = URLRequest(url: URL(string: "file:///etc/passwd")!)
    XCTAssertNil(evaluateRedirect(for: followRedirectTask, newRequest: fileRedirectRequest))

    let ftpRedirectRequest = URLRequest(url: URL(string: "ftp://example.com/file")!)
    XCTAssertNil(evaluateRedirect(for: followRedirectTask, newRequest: ftpRedirectRequest))

    // Unregistered or already-removed tasks must fail closed and refuse redirects
    let unregisteredTask = session.dataTask(with: originalUrl)
    XCTAssertNil(evaluateRedirect(for: unregisteredTask))

    noRedirectTask.cancel()
    followRedirectTask.cancel()
    unregisteredTask.cancel()
  }

  func testDelegate_willPerformHTTPRedirection_cancelsConnectAndSendTimersAndArmsReceiveTimer() {
    let scheduler = FakeTurboTimerScheduler()
    let delegate = TurboSessionTaskDelegate(timerScheduler: scheduler)
    let session = URLSession(configuration: .ephemeral)
    defer {
      delegate.removeAll()
      session.invalidateAndCancel()
    }

    let originalUrl = URL(string: "https://example.com/upload")!
    let redirectUrl = URL(string: "https://example.com/next")!
    let httpResponse = HTTPURLResponse(
      url: originalUrl,
      statusCode: 307,
      httpVersion: "HTTP/2.0",
      headerFields: ["Location": redirectUrl.absoluteString]
    )!

    let task = session.dataTask(with: originalUrl)
    let context = delegate.registerTask(
      task: task,
      followRedirects: true,
      allowBadCertificates: false,
      hasRequestBody: true,
      connectTimeoutMs: 5_000,
      sendTimeoutMs: 5_000,
      receiveTimeoutMs: 5_000
    )
    context.startTimers(for: task)

    XCTAssertEqual(
      TurboTaskTimerSnapshot(
        isBodySendCompleted: false,
        hasConnectTimer: true,
        hasSendTimer: true,
        hasReceiveTimer: false
      ),
      delegate.taskTimerSnapshot(for: task)
    )

    let exp = expectation(description: "Redirect callback")
    var redirectReq = URLRequest(url: redirectUrl)
    redirectReq.httpMethod = "POST"
    redirectReq.httpBody = Data("re-sent-body".utf8)
    delegate.urlSession(
      session,
      task: task,
      willPerformHTTPRedirection: httpResponse,
      newRequest: redirectReq
    ) { nextRequest in
      XCTAssertEqual(redirectUrl, nextRequest?.url)
      exp.fulfill()
    }
    wait(for: [exp], timeout: 1.0)

    // Following a 307 redirect with a request body re-arms connect and send timers for the new hop.
    XCTAssertEqual(
      TurboTaskTimerSnapshot(
        isBodySendCompleted: false,
        hasConnectTimer: true,
        hasSendTimer: true,
        hasReceiveTimer: false
      ),
      delegate.taskTimerSnapshot(for: task)
    )

    // Following a 308 redirect where CFNetwork omits httpBody on newRequest still preserves
    // body-send timers based on 307/308 status code and prior hop's request body.
    let status308Response = HTTPURLResponse(
      url: redirectUrl,
      statusCode: 308,
      httpVersion: "HTTP/2.0",
      headerFields: ["Location": "https://example.com/hop308"]
    )!
    let hop308Url = URL(string: "https://example.com/hop308")!
    let exp308 = expectation(description: "308 redirect callback without explicit httpBody")
    var hop308Req = URLRequest(url: hop308Url)
    hop308Req.httpMethod = "POST"
    // Intentionally leave hop308Req.httpBody == nil to verify status-based body preservation.
    delegate.urlSession(
      session,
      task: task,
      willPerformHTTPRedirection: status308Response,
      newRequest: hop308Req
    ) { nextRequest in
      XCTAssertEqual(hop308Url, nextRequest?.url)
      exp308.fulfill()
    }
    wait(for: [exp308], timeout: 1.0)

    XCTAssertEqual(
      TurboTaskTimerSnapshot(
        isBodySendCompleted: false,
        hasConnectTimer: true,
        hasSendTimer: true,
        hasReceiveTimer: false
      ),
      delegate.taskTimerSnapshot(for: task)
    )

    // Following a 302 redirect without a request body re-arms connect and receive timers for the new hop.
    let getRedirectResponse = HTTPURLResponse(
      url: redirectUrl,
      statusCode: 302,
      httpVersion: "HTTP/2.0",
      headerFields: ["Location": "https://example.com/final"]
    )!
    let getRedirectUrl = URL(string: "https://example.com/final")!
    let getExp = expectation(description: "GET redirect callback")
    delegate.urlSession(
      session,
      task: task,
      willPerformHTTPRedirection: getRedirectResponse,
      newRequest: URLRequest(url: getRedirectUrl)
    ) { nextRequest in
      XCTAssertEqual(getRedirectUrl, nextRequest?.url)
      getExp.fulfill()
    }
    wait(for: [getExp], timeout: 1.0)

    XCTAssertEqual(
      TurboTaskTimerSnapshot(
        isBodySendCompleted: true,
        hasConnectTimer: true,
        hasSendTimer: false,
        hasReceiveTimer: true
      ),
      delegate.taskTimerSnapshot(for: task)
    )

    // Stopping redirect (non-http/https scheme) disarms connect/send and keeps only receive timer.
    let blockedExp = expectation(description: "Blocked redirect callback")
    delegate.urlSession(
      session,
      task: task,
      willPerformHTTPRedirection: getRedirectResponse,
      newRequest: URLRequest(url: URL(string: "ftp://example.com/blocked")!)
    ) { nextRequest in
      XCTAssertNil(nextRequest)
      blockedExp.fulfill()
    }
    wait(for: [blockedExp], timeout: 1.0)

    XCTAssertEqual(
      TurboTaskTimerSnapshot(
        isBodySendCompleted: true,
        hasConnectTimer: false,
        hasSendTimer: false,
        hasReceiveTimer: true
      ),
      delegate.taskTimerSnapshot(for: task)
    )

    task.cancel()
  }

  func testDelegate_willPerformHTTPRedirection_nonFollowAndFinishedTasksDoNotRearmConnect() {
    let scheduler = FakeTurboTimerScheduler()
    let delegate = TurboSessionTaskDelegate(timerScheduler: scheduler)
    let session = URLSession(configuration: .ephemeral)
    defer {
      delegate.removeAll()
      session.invalidateAndCancel()
    }

    let originalUrl = URL(string: "https://example.com/start")!
    let redirectUrl = URL(string: "https://example.com/next")!
    let httpResponse = HTTPURLResponse(
      url: originalUrl,
      statusCode: 302,
      httpVersion: "HTTP/2.0",
      headerFields: ["Location": redirectUrl.absoluteString]
    )!

    // 1. followRedirects == false: disarms connect/send and arms receive for the 3xx response body.
    let noFollowTask = session.dataTask(with: originalUrl)
    let noFollowCtx = delegate.registerTask(
      task: noFollowTask,
      followRedirects: false,
      allowBadCertificates: false,
      hasRequestBody: true,
      connectTimeoutMs: 5_000,
      sendTimeoutMs: 5_000,
      receiveTimeoutMs: 5_000
    )
    noFollowCtx.startTimers(for: noFollowTask)

    let noFollowExp = expectation(description: "Non-follow redirect callback")
    delegate.urlSession(
      session,
      task: noFollowTask,
      willPerformHTTPRedirection: httpResponse,
      newRequest: URLRequest(url: redirectUrl)
    ) { nextRequest in
      XCTAssertNil(nextRequest)
      noFollowExp.fulfill()
    }
    wait(for: [noFollowExp], timeout: 1.0)

    XCTAssertEqual(
      TurboTaskTimerSnapshot(
        isBodySendCompleted: true,
        hasConnectTimer: false,
        hasSendTimer: false,
        hasReceiveTimer: true
      ),
      delegate.taskTimerSnapshot(for: noFollowTask)
    )

    // 2. Removed/finished task must fail closed and must not re-arm any timers.
    delegate.removeTask(for: noFollowTask)
    XCTAssertEqual(0, scheduler.activeCount)

    let finishedExp = expectation(description: "Finished task redirect callback")
    delegate.urlSession(
      session,
      task: noFollowTask,
      willPerformHTTPRedirection: httpResponse,
      newRequest: URLRequest(url: redirectUrl)
    ) { nextRequest in
      XCTAssertNil(nextRequest)
      finishedExp.fulfill()
    }
    wait(for: [finishedExp], timeout: 1.0)
    XCTAssertEqual(0, scheduler.activeCount)

    noFollowTask.cancel()
  }

  func testDelegate_didReceiveChallenge_respectsAllowBadCertificatesPolicy() throws {
    let delegate = TurboSessionTaskDelegate()
    let session = URLSession(configuration: .ephemeral)
    defer {
      delegate.removeAll()
      session.invalidateAndCancel()
    }

    let url = URL(string: "https://test.example.local/resource")!
    let serverTrust = try createTestServerTrust(host: "test.example.local")
    let challengeSender = StubAuthenticationChallengeSender()

    func evaluateChallenge(
      task: URLSessionTask,
      authenticationMethod: String,
      trust: SecTrust?
    ) -> (URLSession.AuthChallengeDisposition, URLCredential?) {
      let protectionSpace = StubURLProtectionSpace(
        host: "test.example.local",
        port: 443,
        protocol: NSURLProtectionSpaceHTTPS,
        realm: nil,
        authenticationMethod: authenticationMethod,
        serverTrust: trust
      )
      let challenge = URLAuthenticationChallenge(
        protectionSpace: protectionSpace,
        proposedCredential: nil,
        previousFailureCount: 0,
        failureResponse: nil,
        error: nil,
        sender: challengeSender
      )
      let exp = expectation(description: "Auth challenge completion invoked")
      var capturedDisposition: URLSession.AuthChallengeDisposition?
      var capturedCredential: URLCredential?
      var callCount = 0
      delegate.urlSession(session, task: task, didReceive: challenge) { disposition, credential in
        callCount += 1
        capturedDisposition = disposition
        capturedCredential = credential
        exp.fulfill()
      }
      wait(for: [exp], timeout: 1.0)
      XCTAssertEqual(1, callCount, "Challenge completion handler must be called once")
      return (capturedDisposition!, capturedCredential)
    }

    // 1. allowBadCertificates = true + ServerTrust + non-nil SecTrust -> .useCredential
    let allowTask = session.dataTask(with: url)
    delegate.registerTask(
      task: allowTask,
      followRedirects: true,
      allowBadCertificates: true,
      hasRequestBody: false,
      connectTimeoutMs: nil,
      sendTimeoutMs: nil,
      receiveTimeoutMs: nil
    )
    let allowedResult = evaluateChallenge(
      task: allowTask,
      authenticationMethod: NSURLAuthenticationMethodServerTrust,
      trust: serverTrust
    )
    XCTAssertEqual(.useCredential, allowedResult.0)
    XCTAssertNotNil(allowedResult.1)

    // 2. allowBadCertificates = true + non-ServerTrust method -> .performDefaultHandling
    let nonTrustResult = evaluateChallenge(
      task: allowTask,
      authenticationMethod: NSURLAuthenticationMethodHTTPBasic,
      trust: nil
    )
    XCTAssertEqual(.performDefaultHandling, nonTrustResult.0)
    XCTAssertNil(nonTrustResult.1)

    // 3. allowBadCertificates = true + ServerTrust + nil SecTrust -> .performDefaultHandling
    let nilTrustResult = evaluateChallenge(
      task: allowTask,
      authenticationMethod: NSURLAuthenticationMethodServerTrust,
      trust: nil
    )
    XCTAssertEqual(.performDefaultHandling, nilTrustResult.0)
    XCTAssertNil(nilTrustResult.1)

    // 4. allowBadCertificates = false + ServerTrust + non-nil SecTrust -> .performDefaultHandling
    let strictTask = session.dataTask(with: url)
    delegate.registerTask(
      task: strictTask,
      followRedirects: true,
      allowBadCertificates: false,
      hasRequestBody: false,
      connectTimeoutMs: nil,
      sendTimeoutMs: nil,
      receiveTimeoutMs: nil
    )
    let strictResult = evaluateChallenge(
      task: strictTask,
      authenticationMethod: NSURLAuthenticationMethodServerTrust,
      trust: serverTrust
    )
    XCTAssertEqual(.performDefaultHandling, strictResult.0)
    XCTAssertNil(strictResult.1)

    // 5. Unregistered task fails closed with .cancelAuthenticationChallenge
    let unregisteredTask = session.dataTask(with: url)
    let unregisteredResult = evaluateChallenge(
      task: unregisteredTask,
      authenticationMethod: NSURLAuthenticationMethodServerTrust,
      trust: serverTrust
    )
    XCTAssertEqual(.cancelAuthenticationChallenge, unregisteredResult.0)
    XCTAssertNil(unregisteredResult.1)

    allowTask.cancel()
    strictTask.cancel()
    unregisteredTask.cancel()
  }

  func testDelegate_didReceiveChallenge_delegatesToCustomFactoryAndPrioritizesDeprecatedAllowBadCertificates() throws {
    final class CustomChallengeFactory: TurboURLSessionFactory {
      var callCount = 0
      var lastMethod: String?
      var lastTask: URLSessionTask?
      var dispositionToReturn: URLSession.AuthChallengeDisposition = .cancelAuthenticationChallenge
      var credentialToReturn: URLCredential?

      func handleAuthenticationChallenge(
        _ challenge: URLAuthenticationChallenge,
        for task: URLSessionTask,
        completionHandler: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void
      ) {
        callCount += 1
        lastMethod = challenge.protectionSpace.authenticationMethod
        lastTask = task
        completionHandler(dispositionToReturn, credentialToReturn)
      }
    }

    let factory = CustomChallengeFactory()
    let delegate = TurboSessionTaskDelegate(sessionFactory: factory)
    let session = URLSession(configuration: .ephemeral)
    defer {
      delegate.removeAll()
      session.invalidateAndCancel()
    }

    let url = URL(string: "https://test.example.local/pinning")!
    let serverTrust = try createTestServerTrust(host: "test.example.local")
    let challengeSender = StubAuthenticationChallengeSender()

    func evaluateChallenge(
      on targetDelegate: TurboSessionTaskDelegate,
      task: URLSessionTask,
      authenticationMethod: String,
      trust: SecTrust?
    ) -> (URLSession.AuthChallengeDisposition, URLCredential?) {
      let protectionSpace = StubURLProtectionSpace(
        host: "test.example.local",
        port: 443,
        protocol: NSURLProtectionSpaceHTTPS,
        realm: nil,
        authenticationMethod: authenticationMethod,
        serverTrust: trust
      )
      let challenge = URLAuthenticationChallenge(
        protectionSpace: protectionSpace,
        proposedCredential: nil,
        previousFailureCount: 0,
        failureResponse: nil,
        error: nil,
        sender: challengeSender
      )
      let exp = expectation(description: "Custom auth challenge completion invoked")
      var capturedDisposition: URLSession.AuthChallengeDisposition?
      var capturedCredential: URLCredential?
      var completions = 0
      targetDelegate.urlSession(session, task: task, didReceive: challenge) { disposition, credential in
        completions += 1
        capturedDisposition = disposition
        capturedCredential = credential
        exp.fulfill()
      }
      wait(for: [exp], timeout: 1.0)
      XCTAssertEqual(1, completions, "Challenge completion handler must be called once")
      return (capturedDisposition!, capturedCredential)
    }

    // 1. allowBadCertificates = false + ServerTrust -> delegates to factory
    let strictTask = session.dataTask(with: url)
    delegate.registerTask(
      task: strictTask,
      followRedirects: true,
      allowBadCertificates: false,
      hasRequestBody: false,
      connectTimeoutMs: nil,
      sendTimeoutMs: nil,
      receiveTimeoutMs: nil
    )
    let strictResult = evaluateChallenge(
      on: delegate,
      task: strictTask,
      authenticationMethod: NSURLAuthenticationMethodServerTrust,
      trust: serverTrust
    )
    XCTAssertEqual(.cancelAuthenticationChallenge, strictResult.0)
    XCTAssertNil(strictResult.1)
    XCTAssertEqual(1, factory.callCount)
    XCTAssertEqual(NSURLAuthenticationMethodServerTrust, factory.lastMethod)
    XCTAssertTrue(factory.lastTask === strictTask)

    // 2. Deprecated allowBadCertificates = true + ServerTrust + non-nil SecTrust -> prioritizes .useCredential
    let allowTask = session.dataTask(with: url)
    delegate.registerTask(
      task: allowTask,
      followRedirects: true,
      allowBadCertificates: true,
      hasRequestBody: false,
      connectTimeoutMs: nil,
      sendTimeoutMs: nil,
      receiveTimeoutMs: nil
    )
    let allowResult = evaluateChallenge(
      on: delegate,
      task: allowTask,
      authenticationMethod: NSURLAuthenticationMethodServerTrust,
      trust: serverTrust
    )
    XCTAssertEqual(.useCredential, allowResult.0)
    XCTAssertNotNil(allowResult.1)
    XCTAssertEqual(1, factory.callCount, "Deprecated allowBadCertificates must bypass factory for ServerTrust")

    // 3. allowBadCertificates = true + non-ServerTrust method -> delegates to factory
    let basicCredential = URLCredential(user: "user", password: "secret", persistence: .none)
    factory.dispositionToReturn = .useCredential
    factory.credentialToReturn = basicCredential
    let basicResult = evaluateChallenge(
      on: delegate,
      task: allowTask,
      authenticationMethod: NSURLAuthenticationMethodHTTPBasic,
      trust: nil
    )
    XCTAssertEqual(.useCredential, basicResult.0)
    XCTAssertEqual(basicCredential, basicResult.1)
    XCTAssertEqual(2, factory.callCount)
    XCTAssertEqual(NSURLAuthenticationMethodHTTPBasic, factory.lastMethod)

    // 4. allowBadCertificates = true + ServerTrust + nil SecTrust -> delegates to factory
    factory.dispositionToReturn = .rejectProtectionSpace
    factory.credentialToReturn = nil
    let nilTrustResult = evaluateChallenge(
      on: delegate,
      task: allowTask,
      authenticationMethod: NSURLAuthenticationMethodServerTrust,
      trust: nil
    )
    XCTAssertEqual(.rejectProtectionSpace, nilTrustResult.0)
    XCTAssertEqual(3, factory.callCount)

    // 5. Unregistered or removed (cancelled) task must NOT invoke factory and must cancel challenge
    factory.dispositionToReturn = .performDefaultHandling
    let unregisteredTask = session.dataTask(with: url)
    let unregisteredResult = evaluateChallenge(
      on: delegate,
      task: unregisteredTask,
      authenticationMethod: NSURLAuthenticationMethodServerTrust,
      trust: serverTrust
    )
    XCTAssertEqual(.cancelAuthenticationChallenge, unregisteredResult.0)
    XCTAssertNil(unregisteredResult.1)
    XCTAssertEqual(3, factory.callCount, "Factory must not be invoked for unregistered tasks")

    let removedTask = session.dataTask(with: url)
    delegate.registerTask(
      task: removedTask,
      followRedirects: true,
      allowBadCertificates: true,
      hasRequestBody: false,
      connectTimeoutMs: nil,
      sendTimeoutMs: nil,
      receiveTimeoutMs: nil
    )
    delegate.removeTask(for: removedTask)
    let removedResult = evaluateChallenge(
      on: delegate,
      task: removedTask,
      authenticationMethod: NSURLAuthenticationMethodServerTrust,
      trust: serverTrust
    )
    XCTAssertEqual(.cancelAuthenticationChallenge, removedResult.0)
    XCTAssertNil(removedResult.1)
    XCTAssertEqual(3, factory.callCount, "Factory and allowBadCertificates must not run for removed tasks")
    removedTask.cancel()

    // 6. Factory relying on default protocol extension -> .performDefaultHandling
    struct DefaultChallengeFactory: TurboURLSessionFactory {}
    let defaultFactoryDelegate = TurboSessionTaskDelegate(sessionFactory: DefaultChallengeFactory())
    defaultFactoryDelegate.registerTask(
      task: strictTask,
      followRedirects: true,
      allowBadCertificates: false,
      hasRequestBody: false,
      connectTimeoutMs: nil,
      sendTimeoutMs: nil,
      receiveTimeoutMs: nil
    )
    let defaultResult = evaluateChallenge(
      on: defaultFactoryDelegate,
      task: strictTask,
      authenticationMethod: NSURLAuthenticationMethodServerTrust,
      trust: serverTrust
    )
    XCTAssertEqual(.performDefaultHandling, defaultResult.0)
    XCTAssertNil(defaultResult.1)
    defaultFactoryDelegate.removeAll()

    strictTask.cancel()
    allowTask.cancel()
    unregisteredTask.cancel()
  }

  func testDelegate_didSendBodyData_transitionsTimersAndCompletionState() {
    let scheduler = FakeTurboTimerScheduler()
    let delegate = TurboSessionTaskDelegate(timerScheduler: scheduler)
    let session = URLSession(configuration: .ephemeral)
    defer {
      delegate.removeAll()
      session.invalidateAndCancel()
    }

    let url = URL(string: "https://example.com/upload")!
    let postTask = session.dataTask(with: url)
    let postContext = delegate.registerTask(
      task: postTask,
      followRedirects: true,
      allowBadCertificates: false,
      hasRequestBody: true,
      connectTimeoutMs: 60_000,
      sendTimeoutMs: 60_000,
      receiveTimeoutMs: 60_000
    )
    postContext.startTimers(for: postTask)

    // Initial state with request body: connect & send timers active, receive timer deferred
    XCTAssertEqual(
      TurboTaskTimerSnapshot(
        isBodySendCompleted: false,
        hasConnectTimer: true,
        hasSendTimer: true,
        hasReceiveTimer: false
      ),
      delegate.taskTimerSnapshot(for: postTask)
    )

    // Partial body send cancels connect timer while keeping send timer active
    delegate.urlSession(
      session,
      task: postTask,
      didSendBodyData: 50,
      totalBytesSent: 50,
      totalBytesExpectedToSend: 100
    )
    XCTAssertEqual(
      TurboTaskTimerSnapshot(
        isBodySendCompleted: false,
        hasConnectTimer: false,
        hasSendTimer: true,
        hasReceiveTimer: false
      ),
      delegate.taskTimerSnapshot(for: postTask)
    )

    // Completing body send cancels send timer and starts receive timer
    delegate.urlSession(
      session,
      task: postTask,
      didSendBodyData: 50,
      totalBytesSent: 100,
      totalBytesExpectedToSend: 100
    )
    XCTAssertEqual(
      TurboTaskTimerSnapshot(
        isBodySendCompleted: true,
        hasConnectTimer: false,
        hasSendTimer: false,
        hasReceiveTimer: true
      ),
      delegate.taskTimerSnapshot(for: postTask)
    )

    // Duplicate callback after completion is idempotent
    delegate.urlSession(
      session,
      task: postTask,
      didSendBodyData: 0,
      totalBytesSent: 100,
      totalBytesExpectedToSend: 100
    )
    XCTAssertEqual(
      TurboTaskTimerSnapshot(
        isBodySendCompleted: true,
        hasConnectTimer: false,
        hasSendTimer: false,
        hasReceiveTimer: true
      ),
      delegate.taskTimerSnapshot(for: postTask)
    )

    // Request without body starts with body send completed and receive timer armed immediately
    let getTask = session.dataTask(with: url)
    let getContext = delegate.registerTask(
      task: getTask,
      followRedirects: true,
      allowBadCertificates: false,
      hasRequestBody: false,
      connectTimeoutMs: 60_000,
      sendTimeoutMs: 60_000,
      receiveTimeoutMs: 60_000
    )
    getContext.startTimers(for: getTask)
    XCTAssertEqual(
      TurboTaskTimerSnapshot(
        isBodySendCompleted: true,
        hasConnectTimer: true,
        hasSendTimer: false,
        hasReceiveTimer: true
      ),
      delegate.taskTimerSnapshot(for: getTask)
    )

    delegate.removeTask(for: postTask)
    XCTAssertNil(delegate.taskTimerSnapshot(for: postTask))

    postTask.cancel()
    getTask.cancel()
  }

  func testDelegate_phaseTimers_fireConnectSendAndReceiveTimeoutsDeterministically() {
    let url = URL(string: "https://example.com/timers")!
    let session = URLSession(configuration: .ephemeral)
    defer { session.invalidateAndCancel() }

    // 1. Connect timeout fires when no bytes sent/received and response is nil
    do {
      let scheduler = FakeTurboTimerScheduler()
      let delegate = TurboSessionTaskDelegate(timerScheduler: scheduler)
      let task = session.dataTask(with: url)
      let ctx = delegate.registerTask(
        task: task,
        followRedirects: true,
        allowBadCertificates: false,
        hasRequestBody: false,
        connectTimeoutMs: 1_500,
        sendTimeoutMs: nil,
        receiveTimeoutMs: 5_000
      )
      ctx.startTimers(for: task)

      XCTAssertEqual([1_500, 5_000], scheduler.scheduledDelaysMs)
      scheduler.fireNext(delayMs: 1_500)

      let snapshot = delegate.removeTask(for: task)
      XCTAssertEqual("connectionTimeout", snapshot?.timedOutErrorCode)
      XCTAssertEqual(1_500, snapshot?.timedOutTimeoutMs)
      XCTAssertEqual(0, scheduler.activeCount, "All sibling timers must be cancelled on timeout")
    }

    // 2. Send timeout fires when connect timeout is absent and body send is incomplete
    do {
      let scheduler = FakeTurboTimerScheduler()
      let delegate = TurboSessionTaskDelegate(timerScheduler: scheduler)
      let task = session.dataTask(with: url)
      let ctx = delegate.registerTask(
        task: task,
        followRedirects: true,
        allowBadCertificates: false,
        hasRequestBody: true,
        connectTimeoutMs: nil,
        sendTimeoutMs: 2_000,
        receiveTimeoutMs: 5_000
      )
      ctx.startTimers(for: task)

      XCTAssertEqual([2_000], scheduler.scheduledDelaysMs)
      scheduler.fireNext(delayMs: 2_000)

      let snapshot = delegate.removeTask(for: task)
      XCTAssertEqual("sendTimeout", snapshot?.timedOutErrorCode)
      XCTAssertEqual(2_000, snapshot?.timedOutTimeoutMs)
    }

    // 3. Receive timeout fires after body send completes
    do {
      let scheduler = FakeTurboTimerScheduler()
      let delegate = TurboSessionTaskDelegate(timerScheduler: scheduler)
      let task = session.dataTask(with: url)
      let ctx = delegate.registerTask(
        task: task,
        followRedirects: true,
        allowBadCertificates: false,
        hasRequestBody: true,
        connectTimeoutMs: 3_000,
        sendTimeoutMs: 2_000,
        receiveTimeoutMs: 4_000
      )
      ctx.startTimers(for: task)

      delegate.urlSession(
        session,
        task: task,
        didSendBodyData: 100,
        totalBytesSent: 100,
        totalBytesExpectedToSend: 100
      )
      scheduler.fireNext(delayMs: 4_000)

      let snapshot = delegate.removeTask(for: task)
      XCTAssertEqual("receiveTimeout", snapshot?.timedOutErrorCode)
      XCTAssertEqual(4_000, snapshot?.timedOutTimeoutMs)
    }
  }

  func testDelegate_phaseTimers_doNotPrematurelyFireSendOrReceiveWhileConnecting() {
    let url = URL(string: "https://example.com/slow-connect")!
    let session = URLSession(configuration: .ephemeral)
    defer { session.invalidateAndCancel() }

    // Case A: receiveTimeoutMs < connectTimeoutMs while still connecting (0 bytes sent/received)
    do {
      let scheduler = FakeTurboTimerScheduler()
      let delegate = TurboSessionTaskDelegate(timerScheduler: scheduler)
      let task = session.dataTask(with: url)
      let ctx = delegate.registerTask(
        task: task,
        followRedirects: true,
        allowBadCertificates: false,
        hasRequestBody: false,
        connectTimeoutMs: 5_000,
        sendTimeoutMs: nil,
        receiveTimeoutMs: 1_000
      )
      ctx.startTimers(for: task)

      // Firing receive timer first while not connected must NOT misclassify as receiveTimeout
      scheduler.fireNext(delayMs: 1_000)
      XCTAssertNil(ctx.snapshot().timedOutErrorCode)

      // Subsequently firing connect timer classifies properly as connectionTimeout
      scheduler.fireNext(delayMs: 5_000)
      let snapshot = delegate.removeTask(for: task)
      XCTAssertEqual("connectionTimeout", snapshot?.timedOutErrorCode)
      XCTAssertEqual(5_000, snapshot?.timedOutTimeoutMs)
    }

    // Case B: sendTimeoutMs < connectTimeoutMs while still connecting, then connection succeeds
    do {
      let scheduler = FakeTurboTimerScheduler()
      let delegate = TurboSessionTaskDelegate(timerScheduler: scheduler)
      let task = session.dataTask(with: url)
      let ctx = delegate.registerTask(
        task: task,
        followRedirects: true,
        allowBadCertificates: false,
        hasRequestBody: true,
        connectTimeoutMs: 5_000,
        sendTimeoutMs: 1_000,
        receiveTimeoutMs: 4_000
      )
      ctx.startTimers(for: task)

      // Firing send timer before any connection/bytes must NOT trigger sendTimeout
      scheduler.fireNext(delayMs: 1_000)
      XCTAssertNil(ctx.snapshot().timedOutErrorCode)

      // Partial upload marks connection established and re-arms the deferred send timer
      delegate.urlSession(
        session,
        task: task,
        didSendBodyData: 10,
        totalBytesSent: 10,
        totalBytesExpectedToSend: 100
      )
      XCTAssertEqual(
        TurboTaskTimerSnapshot(
          isBodySendCompleted: false,
          hasConnectTimer: false,
          hasSendTimer: true,
          hasReceiveTimer: false
        ),
        delegate.taskTimerSnapshot(for: task)
      )

      // Now firing the re-armed send timer triggers sendTimeout properly
      scheduler.fireNext(delayMs: 1_000)
      let snapshot = delegate.removeTask(for: task)
      XCTAssertEqual("sendTimeout", snapshot?.timedOutErrorCode)
      XCTAssertEqual(1_000, snapshot?.timedOutTimeoutMs)
    }
  }

  func testDelegate_phaseTimers_ignoreNonPositiveTimeoutValues() {
    let scheduler = FakeTurboTimerScheduler()
    let delegate = TurboSessionTaskDelegate(timerScheduler: scheduler)
    let session = URLSession(configuration: .ephemeral)
    defer {
      delegate.removeAll()
      session.invalidateAndCancel()
    }

    let task = session.dataTask(with: URL(string: "https://example.com/zero")!)
    let ctx = delegate.registerTask(
      task: task,
      followRedirects: true,
      allowBadCertificates: false,
      hasRequestBody: true,
      connectTimeoutMs: 0,
      sendTimeoutMs: -500,
      receiveTimeoutMs: 0
    )
    ctx.startTimers(for: task)

    XCTAssertTrue(scheduler.scheduledDelaysMs.isEmpty)
    XCTAssertEqual(
      TurboTaskTimerSnapshot(
        isBodySendCompleted: false,
        hasConnectTimer: false,
        hasSendTimer: false,
        hasReceiveTimer: false
      ),
      delegate.taskTimerSnapshot(for: task)
    )
    task.cancel()
  }

  func testRemoveTask_returnsImmutableSnapshotAndCancelsAllTimers() {
    let scheduler = FakeTurboTimerScheduler()
    let delegate = TurboSessionTaskDelegate(timerScheduler: scheduler)
    let session = URLSession(configuration: .ephemeral)
    defer {
      delegate.removeAll()
      session.invalidateAndCancel()
    }

    let task = session.dataTask(with: URL(string: "https://example.com/snapshot")!)
    let ctx = delegate.registerTask(
      task: task,
      followRedirects: false,
      allowBadCertificates: true,
      hasRequestBody: false,
      connectTimeoutMs: 2_000,
      sendTimeoutMs: nil,
      receiveTimeoutMs: 5_000
    )
    ctx.startTimers(for: task)
    XCTAssertEqual(2, scheduler.activeCount)

    let snapshot = delegate.removeTask(for: task)
    XCTAssertEqual(0, scheduler.activeCount, "Removing task must cancel all scheduled timers")
    XCTAssertEqual(false, snapshot?.followRedirects)
    XCTAssertEqual(true, snapshot?.allowBadCertificates)
    XCTAssertNil(snapshot?.timedOutErrorCode)

    // Subsequent startTimers or stale callbacks after finish must be no-ops
    ctx.startTimers(for: task)
    XCTAssertEqual(0, scheduler.activeCount)
    task.cancel()
  }

  func testAcquireSession_concurrentFirstAccessWhenConfigureFails_sharesFailureAndAllowsSubsequentRetry() throws {
    enum SharedFailureError: Error, Equatable {
      case bootstrapFailed
    }

    final class GatedFailingFactory: TurboURLSessionFactory {
      private let lock = NSLock()
      private var _configureCount = 0
      let enteredConfigure: DispatchSemaphore
      let releaseConfigure: DispatchSemaphore

      init(enteredConfigure: DispatchSemaphore, releaseConfigure: DispatchSemaphore) {
        self.enteredConfigure = enteredConfigure
        self.releaseConfigure = releaseConfigure
      }

      var configureCount: Int {
        lock.lock()
        defer { lock.unlock() }
        return _configureCount
      }

      func configure(_ configuration: URLSessionConfiguration) throws {
        lock.lock()
        _configureCount += 1
        lock.unlock()
        enteredConfigure.signal()
        _ = releaseConfigure.wait(timeout: .now() + 5.0)
        throw SharedFailureError.bootstrapFailed
      }
    }

    struct RecoveryFactory: TurboURLSessionFactory {
      func configure(_ configuration: URLSessionConfiguration) {
        configuration.httpAdditionalHeaders = ["X-SingleFlight": "recovered"]
      }
    }

    let manager = TurboSessionManager()
    defer { manager.resetForTesting() }

    let enteredConfigure = DispatchSemaphore(value: 0)
    let releaseConfigure = DispatchSemaphore(value: 0)
    let failingFactory = GatedFailingFactory(
      enteredConfigure: enteredConfigure,
      releaseConfigure: releaseConfigure
    )
    try manager.setSessionFactory(failingFactory)

    let workerCount = 4
    let queue = DispatchQueue(
      label: "test.flutter_turbo_fetch.single_flight_fail",
      attributes: .concurrent
    )
    let group = DispatchGroup()
    let errorsLock = NSLock()
    var capturedErrors: [Error] = []

    // Launch first caller and wait until it enters configure(_:).
    group.enter()
    queue.async {
      do {
        _ = try manager.acquireSession()
      } catch {
        errorsLock.lock()
        capturedErrors.append(error)
        errorsLock.unlock()
      }
      group.leave()
    }
    XCTAssertEqual(.success, enteredConfigure.wait(timeout: .now() + 5.0))

    // Concurrent setSessionFactory while initializing must fail immediately without deadlock.
    XCTAssertThrowsError(try manager.setSessionFactory(RecoveryFactory())) { error in
      XCTAssertEqual(TurboSessionFactoryError.alreadyInitialized, error as? TurboSessionFactoryError)
    }

    // Launch sibling callers that join the same in-flight single-flight initialization attempt.
    let waitersReady = DispatchSemaphore(value: 0)
    for _ in 1..<workerCount {
      group.enter()
      queue.async {
        waitersReady.signal()
        do {
          _ = try manager.acquireSession()
        } catch {
          errorsLock.lock()
          capturedErrors.append(error)
          errorsLock.unlock()
        }
        group.leave()
      }
    }
    for _ in 1..<workerCount {
      XCTAssertEqual(.success, waitersReady.wait(timeout: .now() + 5.0))
    }

    // All waiter workers have signaled readiness; yield briefly so they enter acquireSession before
    // releasing the single-flight owner.
    let releaseExp = expectation(description: "Unblock single-flight owner")
    DispatchQueue.global().asyncAfter(deadline: .now() + 0.05) {
      releaseConfigure.signal()
      releaseExp.fulfill()
    }
    wait(for: [releaseExp], timeout: 5.0)
    XCTAssertEqual(.success, group.wait(timeout: .now() + 5.0))

    XCTAssertEqual(
      1,
      failingFactory.configureCount,
      "Concurrent waiters joining the same failing single-flight attempt must share the single attempt"
    )
    XCTAssertEqual(workerCount, capturedErrors.count)
    for err in capturedErrors {
      XCTAssertEqual(SharedFailureError.bootstrapFailed, err as? SharedFailureError)
    }
    XCTAssertFalse(manager.isInitialized)

    // After the failing attempt settles, re-registration and a fresh acquisition must succeed.
    try manager.setSessionFactory(RecoveryFactory())
    let session = try manager.acquireSession()
    XCTAssertTrue(manager.isInitialized)
    XCTAssertEqual("recovered", session.configuration.httpAdditionalHeaders?["X-SingleFlight"] as? String)
  }

  func testAcquireSession_reentrantAcquireInsideConfigure_failsWithoutDeadlockAndAllowsRecovery() throws {
    final class ReentrantAcquireFactory: TurboURLSessionFactory {
      unowned let manager: TurboSessionManager
      var reentrantError: Error?

      init(manager: TurboSessionManager) {
        self.manager = manager
      }

      func configure(_ configuration: URLSessionConfiguration) throws {
        do {
          _ = try manager.acquireSession()
        } catch {
          reentrantError = error
          throw error
        }
      }
    }

    let manager = TurboSessionManager()
    defer { manager.resetForTesting() }

    let factory = ReentrantAcquireFactory(manager: manager)
    try manager.setSessionFactory(factory)

    let completedExp = expectation(description: "Reentrant acquireSession returns without deadlock")
    var outerError: Error?
    DispatchQueue.global().async {
      do {
        _ = try manager.acquireSession()
      } catch {
        outerError = error
      }
      completedExp.fulfill()
    }
    wait(for: [completedExp], timeout: 5.0)

    XCTAssertNotNil(factory.reentrantError, "Reentrant acquireSession() must throw rather than deadlock")
    XCTAssertNotNil(outerError)
    XCTAssertFalse(manager.isInitialized)

    // After failure, clearing factory and acquiring normally must succeed.
    try manager.setSessionFactory(nil)
    let session = try manager.acquireSession()
    XCTAssertTrue(manager.isInitialized)
    XCTAssertNotNil(session)
  }

  private func createTestServerTrust(host: String = "test.example.local") throws -> SecTrust {
    // Self-signed ECDSA P-256 public certificate (CN=test.example.local, no private key).
    let certBase64 = [
      "MIIBLzCB1qADAgECAggt93rkPXp0iDAKBggqhkjOPQQDAjAdMRswGQYDVQQDExJ0",
      "ZXN0LmV4YW1wbGUubG9jYWwwIBcNMjYxMTE5MTgyNDU5WhgPMjA3NjExMjAxODI0",
      "NTlaMB0xGzAZBgNVBAMTEnRlc3QuZXhhbXBsZS5sb2NhbDBZMBMGByqGSM49AgEG",
      "CCqGSM49AwEHA0IABCZFZFWxbFES+kw+tS6Cl1ZqjZcZW1I10jgEgxAy05aR4f47",
      "2oB0JtDrgl4eYyvpgPVrkpe6A5U7i5Xu8tUc/RowCgYIKoZIzj0EAwIDSAAwRQIh",
      "AMN6xYAAycRzpVqym+mf1+R/QftWF16fXS50sVnY1owTAiAOCjiIKNgXh4ZDFJ2W",
      "hY0GocQLiQODu83MtxnIgeaC+Q==",
    ].joined()
    let certData = try XCTUnwrap(Data(base64Encoded: certBase64))
    let certificate = try XCTUnwrap(SecCertificateCreateWithData(nil, certData as CFData))
    let policy = SecPolicyCreateSSL(true, host as CFString)
    var trust: SecTrust?
    let status = SecTrustCreateWithCertificates([certificate] as CFArray, policy, &trust)
    XCTAssertEqual(errSecSuccess, status)
    return try XCTUnwrap(trust)
  }
}

internal final class StubURLProtectionSpace: URLProtectionSpace, @unchecked Sendable {
  private let stubServerTrust: SecTrust?

  init(
    host: String,
    port: Int,
    protocol protocolName: String?,
    realm: String?,
    authenticationMethod: String?,
    serverTrust: SecTrust?
  ) {
    self.stubServerTrust = serverTrust
    super.init(
      host: host,
      port: port,
      protocol: protocolName,
      realm: realm,
      authenticationMethod: authenticationMethod
    )
  }

  required init?(coder: NSCoder) {
    fatalError("init(coder:) has not been implemented")
  }

  override var serverTrust: SecTrust? {
    return stubServerTrust
  }

  override func copy(with zone: NSZone? = nil) -> Any {
    return self
  }
}

internal final class StubAuthenticationChallengeSender: NSObject, URLAuthenticationChallengeSender {
  func use(_ credential: URLCredential, for challenge: URLAuthenticationChallenge) {}
  func continueWithoutCredential(for challenge: URLAuthenticationChallenge) {}
  func cancel(_ challenge: URLAuthenticationChallenge) {}
}

/// Deterministic in-memory `TurboTimerScheduler` for non-flaky, zero-sleep timeout tests.
internal final class FakeTurboTimerScheduler: TurboTimerScheduler {
  internal final class ScheduledHandle: TurboTimerHandle {
    let delayMs: Int64
    private let work: () -> Void
    private let lock = NSLock()
    private(set) var isCancelled = false
    private(set) var hasFired = false

    init(delayMs: Int64, work: @escaping () -> Void) {
      self.delayMs = delayMs
      self.work = work
    }

    var isActive: Bool {
      lock.lock()
      defer { lock.unlock() }
      return !isCancelled && !hasFired
    }

    func cancel() {
      lock.lock()
      isCancelled = true
      lock.unlock()
    }

    func fire() -> Bool {
      lock.lock()
      if isCancelled || hasFired {
        lock.unlock()
        return false
      }
      hasFired = true
      lock.unlock()
      work()
      return true
    }
  }

  private let lock = NSLock()
  private var handles: [ScheduledHandle] = []

  var scheduledDelaysMs: [Int64] {
    lock.lock()
    defer { lock.unlock() }
    return handles.map { $0.delayMs }
  }

  var activeCount: Int {
    lock.lock()
    defer { lock.unlock() }
    return handles.filter { $0.isActive }.count
  }

  func schedule(afterMs delayMs: Int64, execute work: @escaping () -> Void) -> TurboTimerHandle {
    let handle = ScheduledHandle(delayMs: delayMs, work: work)
    lock.lock()
    handles.append(handle)
    lock.unlock()
    return handle
  }

  @discardableResult
  func fireNext(delayMs: Int64) -> Bool {
    lock.lock()
    let target = handles.first { $0.isActive && $0.delayMs == delayMs }
    lock.unlock()
    return target?.fire() ?? false
  }
}

private extension TurboSessionTaskDelegate {
  @discardableResult
  func registerTask(
    task: URLSessionTask,
    followRedirects: Bool,
    allowBadCertificates: Bool,
    hasRequestBody: Bool,
    connectTimeoutMs: Int64?,
    sendTimeoutMs: Int64?,
    receiveTimeoutMs: Int64?
  ) -> TurboTaskContext {
    let context = TurboTaskContext(
      followRedirects: followRedirects,
      allowBadCertificates: allowBadCertificates,
      hasRequestBody: hasRequestBody,
      connectTimeoutMs: connectTimeoutMs,
      sendTimeoutMs: sendTimeoutMs,
      receiveTimeoutMs: receiveTimeoutMs,
      timerScheduler: timerScheduler
    )
    registerTask(task: task, context: context)
    return context
  }
}

