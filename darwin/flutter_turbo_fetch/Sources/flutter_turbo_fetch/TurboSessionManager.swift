import Foundation

/// Lazily initialized, process-lifetime URLSession manager responsible for maintaining
/// cacheless/cookieless ephemeral defaults, optional host-provided factory customization,
/// and per-task delegate policy management.
internal final class TurboSessionManager {
  private enum AcquisitionDecision {
    case existing(URLSession)
    case create(TurboURLSessionFactory?)
  }

  internal static let shared = TurboSessionManager()

  private let stateLock = TurboUnfairLock()
  private let initLock = NSLock()
  private var sharedSession: URLSession?
  private var customFactory: TurboURLSessionFactory?
  private var isInitializing = false
  private let sessionDelegate: TurboSessionTaskDelegate
  internal let timerScheduler: TurboTimerScheduler

  init(
    timerScheduler: TurboTimerScheduler = DispatchTurboTimerScheduler.shared
  ) {
    self.timerScheduler = timerScheduler
    self.sessionDelegate = TurboSessionTaskDelegate(timerScheduler: timerScheduler)
  }

  deinit {
    sessionDelegate.removeAll()
    sharedSession?.invalidateAndCancel()
  }

  var isInitialized: Bool {
    return stateLock.withLock { sharedSession != nil }
  }

  /// Registers (or clears with `nil`) the factory used to customize the shared `URLSession`.
  ///
  /// Throws `TurboSessionFactoryError.alreadyInitialized` if the session has already been
  /// initialized or is currently being initialized.
  func setSessionFactory(_ factory: TurboURLSessionFactory?) throws {
    try stateLock.withLock {
      guard sharedSession == nil && !isInitializing else {
        throw TurboSessionFactoryError.alreadyInitialized
      }
      customFactory = factory
    }
  }

  /// Acquires the process-wide shared `URLSession`, creating it lazily on the first request with
  /// cacheless/cookieless ephemeral defaults, optional factory customization, and a bounded
  /// concurrent delegate queue.
  func acquireSession() throws -> URLSession {
    if let existing = stateLock.withLock({ sharedSession }) {
      return existing
    }

    initLock.lock()
    defer { initLock.unlock() }

    let decision: AcquisitionDecision = stateLock.withLock {
      if let existing = sharedSession {
        return .existing(existing)
      }
      isInitializing = true
      return .create(customFactory)
    }

    switch decision {
    case .existing(let existing):
      return existing
    case .create(let activeFactory):
      let config = Self.createDefaultConfiguration()
      do {
        try activeFactory?.configure(config)
      } catch {
        stateLock.withLock {
          isInitializing = false
        }
        throw error
      }

      sessionDelegate.setSessionFactory(activeFactory)
      let newSession = Self.createSession(configuration: config, delegate: sessionDelegate)
      stateLock.withLock {
        sharedSession = newSession
        isInitializing = false
      }
      return newSession
    }
  }

  /// Registers a pre-built task context with the session delegate.
  func registerTask(
    task: URLSessionTask,
    context: TurboTaskContext
  ) {
    sessionDelegate.registerTask(task: task, context: context)
  }

  /// Removes the task context, cancels all associated timers, and returns an immutable snapshot.
  @discardableResult
  func removeTask(for task: URLSessionTask) -> TurboTaskContextSnapshot? {
    return sessionDelegate.removeTask(for: task)
  }

  /// Test-only helper that clears the factory, cancels tracked task timers, and invalidates
  /// any initialized session so unit tests remain fully isolated.
  internal func resetForTesting() {
    initLock.lock()
    defer { initLock.unlock() }

    let sessionToInvalidate: URLSession? = stateLock.withLock {
      let current = sharedSession
      sharedSession = nil
      customFactory = nil
      isInitializing = false
      return current
    }

    sessionDelegate.resetForTesting()
    sessionToInvalidate?.invalidateAndCancel()
  }

  internal static func resetSharedForTesting() {
    shared.resetForTesting()
  }

  private static func createDefaultConfiguration() -> URLSessionConfiguration {
    let config = URLSessionConfiguration.ephemeral
    config.urlCache = nil
    config.requestCachePolicy = .reloadIgnoringLocalCacheData
    config.httpShouldSetCookies = false
    config.httpCookieStorage = nil
    config.urlCredentialStorage = nil
    return config
  }

  private static func createSession(
    configuration: URLSessionConfiguration,
    delegate: URLSessionTaskDelegate
  ) -> URLSession {
    let callbackQueue = OperationQueue()
    callbackQueue.name = "io.github.khirohis.flutter_turbo_fetch.session"
    callbackQueue.qualityOfService = .userInitiated
    callbackQueue.maxConcurrentOperationCount = min(
      max(ProcessInfo.processInfo.activeProcessorCount, 2),
      8
    )

    return URLSession(
      configuration: configuration,
      delegate: delegate,
      delegateQueue: callbackQueue
    )
  }
}

/// Task-level delegate for per-request redirect policy, authentication challenge delegation,
/// deprecated self-signed certificate trust, and timeout phase tracking.
/// Uses `ObjectIdentifier(task)` as lookup key and does NOT implement `URLSessionDataDelegate`,
/// preserving CFNetwork one-shot completionHandler buffering.
internal final class TurboSessionTaskDelegate: NSObject, URLSessionTaskDelegate {
  private let lock = TurboUnfairLock()
  private var contextsByTaskKey: [ObjectIdentifier: TurboTaskContext] = [:]
  private var sessionFactory: TurboURLSessionFactory?
  internal let timerScheduler: TurboTimerScheduler

  init(
    timerScheduler: TurboTimerScheduler = DispatchTurboTimerScheduler.shared,
    sessionFactory: TurboURLSessionFactory? = nil
  ) {
    self.timerScheduler = timerScheduler
    self.sessionFactory = sessionFactory
    super.init()
  }

  func setSessionFactory(_ factory: TurboURLSessionFactory?) {
    lock.withLock {
      sessionFactory = factory
    }
  }

  func registerTask(
    task: URLSessionTask,
    context: TurboTaskContext
  ) {
    let taskKey = ObjectIdentifier(task)
    lock.withLock {
      contextsByTaskKey[taskKey] = context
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

  internal func resetForTesting() {
    let allContexts: [TurboTaskContext] = lock.withLock {
      sessionFactory = nil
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
    // Deprecated compatibility path: remove once `allowBadCertificates` is deleted across all platforms.
    let allowBadCertificates = context(for: task)?.allowBadCertificates ?? false
    if allowBadCertificates,
       challenge.protectionSpace.authenticationMethod == NSURLAuthenticationMethodServerTrust,
       let serverTrust = challenge.protectionSpace.serverTrust
    {
      completionHandler(.useCredential, URLCredential(trust: serverTrust))
      return
    }

    let activeFactory: TurboURLSessionFactory? = lock.withLock { sessionFactory }
    if let activeFactory = activeFactory {
      activeFactory.handleAuthenticationChallenge(
        challenge,
        for: task,
        completionHandler: completionHandler
      )
      return
    }

    completionHandler(.performDefaultHandling, nil)
  }
}
