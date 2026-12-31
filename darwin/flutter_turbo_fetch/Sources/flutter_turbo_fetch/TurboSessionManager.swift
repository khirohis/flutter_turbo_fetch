import Darwin
import Foundation

/// Internal session initialization error for non-deadlocking reentrant session acquisition.
internal enum TurboSessionInitError: Error, LocalizedError {
  case reentrantInitialization

  var errorDescription: String? {
    switch self {
    case .reentrantInitialization:
      return "Reentrant URLSession initialization from inside TurboURLSessionFactory.configure(_:) is not supported."
    }
  }
}

/// Lazily initialized, process-lifetime URLSession manager responsible for maintaining
/// cacheless/cookieless ephemeral defaults, optional host-provided factory customization
/// with lock-free single-flight initialization, and per-task delegate policy management.
internal final class TurboSessionManager {
  private final class InitAttempt {
    let ownerThread: pthread_t
    var isCompleted = false
    var result: Result<URLSession, Error>?

    init(ownerThread: pthread_t) {
      self.ownerThread = ownerThread
    }
  }

  private enum AcquisitionAction {
    case existing(URLSession)
    case join(InitAttempt)
    case start(InitAttempt, TurboURLSessionFactory?)
    case reentrantError
  }

  internal static let shared = TurboSessionManager()

  private let initCondition = NSCondition()
  private var sharedSession: URLSession?
  private var customFactory: TurboURLSessionFactory?
  private var inFlightAttempt: InitAttempt?
  private let sessionDelegate: TurboSessionTaskDelegate
  internal let timerScheduler: TurboTimerScheduler
  internal let taskProgressProvider: (URLSessionTask) -> TurboTaskProgress

  init(
    timerScheduler: TurboTimerScheduler = DispatchTurboTimerScheduler.shared,
    taskProgressProvider: @escaping (URLSessionTask) -> TurboTaskProgress = TurboTaskProgress.read(from:)
  ) {
    self.timerScheduler = timerScheduler
    self.taskProgressProvider = taskProgressProvider
    self.sessionDelegate = TurboSessionTaskDelegate(timerScheduler: timerScheduler)
  }

  deinit {
    sessionDelegate.removeAll()
    sharedSession?.invalidateAndCancel()
  }

  var isInitialized: Bool {
    initCondition.lock()
    defer { initCondition.unlock() }
    return sharedSession != nil
  }

  /// Registers (or clears with `nil`) the factory used to customize the shared `URLSession`.
  ///
  /// Throws `TurboSessionFactoryError.alreadyInitialized` if the session has already been
  /// initialized or is currently being initialized.
  func setSessionFactory(_ factory: TurboURLSessionFactory?) throws {
    initCondition.lock()
    defer { initCondition.unlock() }
    guard sharedSession == nil && inFlightAttempt == nil else {
      throw TurboSessionFactoryError.alreadyInitialized
    }
    customFactory = factory
  }

  /// Acquires the process-wide shared `URLSession`, creating it lazily on the first request with
  /// cacheless/cookieless ephemeral defaults, optional factory customization outside locks,
  /// single-flight serialization (sharing failure with concurrent waiters while leaving the manager
  /// unlocked for subsequent retries), and non-deadlocking reentrancy rejection.
  func acquireSession() throws -> URLSession {
    let currentThread = pthread_self()
    let action: AcquisitionAction = {
      initCondition.lock()
      defer { initCondition.unlock() }
      if let existing = sharedSession {
        return .existing(existing)
      }
      if let activeAttempt = inFlightAttempt {
        if pthread_equal(activeAttempt.ownerThread, currentThread) != 0 {
          return .reentrantError
        }
        return .join(activeAttempt)
      }
      let newAttempt = InitAttempt(ownerThread: currentThread)
      inFlightAttempt = newAttempt
      return .start(newAttempt, customFactory)
    }()

    switch action {
    case .existing(let existing):
      return existing
    case .reentrantError:
      throw TurboSessionInitError.reentrantInitialization
    case .join(let attempt):
      initCondition.lock()
      while !attempt.isCompleted {
        initCondition.wait()
      }
      let resolved = attempt.result
      initCondition.unlock()
      switch resolved {
      case .success(let session):
        return session
      case .failure(let error):
        throw error
      case .none:
        throw TurboSessionInitError.reentrantInitialization
      }
    case .start(let attempt, let activeFactory):
      let config = Self.createDefaultConfiguration()
      do {
        try activeFactory?.configure(config)
      } catch {
        initCondition.lock()
        attempt.result = .failure(error)
        attempt.isCompleted = true
        if inFlightAttempt === attempt {
          inFlightAttempt = nil
        }
        initCondition.broadcast()
        initCondition.unlock()
        throw error
      }

      sessionDelegate.setSessionFactory(activeFactory)
      let newSession = Self.createSession(configuration: config, delegate: sessionDelegate)
      initCondition.lock()
      sharedSession = newSession
      attempt.result = .success(newSession)
      attempt.isCompleted = true
      if inFlightAttempt === attempt {
        inFlightAttempt = nil
      }
      initCondition.broadcast()
      initCondition.unlock()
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
    initCondition.lock()
    while let activeAttempt = inFlightAttempt, !activeAttempt.isCompleted {
      if pthread_equal(activeAttempt.ownerThread, pthread_self()) != 0 {
        break
      }
      initCondition.wait()
    }
    let sessionToInvalidate = sharedSession
    sharedSession = nil
    customFactory = nil
    inFlightAttempt = nil
    initCondition.broadcast()
    initCondition.unlock()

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
    guard !context.isCancelledOrFinished else { return }
    let taskKey = ObjectIdentifier(task)
    lock.withLock {
      guard !context.isCancelledOrFinished else { return }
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
    guard let taskContext = context(for: task), !taskContext.isCancelledOrFinished else {
      completionHandler(nil)
      return
    }

    let shouldFollow =
      taskContext.followRedirects && TurboUrlSessionHelpers.isAllowedRedirectScheme(request.url)
    taskContext.handleRedirectReceived(
      for: task,
      following: shouldFollow,
      newRequest: request,
      redirectStatusCode: response.statusCode
    )
    completionHandler(shouldFollow ? request : nil)
  }

  func urlSession(
    _ session: URLSession,
    task: URLSessionTask,
    didReceive challenge: URLAuthenticationChallenge,
    completionHandler: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void
  ) {
    // Fail closed for unregistered, removed, or cancelled tasks without invoking host callbacks.
    guard let taskContext = context(for: task), !taskContext.isCancelledOrFinished else {
      completionHandler(.cancelAuthenticationChallenge, nil)
      return
    }

    // Deprecated compatibility path: remove once `allowBadCertificates` is deleted across all platforms.
    if taskContext.allowBadCertificates,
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
