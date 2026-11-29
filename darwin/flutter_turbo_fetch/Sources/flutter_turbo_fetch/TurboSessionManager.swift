import Foundation

/// Shared URLSession and connection pool manager responsible for post-shutdown recovery,
/// session generation tracking, and per-task delegate policy management.
internal final class TurboSessionManager {
  private let lock = TurboUnfairLock()
  private var sharedSession: URLSession?
  private var generation: UInt64 = 1
  private let sessionDelegate: TurboSessionTaskDelegate
  private let sessionFactory: (URLSessionTaskDelegate) -> URLSession
  internal let timerScheduler: TurboTimerScheduler

  init(
    sessionFactory: @escaping (URLSessionTaskDelegate) -> URLSession =
      TurboSessionManager.createDefaultSession,
    timerScheduler: TurboTimerScheduler = DispatchTurboTimerScheduler.shared
  ) {
    self.sessionFactory = sessionFactory
    self.timerScheduler = timerScheduler
    self.sessionDelegate = TurboSessionTaskDelegate(timerScheduler: timerScheduler)
  }

  var isShutdown: Bool {
    return lock.withLock { sharedSession == nil }
  }

  /// Acquires the shared URLSession configured with cacheless/cookieless ephemeral defaults
  /// and a bounded concurrent delegate queue. Automatically recreates the session after shutdown.
  func acquireSession() -> URLSession {
    return acquireSessionWithGeneration().session
  }

  /// Acquires the shared URLSession together with its monotonic generation token so callers can
  /// detect an interleaved `shutdown()` before registering or resuming a task.
  func acquireSessionWithGeneration() -> (session: URLSession, generation: UInt64) {
    return lock.withLock {
      if let existing = sharedSession {
        return (existing, generation)
      }
      let newSession = sessionFactory(sessionDelegate)
      sharedSession = newSession
      return (newSession, generation)
    }
  }

  func isCurrentGeneration(_ expectedGeneration: UInt64) -> Bool {
    return lock.withLock { generation == expectedGeneration }
  }

  /// Atomically registers a pre-built task context only if `expectedGeneration` still matches the
  /// active session generation; returns `false` if a `shutdown()` intervened.
  @discardableResult
  func registerTask(
    task: URLSessionTask,
    context: TurboTaskContext,
    expectedGeneration: UInt64
  ) -> Bool {
    return sessionDelegate.registerTask(
      task: task,
      context: context,
      expectedGeneration: expectedGeneration
    )
  }

  /// Creates and registers a task context in the delegate lookup map without starting timers yet.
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
    return sessionDelegate.registerTask(
      task: task,
      followRedirects: followRedirects,
      allowBadCertificates: allowBadCertificates,
      hasRequestBody: hasRequestBody,
      connectTimeoutMs: connectTimeoutMs,
      sendTimeoutMs: sendTimeoutMs,
      receiveTimeoutMs: receiveTimeoutMs
    )
  }

  /// Removes the task context, cancels all associated timers, and returns an immutable snapshot.
  @discardableResult
  func removeTask(for task: URLSessionTask) -> TurboTaskContextSnapshot? {
    return sessionDelegate.removeTask(for: task)
  }

  /// Advances the session generation, detaches the shared session, and removes all tracked task
  /// contexts so concurrent `execute()` calls observe the shutdown before resuming tasks.
  func detachSessionAndAdvanceGeneration() -> URLSession? {
    let (sessionToInvalidate, nextGeneration): (URLSession?, UInt64) = lock.withLock {
      let current = sharedSession
      sharedSession = nil
      generation &+= 1
      return (current, generation)
    }

    sessionDelegate.advanceGenerationAndRemoveAll(to: nextGeneration)
    return sessionToInvalidate
  }

  /// Cancels all tracked task timers, advances the session generation, and invalidates the shared URLSession.
  func shutdown() {
    let sessionToInvalidate = detachSessionAndAdvanceGeneration()
    sessionToInvalidate?.invalidateAndCancel()
  }

  private static func createDefaultSession(
    delegate: URLSessionTaskDelegate
  ) -> URLSession {
    let config = URLSessionConfiguration.ephemeral
    config.urlCache = nil
    config.requestCachePolicy = .reloadIgnoringLocalCacheData
    config.httpShouldSetCookies = false
    config.httpCookieStorage = nil
    config.urlCredentialStorage = nil

    let callbackQueue = OperationQueue()
    callbackQueue.name = "io.github.khirohis.flutter_turbo_fetch.session"
    callbackQueue.underlyingQueue = DispatchQueue(
      label: "io.github.khirohis.flutter_turbo_fetch.session.queue",
      qos: .userInitiated,
      attributes: .concurrent
    )
    callbackQueue.maxConcurrentOperationCount = min(
      max(ProcessInfo.processInfo.activeProcessorCount, 2),
      8
    )

    return URLSession(
      configuration: config,
      delegate: delegate,
      delegateQueue: callbackQueue
    )
  }
}

/// Task-level delegate for per-request redirect policy, self-signed certificate trust, and timeout phase tracking.
/// Uses `ObjectIdentifier(task)` as the lookup key so tasks from different URLSession instances never collide.
/// Does NOT implement URLSessionDataDelegate, preserving CFNetwork one-shot completionHandler buffering.
internal final class TurboSessionTaskDelegate: NSObject, URLSessionTaskDelegate {
  private let lock = TurboUnfairLock()
  private var activeGeneration: UInt64 = 1
  private var contextsByTaskKey: [ObjectIdentifier: TurboTaskContext] = [:]
  private let timerScheduler: TurboTimerScheduler

  init(timerScheduler: TurboTimerScheduler = DispatchTurboTimerScheduler.shared) {
    self.timerScheduler = timerScheduler
    super.init()
  }

  @discardableResult
  func registerTask(
    task: URLSessionTask,
    context: TurboTaskContext,
    expectedGeneration: UInt64
  ) -> Bool {
    let taskKey = ObjectIdentifier(task)
    return lock.withLock {
      guard activeGeneration == expectedGeneration else {
        return false
      }
      contextsByTaskKey[taskKey] = context
      return true
    }
  }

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
    let taskKey = ObjectIdentifier(task)
    lock.withLock {
      contextsByTaskKey[taskKey] = context
    }
    return context
  }

  @discardableResult
  func removeTask(for task: URLSessionTask) -> TurboTaskContextSnapshot? {
    let taskKey = ObjectIdentifier(task)
    let context: TurboTaskContext? = lock.withLock {
      contextsByTaskKey.removeValue(forKey: taskKey)
    }
    return context?.finishAndSnapshot()
  }

  func advanceGenerationAndRemoveAll(to newGeneration: UInt64) {
    let allContexts: [TurboTaskContext] = lock.withLock {
      activeGeneration = newGeneration
      let values = Array(contextsByTaskKey.values)
      contextsByTaskKey.removeAll()
      return values
    }
    for ctx in allContexts {
      ctx.finishAndSnapshot()
    }
  }

  func removeAll() {
    let allContexts: [TurboTaskContext] = lock.withLock {
      let values = Array(contextsByTaskKey.values)
      contextsByTaskKey.removeAll()
      return values
    }
    for ctx in allContexts {
      ctx.finishAndSnapshot()
    }
  }

  internal func taskTimerSnapshot(for task: URLSessionTask) -> TurboTaskTimerSnapshot? {
    let taskKey = ObjectIdentifier(task)
    let context: TurboTaskContext? = lock.withLock { contextsByTaskKey[taskKey] }
    return context?.timerSnapshot()
  }

  func urlSession(
    _ session: URLSession,
    task: URLSessionTask,
    didSendBodyData bytesSent: Int64,
    totalBytesSent: Int64,
    totalBytesExpectedToSend: Int64
  ) {
    let taskKey = ObjectIdentifier(task)
    let context: TurboTaskContext? = lock.withLock { contextsByTaskKey[taskKey] }

    context?.handleBodySendProgress(
      totalBytesSent: totalBytesSent,
      totalBytesExpectedToSend: totalBytesExpectedToSend,
      for: task
    )
  }

  func urlSession(
    _ session: URLSession,
    task: URLSessionTask,
    willPerformHTTPRedirection response: HTTPURLResponse,
    newRequest request: URLRequest,
    completionHandler: @escaping (URLRequest?) -> Void
  ) {
    let taskKey = ObjectIdentifier(task)
    let context: TurboTaskContext? = lock.withLock { contextsByTaskKey[taskKey] }

    context?.handleRedirectReceived(for: task)

    let followRedirects = context?.followRedirects ?? true
    if !followRedirects || !TurboUrlSessionHelpers.isAllowedRedirectScheme(request.url) {
      completionHandler(nil)
    } else {
      completionHandler(request)
    }
  }

  func urlSession(
    _ session: URLSession,
    task: URLSessionTask,
    didReceive challenge: URLAuthenticationChallenge,
    completionHandler: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void
  ) {
    let taskKey = ObjectIdentifier(task)
    let allowBadCertificates: Bool = lock.withLock {
      contextsByTaskKey[taskKey]?.allowBadCertificates ?? false
    }

    if allowBadCertificates,
       challenge.protectionSpace.authenticationMethod == NSURLAuthenticationMethodServerTrust,
       let serverTrust = challenge.protectionSpace.serverTrust
    {
      completionHandler(.useCredential, URLCredential(trust: serverTrust))
      return
    }
    completionHandler(.performDefaultHandling, nil)
  }
}
