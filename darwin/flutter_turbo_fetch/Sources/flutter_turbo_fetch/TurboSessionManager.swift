import Foundation

/// Shared URLSession and connection pool manager responsible for post-shutdown recovery
/// and per-task delegate policy management.
internal final class TurboSessionManager {
  private let lock = NSLock()
  private var sharedSession: URLSession?
  private let sessionDelegate: TurboSessionTaskDelegate
  private let sessionFactory: (URLSessionTaskDelegate) -> URLSession

  init(
    sessionFactory: @escaping (URLSessionTaskDelegate) -> URLSession =
      TurboSessionManager.createDefaultSession,
    timerScheduler: TurboTimerScheduler = DispatchTurboTimerScheduler.shared
  ) {
    self.sessionFactory = sessionFactory
    self.sessionDelegate = TurboSessionTaskDelegate(timerScheduler: timerScheduler)
  }

  var isShutdown: Bool {
    lock.lock()
    defer { lock.unlock() }
    return sharedSession == nil
  }

  /// Acquires the shared URLSession configured with OS defaults.
  /// Automatically recreates the session if previously shut down.
  func acquireSession() -> URLSession {
    lock.lock()
    defer { lock.unlock() }

    if let existing = sharedSession {
      return existing
    }

    let newSession = sessionFactory(sessionDelegate)
    sharedSession = newSession
    return newSession
  }

  /// Registers a task context in the delegate lookup map without starting timers yet.
  /// Callers should invoke `context.startTimers(for: task)` after active task registration.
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

  /// Cancels all tracked task timers and invalidates the shared URLSession.
  func shutdown() {
    lock.lock()
    let sessionToInvalidate = sharedSession
    sharedSession = nil
    lock.unlock()

    sessionDelegate.removeAll()
    sessionToInvalidate?.invalidateAndCancel()
  }

  private static func createDefaultSession(
    delegate: URLSessionTaskDelegate
  ) -> URLSession {
    return URLSession(
      configuration: URLSessionConfiguration.default,
      delegate: delegate,
      delegateQueue: nil
    )
  }
}

/// Task-level delegate for per-request redirect policy, self-signed certificate trust, and timeout phase tracking.
/// Uses `ObjectIdentifier(task)` as the lookup key so tasks from different URLSession instances never collide.
/// Does NOT implement URLSessionDataDelegate, preserving CFNetwork one-shot completionHandler buffering.
internal final class TurboSessionTaskDelegate: NSObject, URLSessionTaskDelegate {
  private let lock = NSLock()
  private var contextsByTaskKey: [ObjectIdentifier: TurboTaskContext] = [:]
  private let timerScheduler: TurboTimerScheduler

  init(timerScheduler: TurboTimerScheduler = DispatchTurboTimerScheduler.shared) {
    self.timerScheduler = timerScheduler
    super.init()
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
    let taskKey = ObjectIdentifier(task)
    let context = TurboTaskContext(
      followRedirects: followRedirects,
      allowBadCertificates: allowBadCertificates,
      hasRequestBody: hasRequestBody,
      connectTimeoutMs: connectTimeoutMs,
      sendTimeoutMs: sendTimeoutMs,
      receiveTimeoutMs: receiveTimeoutMs,
      timerScheduler: timerScheduler
    )

    lock.lock()
    contextsByTaskKey[taskKey] = context
    lock.unlock()

    return context
  }

  @discardableResult
  func removeTask(for task: URLSessionTask) -> TurboTaskContextSnapshot? {
    let taskKey = ObjectIdentifier(task)
    lock.lock()
    let context = contextsByTaskKey.removeValue(forKey: taskKey)
    lock.unlock()
    return context?.finishAndSnapshot()
  }

  func removeAll() {
    lock.lock()
    let allContexts = Array(contextsByTaskKey.values)
    contextsByTaskKey.removeAll()
    lock.unlock()
    for ctx in allContexts {
      ctx.finishAndSnapshot()
    }
  }

  internal func taskTimerSnapshot(for task: URLSessionTask) -> TurboTaskTimerSnapshot? {
    let taskKey = ObjectIdentifier(task)
    lock.lock()
    let context = contextsByTaskKey[taskKey]
    lock.unlock()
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
    lock.lock()
    let context = contextsByTaskKey[taskKey]
    lock.unlock()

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
    lock.lock()
    let context = contextsByTaskKey[taskKey]
    lock.unlock()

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
    lock.lock()
    let allowBadCertificates = contextsByTaskKey[taskKey]?.allowBadCertificates ?? false
    lock.unlock()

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
