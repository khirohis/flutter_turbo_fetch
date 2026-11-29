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
  private let sessionManager: TurboSessionManager
  private let lock = TurboUnfairLock()
  private var activeTasks: [String: URLSessionDataTask] = [:]

  init(sessionManager: TurboSessionManager = TurboSessionManager()) {
    self.sessionManager = sessionManager
  }

  // ---------------------------------------------------------------------------
  // Lifecycle & Task Management
  // ---------------------------------------------------------------------------

  var activeTaskCount: Int {
    return lock.withLock { activeTasks.count }
  }

  func hasActiveTask(requestId: String) -> Bool {
    return lock.withLock { activeTasks[requestId] != nil }
  }

  func shutdown() {
    // Advance session generation first so any concurrent `execute()` observes shutdown
    // before registering or resuming a task on the invalidated session.
    let sessionToInvalidate = sessionManager.detachSessionAndAdvanceGeneration()

    let tasks: [URLSessionDataTask] = lock.withLock {
      let values = Array(activeTasks.values)
      activeTasks.removeAll()
      return values
    }

    for task in tasks {
      sessionManager.removeTask(for: task)
      task.cancel()
    }
    sessionToInvalidate?.invalidateAndCancel()
  }

  func cancel(requestId: String) {
    let task: URLSessionDataTask? = lock.withLock {
      activeTasks.removeValue(forKey: requestId)
    }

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

    let (session, generation) = sessionManager.acquireSessionWithGeneration()
    let taskContext = TurboTaskContext(
      followRedirects: request.followRedirects,
      allowBadCertificates: request.allowBadCertificates,
      hasRequestBody: hasRequestBody,
      connectTimeoutMs: request.connectTimeoutMs,
      sendTimeoutMs: request.sendTimeoutMs,
      receiveTimeoutMs: request.receiveTimeoutMs,
      timerScheduler: sessionManager.timerScheduler,
      onResult: onResult
    )

    // Use completionHandler API (never URLSessionDataDelegate) so CFNetwork concatenates chunks in C/C++ layer.
    let task = session.dataTask(with: urlRequest) { [weak self, weak sessionManager] data, response, error in
      let resolvedTask = taskContext.task
      let taskSnapshot: TurboTaskContextSnapshot
      if let self = self {
        taskSnapshot =
          self.cleanupTask(for: request.requestId, task: resolvedTask)
          ?? taskContext.finishAndSnapshot()
      } else if let sessionManager = sessionManager, let resolvedTask = resolvedTask {
        taskSnapshot =
          sessionManager.removeTask(for: resolvedTask)
          ?? taskContext.finishAndSnapshot()
      } else {
        taskSnapshot = taskContext.finishAndSnapshot()
      }

      if let error = error {
        let (errorCode, errorMessage) = TurboUrlSessionHelpers.classifyError(
          error,
          task: resolvedTask,
          context: taskSnapshot,
          request: request
        )
        taskContext.finishOnce(
          TurboHttpResponse(
            errorCode: errorCode,
            errorMessage: errorMessage
          )
        )
        return
      }

      guard let httpResponse = response as? HTTPURLResponse else {
        taskContext.finishOnce(
          TurboHttpResponse(
            errorCode: "connectionError",
            errorMessage: "Non-HTTP response received"
          )
        )
        return
      }

      taskContext.finishOnce(
        TurboUrlSessionHelpers.buildResponse(
          httpResponse: httpResponse,
          data: data,
          requestMethod: normalizedMethod,
          maxResponseBytes: request.maxResponseBytes
        )
      )
    }

    taskContext.attachTask(task)

    // Register delegate context under the expected session generation (avoiding nested locks).
    // If `shutdown()` intervened, cancel without resuming on an invalidated URLSession.
    guard sessionManager.registerTask(
      task: task,
      context: taskContext,
      expectedGeneration: generation
    ) else {
      taskContext.finishAndSnapshot()
      task.cancel()
      taskContext.finishOnce(
        TurboHttpResponse(
          errorCode: "cancel",
          errorMessage: "Request cancelled due to session shutdown."
        )
      )
      return
    }

    lock.withLock {
      activeTasks[request.requestId] = task
    }

    // Re-check generation after publishing to `activeTasks` to close the window where `shutdown()`
    // drained `activeTasks` before this insertion completed.
    guard sessionManager.isCurrentGeneration(generation) else {
      _ = cleanupTask(for: request.requestId, task: task)
      taskContext.finishAndSnapshot()
      task.cancel()
      taskContext.finishOnce(
        TurboHttpResponse(
          errorCode: "cancel",
          errorMessage: "Request cancelled due to session shutdown."
        )
      )
      return
    }

    taskContext.startTimers(for: task)
    task.resume()
  }

  private func cleanupTask(
    for requestId: String,
    task: URLSessionDataTask?
  ) -> TurboTaskContextSnapshot? {
    if let task = task {
      lock.withLock {
        if activeTasks[requestId] === task {
          activeTasks.removeValue(forKey: requestId)
        }
      }
      return sessionManager.removeTask(for: task)
    }
    return nil
  }
}
