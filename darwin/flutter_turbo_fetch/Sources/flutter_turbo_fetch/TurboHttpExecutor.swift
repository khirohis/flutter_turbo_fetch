#if os(iOS)
  import Flutter
#elseif os(macOS)
  import FlutterMacOS
#else
  #error("Unsupported platform.")
#endif
import Foundation

/// URLSession request execution and in-flight task management layer responsible for
/// request orchestration, race-safe active task tracking, and guaranteed one-shot completion.
internal class TurboHttpExecutor {
  private final class ActiveTaskEntry {
    private let lock = NSLock()
    private var _task: URLSessionDataTask?
    private var completed = false
    private let onResult: (TurboHttpResponse) -> Void

    init(onResult: @escaping (TurboHttpResponse) -> Void) {
      self.onResult = onResult
    }

    var task: URLSessionDataTask? {
      lock.lock()
      defer { lock.unlock() }
      return _task
    }

    func setTask(_ task: URLSessionDataTask) {
      lock.lock()
      _task = task
      lock.unlock()
    }

    func finishOnce(_ response: TurboHttpResponse) {
      lock.lock()
      if completed {
        lock.unlock()
        return
      }
      completed = true
      lock.unlock()
      onResult(response)
    }
  }

  private let sessionManager: TurboSessionManager
  private let lock = NSLock()
  private var activeTasks: [String: URLSessionDataTask] = [:]

  init(sessionManager: TurboSessionManager = TurboSessionManager()) {
    self.sessionManager = sessionManager
  }

  // ---------------------------------------------------------------------------
  // Lifecycle & Task Management
  // ---------------------------------------------------------------------------

  var activeTaskCount: Int {
    lock.lock()
    defer { lock.unlock() }
    return activeTasks.count
  }

  func hasActiveTask(requestId: String) -> Bool {
    lock.lock()
    defer { lock.unlock() }
    return activeTasks[requestId] != nil
  }

  func shutdown() {
    lock.lock()
    let tasks = Array(activeTasks.values)
    activeTasks.removeAll()
    lock.unlock()

    for task in tasks {
      sessionManager.removeTask(for: task)
      task.cancel()
    }
    sessionManager.shutdown()
  }

  func cancel(requestId: String) {
    lock.lock()
    let task = activeTasks.removeValue(forKey: requestId)
    lock.unlock()

    if let task = task {
      sessionManager.removeTask(for: task)
      task.cancel()
    }
  }

  // ---------------------------------------------------------------------------
  // Request Execution Pipeline
  // ---------------------------------------------------------------------------

  func execute(
    request: TurboHttpRequest,
    onResult: @escaping (TurboHttpResponse) -> Void
  ) {
    let urlRequest: URLRequest
    let normalizedMethod: String
    let hasRequestBody: Bool
    do {
      (urlRequest, normalizedMethod, hasRequestBody) = try TurboUrlSessionHelpers.buildUrlRequest(
        from: request
      )
    } catch let TurboRequestBuildError.invalidParameter(message) {
      onResult(
        TurboHttpResponse(
          errorCode: "connectionError",
          errorMessage: message
        )
      )
      return
    } catch {
      onResult(
        TurboHttpResponse(
          errorCode: "connectionError",
          errorMessage: error.localizedDescription
        )
      )
      return
    }

    let session = sessionManager.acquireSession()
    let entry = ActiveTaskEntry(onResult: onResult)

    // Use completionHandler API (never URLSessionDataDelegate) so CFNetwork concatenates chunks in C/C++ layer.
    let task = session.dataTask(with: urlRequest) { [weak self, weak sessionManager] data, response, error in
      let resolvedTask = entry.task
      let taskSnapshot: TurboTaskContextSnapshot?
      if let self = self {
        taskSnapshot = self.cleanupTask(for: request.requestId, task: resolvedTask)
      } else if let sessionManager = sessionManager, let resolvedTask = resolvedTask {
        taskSnapshot = sessionManager.removeTask(for: resolvedTask)
      } else {
        taskSnapshot = nil
      }

      if let error = error {
        let (errorCode, errorMessage) = TurboUrlSessionHelpers.classifyError(
          error,
          task: resolvedTask,
          context: taskSnapshot,
          request: request
        )
        entry.finishOnce(
          TurboHttpResponse(
            errorCode: errorCode,
            errorMessage: errorMessage
          )
        )
        return
      }

      guard let httpResponse = response as? HTTPURLResponse else {
        entry.finishOnce(
          TurboHttpResponse(
            errorCode: "connectionError",
            errorMessage: "Non-HTTP response received"
          )
        )
        return
      }

      entry.finishOnce(
        TurboUrlSessionHelpers.buildResponse(
          httpResponse: httpResponse,
          data: data,
          requestMethod: normalizedMethod,
          maxResponseBytes: request.maxResponseBytes
        )
      )
    }

    entry.setTask(task)

    // Register delegate context first, then active task map (avoiding nested locks),
    // then arm phase timers (becomes a no-op if cancel/shutdown already ran), then resume.
    let taskContext = sessionManager.registerTask(
      task: task,
      followRedirects: request.followRedirects,
      allowBadCertificates: request.allowBadCertificates,
      hasRequestBody: hasRequestBody,
      connectTimeoutMs: request.connectTimeoutMs,
      sendTimeoutMs: request.sendTimeoutMs,
      receiveTimeoutMs: request.receiveTimeoutMs
    )

    lock.lock()
    activeTasks[request.requestId] = task
    lock.unlock()

    taskContext.startTimers(for: task)
    task.resume()
  }

  private func cleanupTask(
    for requestId: String,
    task: URLSessionDataTask?
  ) -> TurboTaskContextSnapshot? {
    lock.lock()
    if let task = task, activeTasks[requestId] === task {
      activeTasks.removeValue(forKey: requestId)
    }
    lock.unlock()

    guard let task = task else {
      return nil
    }
    return sessionManager.removeTask(for: task)
  }
}
