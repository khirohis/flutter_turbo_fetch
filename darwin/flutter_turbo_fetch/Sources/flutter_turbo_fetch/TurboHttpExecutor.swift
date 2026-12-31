#if os(iOS)
  import Flutter
#elseif os(macOS)
  import FlutterMacOS
#else
  #error("Unsupported platform.")
#endif
import Foundation

/// URLSession request execution and in-flight task management layer responsible for
/// irreversible lifecycle tracking, duplicate requestId tracking, pre-flight validation,
/// race-safe active task management, and guaranteed one-shot completion.
internal class TurboHttpExecutor {
  private enum LifecycleState {
    case active
    case shuttingDown
    case shutdown
  }

  private final class TrackedRequest {
    let requestId: String
    private let lock = TurboUnfairLock()
    private var attachedTask: URLSessionDataTask?
    private var attachedContext: TurboTaskContext?
    private var cancelled = false
    private var completed = false

    init(requestId: String) {
      self.requestId = requestId
    }

    var isCancelled: Bool {
      return lock.withLock { cancelled }
    }

    func attach(task: URLSessionDataTask, context: TurboTaskContext) -> Bool {
      return lock.withLock {
        if cancelled {
          return false
        }
        attachedTask = task
        attachedContext = context
        return true
      }
    }

    func cancel() -> (task: URLSessionDataTask?, context: TurboTaskContext?) {
      return lock.withLock {
        cancelled = true
        return (attachedTask, attachedContext)
      }
    }

    func tryClaimCompletion() -> Bool {
      return lock.withLock {
        if completed {
          return false
        }
        completed = true
        return true
      }
    }
  }

  private let sessionManager: TurboSessionManager
  private let lifecycleCondition = NSCondition()
  private let reentrantKey = "io.github.khirohis.flutter_turbo_fetch.reentrant.\(UUID().uuidString)"
  private var state: LifecycleState = .active
  private var inFlightCompletions: Int = 0
  private var activeEntries: [String: [TrackedRequest]] = [:]

  init(sessionManager: TurboSessionManager = TurboSessionManager.shared) {
    self.sessionManager = sessionManager
  }

  // ---------------------------------------------------------------------------
  // Lifecycle & Task Management
  // ---------------------------------------------------------------------------

  var activeTaskCount: Int {
    lifecycleCondition.lock()
    defer { lifecycleCondition.unlock() }
    var total = 0
    for entries in activeEntries.values {
      total += entries.count
    }
    return total
  }

  func hasActiveTask(requestId: String) -> Bool {
    lifecycleCondition.lock()
    defer { lifecycleCondition.unlock() }
    return !(activeEntries[requestId]?.isEmpty ?? true)
  }

  private var isCurrentThreadInReentrantGuard: Bool {
    return (Thread.current.threadDictionary[reentrantKey] as? Int ?? 0) > 0
  }

  private func withReentrantShutdownGuard<T>(_ body: () throws -> T) rethrows -> T {
    let dict = Thread.current.threadDictionary
    let previousDepth = dict[reentrantKey] as? Int ?? 0
    dict[reentrantKey] = previousDepth + 1
    defer {
      if previousDepth == 0 {
        dict.removeObject(forKey: reentrantKey)
      } else {
        dict[reentrantKey] = previousDepth
      }
    }
    return try body()
  }

  func shutdown() {
    // Transition irreversibly to shuttingDown and detach all in-flight entries for this executor
    // while keeping the process-wide URLSession alive for other engines.
    let entriesToCancel: [TrackedRequest] = {
      lifecycleCondition.lock()
      defer { lifecycleCondition.unlock() }
      if state == .active {
        state = .shuttingDown
      }
      var collected: [TrackedRequest] = []
      for entries in activeEntries.values {
        collected.append(contentsOf: entries)
      }
      activeEntries.removeAll()
      if inFlightCompletions == 0 {
        state = .shutdown
        lifecycleCondition.broadcast()
      }
      return collected
    }()

    for entry in entriesToCancel {
      cancelTrackedEntry(entry)
    }

    // Avoid self-deadlock on direct reentrant shutdown() from completion callbacks or configure(_:).
    if isCurrentThreadInReentrantGuard {
      return
    }

    lifecycleCondition.lock()
    while inFlightCompletions > 0 {
      lifecycleCondition.wait()
    }
    state = .shutdown
    lifecycleCondition.broadcast()
    lifecycleCondition.unlock()
  }

  func cancel(requestId: String) {
    guard !requestId.isEmpty else { return }
    let entriesToCancel: [TrackedRequest]? = {
      lifecycleCondition.lock()
      defer { lifecycleCondition.unlock() }
      return activeEntries.removeValue(forKey: requestId)
    }()

    if let entries = entriesToCancel {
      for entry in entries {
        cancelTrackedEntry(entry)
      }
    }
  }

  private func cancelTrackedEntry(_ entry: TrackedRequest) {
    let (task, context) = entry.cancel()
    context?.markCancelled()
    if let task = task {
      sessionManager.removeTask(for: task)
      task.cancel()
    }
  }

  private func removeTrackedEntry(_ entry: TrackedRequest) {
    lifecycleCondition.lock()
    defer { lifecycleCondition.unlock() }
    guard var entries = activeEntries[entry.requestId] else { return }
    entries.removeAll { $0 === entry }
    if entries.isEmpty {
      activeEntries.removeValue(forKey: entry.requestId)
    } else {
      activeEntries[entry.requestId] = entries
    }
  }

  private func decrementInFlightAndNotify() {
    lifecycleCondition.lock()
    inFlightCompletions -= 1
    if inFlightCompletions == 0 {
      if state == .shuttingDown {
        state = .shutdown
      }
      lifecycleCondition.broadcast()
    }
    lifecycleCondition.unlock()
  }

  // ---------------------------------------------------------------------------
  // Request Execution Pipeline
  // ---------------------------------------------------------------------------

  func execute(
    request: TurboHttpRequest,
    onResult: @escaping (TurboHttpResponse) -> Void
  ) {
    // 1. Shutdown check takes precedence over validation, hooks, and session initialization.
    let isAlreadyShutdown: Bool = {
      lifecycleCondition.lock()
      defer { lifecycleCondition.unlock() }
      return state != .active
    }()
    if isAlreadyShutdown {
      onResult(TurboHttpResponse(errorCode: "cancel", errorMessage: "Executor has been shut down."))
      return
    }

    // 2. Common pre-flight validation.
    var urlRequest: URLRequest
    let normalizedMethod: String
    let hasRequestBody: Bool
    do {
      (urlRequest, normalizedMethod, hasRequestBody) = try TurboUrlSessionHelpers.buildUrlRequest(
        from: request
      )
    } catch let TurboRequestBuildError.invalidParameter(message) {
      onResult(TurboHttpResponse(errorCode: "connectionError", errorMessage: message))
      return
    } catch {
      onResult(
        TurboHttpResponse(
          errorCode: "connectionError",
          errorMessage: TurboUrlSessionHelpers.sanitizeString(error.localizedDescription)
        )
      )
      return
    }

    // 3. Register active entry atomically before session initialization.
    let tracked = TrackedRequest(requestId: request.requestId)
    let registered: Bool = {
      lifecycleCondition.lock()
      defer { lifecycleCondition.unlock() }
      guard state == .active else { return false }
      activeEntries[request.requestId, default: []].append(tracked)
      inFlightCompletions += 1
      return true
    }()
    if !registered {
      onResult(TurboHttpResponse(errorCode: "cancel", errorMessage: "Executor has been shut down."))
      return
    }

    let finishOnce: (TurboHttpResponse) -> Void = { [weak self] response in
      guard tracked.tryClaimCompletion() else { return }
      if let self = self {
        self.removeTrackedEntry(tracked)
        defer { self.decrementInFlightAndNotify() }
        self.withReentrantShutdownGuard {
          onResult(response)
        }
      } else {
        onResult(response)
      }
    }

    // 4. Pre-start cancel check prevents invoking factory/session initialization after cancel.
    if tracked.isCancelled {
      finishOnce(TurboHttpResponse(errorCode: "cancel", errorMessage: "Request was cancelled."))
      return
    }

    // 5. Acquire shared URLSession outside internal lifecycle locks with reentrant shutdown guard.
    let session: URLSession
    do {
      session = try withReentrantShutdownGuard {
        try sessionManager.acquireSession()
      }
    } catch {
      if tracked.isCancelled {
        finishOnce(TurboHttpResponse(errorCode: "cancel", errorMessage: "Request was cancelled."))
      } else {
        finishOnce(
          TurboHttpResponse(
            errorCode: "unknown",
            errorMessage: TurboUrlSessionHelpers.sanitizeString(error.localizedDescription)
          )
        )
      }
      return
    }

    // Re-check cancellation after session initialization / configure(_:).
    if tracked.isCancelled {
      finishOnce(TurboHttpResponse(errorCode: "cancel", errorMessage: "Request was cancelled."))
      return
    }

    // Inherit session configuration's timeoutIntervalForRequest and extend only when exceeded.
    urlRequest.timeoutInterval = TurboUrlSessionHelpers.resolvedTimeoutInterval(
      request: request,
      sessionTimeoutInterval: session.configuration.timeoutIntervalForRequest
    )

    let taskContext = TurboTaskContext(
      followRedirects: request.followRedirects,
      allowBadCertificates: request.allowBadCertificates,
      hasRequestBody: hasRequestBody,
      connectTimeoutMs: request.connectTimeoutMs,
      sendTimeoutMs: request.sendTimeoutMs,
      receiveTimeoutMs: request.receiveTimeoutMs,
      timerScheduler: sessionManager.timerScheduler,
      taskProgressProvider: sessionManager.taskProgressProvider
    )

    // Use completionHandler API (never URLSessionDataDelegate) so CFNetwork concatenates chunks in C/C++ layer.
    let task = session.dataTask(with: urlRequest) { [weak sessionManager] data, response, error in
      let resolvedTask = taskContext.task
      let taskSnapshot: TurboTaskContextSnapshot
      if let sessionManager = sessionManager, let resolvedTask = resolvedTask {
        taskSnapshot =
          sessionManager.removeTask(for: resolvedTask)
          ?? taskContext.finishAndSnapshot()
      } else {
        taskSnapshot = taskContext.finishAndSnapshot()
      }

      // Unified completion precedence (darwin-native-layer.md §3):
      // 1. Fired phase timer
      if let timedOutCode = taskSnapshot.timedOutErrorCode {
        let message: String
        if let timeoutMs = taskSnapshot.timedOutTimeoutMs {
          message = "Request timed out (\(timedOutCode) after \(timeoutMs)ms)."
        } else {
          message = "Request timed out (\(timedOutCode))."
        }
        finishOnce(TurboHttpResponse(errorCode: timedOutCode, errorMessage: message))
        return
      }

      // 2. Explicit cancellation / shutdown (overrides late success or non-cancel error)
      if taskSnapshot.isCancelled || tracked.isCancelled {
        finishOnce(TurboHttpResponse(errorCode: "cancel", errorMessage: "Request was cancelled."))
        return
      }

      // 3. Transport / URLSession error
      if let error = error {
        let (errorCode, errorMessage) = TurboUrlSessionHelpers.classifyError(
          error,
          task: resolvedTask,
          context: taskSnapshot,
          request: request
        )
        finishOnce(TurboHttpResponse(errorCode: errorCode, errorMessage: errorMessage))
        return
      }

      // 4. Non-HTTP response
      guard let httpResponse = response as? HTTPURLResponse else {
        finishOnce(
          TurboHttpResponse(
            errorCode: "connectionError",
            errorMessage: "Non-HTTP response received"
          )
        )
        return
      }

      // 5. Uncancelled normal response -> two-stage maxResponseBytes check & sanitized mapping
      finishOnce(
        TurboUrlSessionHelpers.buildResponse(
          httpResponse: httpResponse,
          data: data,
          requestMethod: normalizedMethod,
          maxResponseBytes: request.maxResponseBytes
        )
      )
    }

    taskContext.attachTask(task)
    sessionManager.registerTask(task: task, context: taskContext)
    guard tracked.attach(task: task, context: taskContext) else {
      sessionManager.removeTask(for: task)
      taskContext.markCancelled()
      task.cancel()
      finishOnce(TurboHttpResponse(errorCode: "cancel", errorMessage: "Request was cancelled."))
      return
    }

    taskContext.startTimers(for: task)
    task.resume()
  }
}
