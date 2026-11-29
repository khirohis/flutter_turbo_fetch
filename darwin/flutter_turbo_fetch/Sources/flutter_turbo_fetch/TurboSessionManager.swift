import Foundation

/// Shared URLSession and connection pool manager responsible for post-shutdown recovery,
/// session generation tracking, and per-task delegate policy management.
internal final class TurboSessionManager {
  private let lock = TurboUnfairLock()
  private var sharedSession: URLSession?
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

  /// Acquires the shared URLSession together with its current generation token so callers can
  /// detect an interleaved `shutdown()` before registering or resuming a task.
  func acquireSessionWithGeneration() -> (session: URLSession, generation: UInt64) {
    while true {
      let genBefore = sessionDelegate.currentGeneration
      let session: URLSession = lock.withLock {
        if let existing = sharedSession {
          return existing
        }
        let newSession = sessionFactory(sessionDelegate)
        sharedSession = newSession
        return newSession
      }
      if sessionDelegate.isCurrentGeneration(genBefore) {
        return (session, genBefore)
      }
    }
  }

  func isCurrentGeneration(_ expectedGeneration: UInt64) -> Bool {
    return sessionDelegate.isCurrentGeneration(expectedGeneration)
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

  /// Removes the task context, cancels all associated timers, and returns an immutable snapshot.
  @discardableResult
  func removeTask(for task: URLSessionTask) -> TurboTaskContextSnapshot? {
    return sessionDelegate.removeTask(for: task)
  }

  /// Detaches the shared session, advances the single authoritative generation token, and removes
  /// all tracked task contexts so concurrent `execute()` calls observe shutdown before resuming.
  func detachSessionAndAdvanceGeneration() -> URLSession? {
    let sessionToInvalidate: URLSession? = lock.withLock {
      let current = sharedSession
      sharedSession = nil
      return current
    }

    sessionDelegate.removeAll(advanceGeneration: true)
    return sessionToInvalidate
  }

  /// Cancels all tracked task timers, advances the session generation, and invalidates the shared URLSession.
  func shutdown() {
    detachSessionAndAdvanceGeneration()?.invalidateAndCancel()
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
/// Owns the single authoritative session generation token and uses `ObjectIdentifier(task)` as lookup key.
/// Does NOT implement URLSessionDataDelegate, preserving CFNetwork one-shot completionHandler buffering.
internal final class TurboSessionTaskDelegate: NSObject, URLSessionTaskDelegate {
  private let lock = TurboUnfairLock()
  private var activeGeneration: UInt64 = 1
  private var contextsByTaskKey: [ObjectIdentifier: TurboTaskContext] = [:]
  internal let timerScheduler: TurboTimerScheduler

  init(timerScheduler: TurboTimerScheduler = DispatchTurboTimerScheduler.shared) {
    self.timerScheduler = timerScheduler
    super.init()
  }

  var currentGeneration: UInt64 {
    return lock.withLock { activeGeneration }
  }

  func isCurrentGeneration(_ expectedGeneration: UInt64) -> Bool {
    return lock.withLock { activeGeneration == expectedGeneration }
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
  func removeTask(for task: URLSessionTask) -> TurboTaskContextSnapshot? {
    let taskKey = ObjectIdentifier(task)
    let context: TurboTaskContext? = lock.withLock {
      contextsByTaskKey.removeValue(forKey: taskKey)
    }
    return context?.finishAndSnapshot()
  }

  func removeAll(advanceGeneration: Bool = false) {
    let allContexts: [TurboTaskContext] = lock.withLock {
      if advanceGeneration {
        activeGeneration &+= 1
      }
      let values = Array(contextsByTaskKey.values)
      contextsByTaskKey.removeAll()
      return values
    }
    for ctx in allContexts {
      ctx.finishAndSnapshot()
    }
  }

  internal func taskTimerSnapshot(for task: URLSessionTask) -> TurboTaskTimerSnapshot? {
    return context(for: task)?.timerSnapshot()
  }

  private func context(for task: URLSessionTask) -> TurboTaskContext? {
    let taskKey = ObjectIdentifier(task)
    return lock.withLock { contextsByTaskKey[taskKey] }
  }

  func urlSession(
    _ session: URLSession,
    task: URLSessionTask,
    didSendBodyData bytesSent: Int64,
    totalBytesSent: Int64,
    totalBytesExpectedToSend: Int64
  ) {
    context(for: task)?.handleBodySendProgress(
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
    let taskContext = context(for: task)
    taskContext?.handleRedirectReceived(for: task)

    let followRedirects = taskContext?.followRedirects ?? false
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
    let allowBadCertificates = context(for: task)?.allowBadCertificates ?? false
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
