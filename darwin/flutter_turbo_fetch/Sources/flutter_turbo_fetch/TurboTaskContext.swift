import Foundation
import os

/// Lightweight, non-recursive mutex backed by `os_unfair_lock` with stable heap address
/// compatible with iOS 13+ and macOS 10.15+.
internal final class TurboUnfairLock {
  private let pointer: UnsafeMutablePointer<os_unfair_lock_s>

  init() {
    pointer = .allocate(capacity: 1)
    pointer.initialize(to: os_unfair_lock())
  }

  deinit {
    pointer.deinitialize(count: 1)
    pointer.deallocate()
  }

  @inline(__always)
  func withLock<T>(_ body: () throws -> T) rethrows -> T {
    os_unfair_lock_lock(pointer)
    defer { os_unfair_lock_unlock(pointer) }
    return try body()
  }
}

/// Cancellable handle returned by `TurboTimerScheduler.schedule(afterMs:execute:)`.
internal protocol TurboTimerHandle: AnyObject {
  func cancel()
}

/// Scheduler abstraction enabling deterministic, zero-sleep testing of phase-specific timeouts.
internal protocol TurboTimerScheduler: AnyObject {
  func schedule(afterMs delayMs: Int64, execute work: @escaping () -> Void) -> TurboTimerHandle
}

/// Production `TurboTimerScheduler` backed by `DispatchSourceTimer` so cancelled timers
/// release their GCD/kernel resources and captured closures immediately.
internal final class DispatchTurboTimerScheduler: TurboTimerScheduler {
  static let shared = DispatchTurboTimerScheduler()

  /// Clamps extreme delays (~24.8 days) so nanosecond conversion inside `DispatchTimeInterval`
  /// can never overflow `Int64`.
  private static let maxDelayMs: Int64 = Int64(Int32.max)

  private final class DispatchSourceTimerHandle: TurboTimerHandle {
    private let lock = TurboUnfairLock()
    private var timer: DispatchSourceTimer?

    init(queue: DispatchQueue, delayMs: Int64, work: @escaping () -> Void) {
      let source = DispatchSource.makeTimerSource(queue: queue)
      let clampedMs = Int(min(max(0, delayMs), DispatchTurboTimerScheduler.maxDelayMs))
      source.schedule(
        deadline: .now() + .milliseconds(clampedMs),
        repeating: .never,
        leeway: .milliseconds(1)
      )
      self.timer = source
      source.setEventHandler { [weak self] in
        guard let self = self, self.takeAndCancelTimer() else { return }
        work()
      }
      source.resume()
    }

    func cancel() {
      _ = takeAndCancelTimer()
    }

    private func takeAndCancelTimer() -> Bool {
      let activeTimer: DispatchSourceTimer? = lock.withLock {
        let current = timer
        timer = nil
        return current
      }
      guard let activeTimer = activeTimer else { return false }
      activeTimer.cancel()
      activeTimer.setEventHandler(handler: nil)
      return true
    }

    deinit {
      cancel()
    }
  }

  private let queue: DispatchQueue

  init(label: String = "io.github.khirohis.flutter_turbo_fetch.timers") {
    self.queue = DispatchQueue(label: label, qos: .userInitiated)
  }

  func schedule(afterMs delayMs: Int64, execute work: @escaping () -> Void) -> TurboTimerHandle {
    return DispatchSourceTimerHandle(queue: queue, delayMs: delayMs, work: work)
  }
}

/// Snapshot of observable `URLSessionTask` progress read outside internal locks.
internal struct TurboTaskProgress: Equatable {
  let bytesSent: Int64
  let bytesReceived: Int64
  let responseId: ObjectIdentifier?

  /// Reads live progress from a `URLSessionTask` outside internal locks to prevent AB-BA deadlocks.
  @inline(__always)
  static func read(from task: URLSessionTask) -> TurboTaskProgress {
    return TurboTaskProgress(
      bytesSent: task.countOfBytesSent,
      bytesReceived: task.countOfBytesReceived,
      responseId: task.response.map { ObjectIdentifier($0) }
    )
  }
}

/// Immutable snapshot of a task context's execution state, safe to inspect without locks.
internal struct TurboTaskContextSnapshot: Equatable {
  let followRedirects: Bool
  let allowBadCertificates: Bool
  let hasRequestBody: Bool
  let isBodySendCompleted: Bool
  let timedOutErrorCode: String?
  let timedOutTimeoutMs: Int64?
  let didEstablishConnection: Bool
  let isCancelled: Bool
  let hopBaselineBytesSent: Int64
  let hopBaselineBytesReceived: Int64
  let hopBaselineResponseId: ObjectIdentifier?

  init(
    followRedirects: Bool,
    allowBadCertificates: Bool,
    hasRequestBody: Bool,
    isBodySendCompleted: Bool,
    timedOutErrorCode: String?,
    timedOutTimeoutMs: Int64?,
    didEstablishConnection: Bool = false,
    isCancelled: Bool = false,
    hopBaselineBytesSent: Int64 = 0,
    hopBaselineBytesReceived: Int64 = 0,
    hopBaselineResponseId: ObjectIdentifier? = nil
  ) {
    self.followRedirects = followRedirects
    self.allowBadCertificates = allowBadCertificates
    self.hasRequestBody = hasRequestBody
    self.isBodySendCompleted = isBodySendCompleted
    self.timedOutErrorCode = timedOutErrorCode
    self.timedOutTimeoutMs = timedOutTimeoutMs
    self.didEstablishConnection = didEstablishConnection
    self.isCancelled = isCancelled
    self.hopBaselineBytesSent = hopBaselineBytesSent
    self.hopBaselineBytesReceived = hopBaselineBytesReceived
    self.hopBaselineResponseId = hopBaselineResponseId
  }

  /// Checks whether `task` has made no observable network progress relative to the current hop baseline.
  func isTaskIdleForCurrentHop(_ task: URLSessionTask) -> Bool {
    let responseId = task.response.map { ObjectIdentifier($0) }
    return task.countOfBytesSent <= hopBaselineBytesSent
      && task.countOfBytesReceived <= hopBaselineBytesReceived
      && responseId == hopBaselineResponseId
  }
}

/// Immutable snapshot of currently armed phase timers for deterministic testing.
internal struct TurboTaskTimerSnapshot: Equatable {
  let isBodySendCompleted: Bool
  let hasConnectTimer: Bool
  let hasSendTimer: Bool
  let hasReceiveTimer: Bool
}

/// Thread-safe per-task execution context tracking redirect policy, certificate trust,
/// body send progress, per-hop baseline & phase-specific timeout timers, cancellation state,
/// and guaranteed one-shot completion.
///
/// Lock discipline: `lock` protects only in-memory fields and is NEVER held across
/// `timerScheduler.schedule`, `TurboTimerHandle.cancel`, `URLSessionTask` property reads, or `task.cancel`.
internal final class TurboTaskContext {
  private enum TimerPhase {
    case connect
    case send
    case receive

    var errorCode: String {
      switch self {
      case .connect: return "connectionTimeout"
      case .send: return "sendTimeout"
      case .receive: return "receiveTimeout"
      }
    }
  }

  private typealias DetachedTimers = (TurboTimerHandle?, TurboTimerHandle?, TurboTimerHandle?)

  let followRedirects: Bool
  let allowBadCertificates: Bool
  let hasRequestBody: Bool
  let connectTimeoutMs: Int64?
  let sendTimeoutMs: Int64?
  let receiveTimeoutMs: Int64?

  private let timerScheduler: TurboTimerScheduler
  private let taskProgressProvider: (URLSessionTask) -> TurboTaskProgress
  private let lock = TurboUnfairLock()

  private weak var attachedTask: URLSessionDataTask?
  private var onResult: ((TurboHttpResponse) -> Void)?
  private var hasCompletedCallback = false

  private var currentHopHasRequestBody: Bool
  private var isBodySendCompleted: Bool
  private var didEstablishConnection = false
  private var isFinished = false
  private var isCancelled = false
  private var isSendTimerDeferred = false
  private var isReceiveTimerDeferred = false
  private var timedOutErrorCode: String?
  private var timedOutTimeoutMs: Int64?

  private var hopBaselineBytesSent: Int64 = 0
  private var hopBaselineBytesReceived: Int64 = 0
  private var hopBaselineResponseId: ObjectIdentifier?

  private var connectTimer: TurboTimerHandle?
  private var sendTimer: TurboTimerHandle?
  private var receiveTimer: TurboTimerHandle?

  init(
    followRedirects: Bool,
    allowBadCertificates: Bool,
    hasRequestBody: Bool,
    connectTimeoutMs: Int64? = nil,
    sendTimeoutMs: Int64? = nil,
    receiveTimeoutMs: Int64? = nil,
    timerScheduler: TurboTimerScheduler = DispatchTurboTimerScheduler.shared,
    taskProgressProvider: @escaping (URLSessionTask) -> TurboTaskProgress = TurboTaskProgress.read(from:),
    onResult: ((TurboHttpResponse) -> Void)? = nil
  ) {
    self.followRedirects = followRedirects
    self.allowBadCertificates = allowBadCertificates
    self.hasRequestBody = hasRequestBody
    self.currentHopHasRequestBody = hasRequestBody
    self.connectTimeoutMs = connectTimeoutMs
    self.sendTimeoutMs = sendTimeoutMs
    self.receiveTimeoutMs = receiveTimeoutMs
    self.timerScheduler = timerScheduler
    self.taskProgressProvider = taskProgressProvider
    self.onResult = onResult
    self.isBodySendCompleted = !hasRequestBody
  }

  var task: URLSessionDataTask? {
    return lock.withLock { attachedTask }
  }

  var isCancelledOrFinished: Bool {
    return lock.withLock { isCancelled || isFinished }
  }

  func attachTask(_ task: URLSessionDataTask) {
    lock.withLock { attachedTask = task }
  }

  /// Marks this context as explicitly cancelled, prevents any new timers from firing, and
  /// immediately cancels all currently armed timers (preserving any already-fired timeout).
  func markCancelled() {
    let detached: DetachedTimers = lock.withLock {
      isCancelled = true
      isFinished = true
      return detachAllTimersLocked()
    }
    cancelTimers(detached)
  }

  /// Invokes the registered `onResult` callback at most once and immediately releases its reference.
  func finishOnce(_ response: TurboHttpResponse) {
    let callback: ((TurboHttpResponse) -> Void)? = lock.withLock {
      if hasCompletedCallback { return nil }
      hasCompletedCallback = true
      let pending = onResult
      onResult = nil
      return pending
    }
    callback?(response)
  }

  /// Arms phase timers for the current hop outside `lock`. Safe to call after registering the context;
  /// becomes a no-op if the task was already finished, cancelled, or timed out.
  func startTimers(for task: URLSessionTask) {
    let hopHasBody = lock.withLock { currentHopHasRequestBody }
    if let connectMs = positiveTimeout(connectTimeoutMs) {
      armTimer(.connect, delayMs: connectMs, for: task)
    }
    if hopHasBody {
      if let sendMs = positiveTimeout(sendTimeoutMs) {
        armTimer(.send, delayMs: sendMs, for: task)
      }
    } else if let receiveMs = positiveTimeout(receiveTimeoutMs) {
      armTimer(.receive, delayMs: receiveMs, for: task)
    }
  }

  /// Records body upload progress: cancels the connect timer on first bytes, re-arms a deferred
  /// send timer if needed, and transitions from send to receive phase upon upload completion.
  func handleBodySendProgress(
    totalBytesSent: Int64,
    totalBytesExpectedToSend: Int64,
    for task: URLSessionTask
  ) {
    var connectToCancel: TurboTimerHandle?
    var sendToCancel: TurboTimerHandle?
    var phaseToArm: (TimerPhase, Int64)?

    lock.withLock {
      guard !isFinished && !isCancelled && timedOutErrorCode == nil else { return }
      didEstablishConnection = true
      connectToCancel = takeTimerLocked(.connect)

      if totalBytesExpectedToSend > 0
        && totalBytesSent >= totalBytesExpectedToSend
        && !isBodySendCompleted
      {
        isBodySendCompleted = true
        isSendTimerDeferred = false
        sendToCancel = takeTimerLocked(.send)
        if let receiveMs = positiveTimeout(receiveTimeoutMs), receiveTimer == nil {
          isReceiveTimerDeferred = false
          phaseToArm = (.receive, receiveMs)
        }
      } else if !isBodySendCompleted && isSendTimerDeferred {
        isSendTimerDeferred = false
        if let sendMs = positiveTimeout(sendTimeoutMs), sendTimer == nil {
          phaseToArm = (.send, sendMs)
        }
      }
    }

    connectToCancel?.cancel()
    sendToCancel?.cancel()
    if let (phase, delayMs) = phaseToArm {
      armTimer(phase, delayMs: delayMs, for: task)
    }
  }

  /// Handles an HTTP redirect response:
  /// - When `following == true`, records the current task progress as the next-hop baseline, resets
  ///   hop state according to whether `newRequest` carries a body (e.g. 307/308), cancels previous
  ///   hop timers, and re-arms timers for the next hop.
  /// - When `following == false`, marks connection/upload complete for the terminal 3xx response
  ///   and ensures only the receive timer is armed.
  func handleRedirectReceived(
    for task: URLSessionTask,
    following: Bool = false,
    newRequest: URLRequest? = nil
  ) {
    let progress = taskProgressProvider(task)

    if following {
      let nextHasBody: Bool
      if let req = newRequest {
        nextHasBody = !(req.httpBody?.isEmpty ?? true) || (req.httpBodyStream != nil)
      } else {
        nextHasBody = false
      }

      var detached: DetachedTimers = (nil, nil, nil)
      var shouldRearm = false

      lock.withLock {
        guard !isFinished && !isCancelled && timedOutErrorCode == nil else { return }
        detached = detachAllTimersLocked()
        hopBaselineBytesSent = progress.bytesSent
        hopBaselineBytesReceived = progress.bytesReceived
        hopBaselineResponseId = progress.responseId
        didEstablishConnection = false
        currentHopHasRequestBody = nextHasBody
        isBodySendCompleted = !nextHasBody
        isSendTimerDeferred = false
        isReceiveTimerDeferred = false
        shouldRearm = true
      }

      cancelTimers(detached)
      if shouldRearm {
        startTimers(for: task)
      }
      return
    }

    var connectToCancel: TurboTimerHandle?
    var sendToCancel: TurboTimerHandle?
    var receiveMsToArm: Int64?

    lock.withLock {
      guard !isFinished && !isCancelled && timedOutErrorCode == nil else { return }
      didEstablishConnection = true
      isBodySendCompleted = true
      isSendTimerDeferred = false
      isReceiveTimerDeferred = false
      connectToCancel = takeTimerLocked(.connect)
      sendToCancel = takeTimerLocked(.send)
      if let receiveMs = positiveTimeout(receiveTimeoutMs), receiveTimer == nil {
        receiveMsToArm = receiveMs
      }
    }

    connectToCancel?.cancel()
    sendToCancel?.cancel()
    if let receiveMs = receiveMsToArm {
      armTimer(.receive, delayMs: receiveMs, for: task)
    }
  }

  /// Marks the context finished, cancels all active timers, and returns an immutable final snapshot.
  @discardableResult
  func finishAndSnapshot() -> TurboTaskContextSnapshot {
    let (detached, finalSnapshot): (DetachedTimers, TurboTaskContextSnapshot) = lock.withLock {
      isFinished = true
      return (detachAllTimersLocked(), makeSnapshotLocked())
    }
    cancelTimers(detached)
    return finalSnapshot
  }

  func snapshot() -> TurboTaskContextSnapshot {
    return lock.withLock { makeSnapshotLocked() }
  }

  func timerSnapshot() -> TurboTaskTimerSnapshot {
    return lock.withLock {
      TurboTaskTimerSnapshot(
        isBodySendCompleted: isBodySendCompleted,
        hasConnectTimer: connectTimer != nil,
        hasSendTimer: sendTimer != nil,
        hasReceiveTimer: receiveTimer != nil
      )
    }
  }

  // ---------------------------------------------------------------------------
  // Internal Timer Scheduling & Callbacks (Lock-Free External Calls)
  // ---------------------------------------------------------------------------

  @inline(__always)
  private func positiveTimeout(_ ms: Int64?) -> Int64? {
    guard let ms = ms, ms > 0 else { return nil }
    return ms
  }

  private func canArmLocked(_ phase: TimerPhase) -> Bool {
    guard !isFinished && !isCancelled && timedOutErrorCode == nil else { return false }
    switch phase {
    case .connect: return !didEstablishConnection && connectTimer == nil
    case .send: return !isBodySendCompleted && sendTimer == nil
    case .receive: return receiveTimer == nil
    }
  }

  private func storeTimerLocked(_ phase: TimerPhase, handle: TurboTimerHandle) {
    switch phase {
    case .connect: connectTimer = handle
    case .send: sendTimer = handle
    case .receive: receiveTimer = handle
    }
  }

  private func takeTimerLocked(_ phase: TimerPhase) -> TurboTimerHandle? {
    let current: TurboTimerHandle?
    switch phase {
    case .connect:
      current = connectTimer
      connectTimer = nil
    case .send:
      current = sendTimer
      sendTimer = nil
    case .receive:
      current = receiveTimer
      receiveTimer = nil
    }
    return current
  }

  private func armTimer(_ phase: TimerPhase, delayMs: Int64, for task: URLSessionTask) {
    guard lock.withLock({ canArmLocked(phase) }) else { return }

    let handle = timerScheduler.schedule(afterMs: delayMs) { [weak self, weak task] in
      guard let self = self, let task = task else { return }
      self.handleTimerFired(phase: phase, delayMs: delayMs, for: task)
    }

    let accepted: Bool = lock.withLock {
      guard canArmLocked(phase) else { return false }
      storeTimerLocked(phase, handle: handle)
      return true
    }
    if !accepted {
      handle.cancel()
    }
  }

  @inline(__always)
  private func isTaskIdleLocked(_ progress: TurboTaskProgress) -> Bool {
    return progress.bytesSent <= hopBaselineBytesSent
      && progress.bytesReceived <= hopBaselineBytesReceived
      && progress.responseId == hopBaselineResponseId
  }

  private func handleTimerFired(phase: TimerPhase, delayMs: Int64, for task: URLSessionTask) {
    let progress = taskProgressProvider(task)
    var detached: DetachedTimers = (nil, nil, nil)
    var shouldCancelTask = false

    lock.withLock {
      guard !isFinished && !isCancelled && timedOutErrorCode == nil else { return }
      let taskIdle = isTaskIdleLocked(progress)

      switch phase {
      case .connect:
        if !didEstablishConnection && taskIdle {
          detached = recordTimeoutLocked(errorCode: phase.errorCode, delayMs: delayMs)
          shouldCancelTask = true
        } else {
          didEstablishConnection = true
          connectTimer = nil
          if isSendTimerDeferred && !isBodySendCompleted,
             let sendMs = positiveTimeout(sendTimeoutMs)
          {
            // Send timer was already deferred before connect expired; conclude immediately without
            // adding another full sendTimeoutMs delay.
            isSendTimerDeferred = false
            detached = recordTimeoutLocked(errorCode: TimerPhase.send.errorCode, delayMs: sendMs)
            shouldCancelTask = true
          } else if isReceiveTimerDeferred && isBodySendCompleted,
                    let receiveMs = positiveTimeout(receiveTimeoutMs)
          {
            // Receive timer was already deferred before connect expired; conclude immediately
            // without adding another full receiveTimeoutMs delay.
            isReceiveTimerDeferred = false
            detached = recordTimeoutLocked(
              errorCode: TimerPhase.receive.errorCode,
              delayMs: receiveMs
            )
            shouldCancelTask = true
          }
        }

      case .send:
        guard !isBodySendCompleted else { return }
        if connectTimer != nil && !didEstablishConnection && taskIdle {
          sendTimer = nil
          isSendTimerDeferred = true
        } else {
          detached = recordTimeoutLocked(errorCode: phase.errorCode, delayMs: delayMs)
          shouldCancelTask = true
        }

      case .receive:
        if connectTimer != nil && !didEstablishConnection && taskIdle {
          receiveTimer = nil
          isReceiveTimerDeferred = true
        } else {
          detached = recordTimeoutLocked(errorCode: phase.errorCode, delayMs: delayMs)
          shouldCancelTask = true
        }
      }
    }

    cancelTimers(detached)
    if shouldCancelTask {
      task.cancel()
    }
  }

  private func recordTimeoutLocked(errorCode: String, delayMs: Int64) -> DetachedTimers {
    timedOutErrorCode = errorCode
    timedOutTimeoutMs = delayMs
    return detachAllTimersLocked()
  }

  private func cancelTimers(_ timers: DetachedTimers) {
    timers.0?.cancel()
    timers.1?.cancel()
    timers.2?.cancel()
  }

  private func detachAllTimersLocked() -> DetachedTimers {
    let result = (connectTimer, sendTimer, receiveTimer)
    connectTimer = nil
    sendTimer = nil
    receiveTimer = nil
    return result
  }

  private func makeSnapshotLocked() -> TurboTaskContextSnapshot {
    return TurboTaskContextSnapshot(
      followRedirects: followRedirects,
      allowBadCertificates: allowBadCertificates,
      hasRequestBody: currentHopHasRequestBody,
      isBodySendCompleted: isBodySendCompleted,
      timedOutErrorCode: timedOutErrorCode,
      timedOutTimeoutMs: timedOutTimeoutMs,
      didEstablishConnection: didEstablishConnection,
      isCancelled: isCancelled,
      hopBaselineBytesSent: hopBaselineBytesSent,
      hopBaselineBytesReceived: hopBaselineBytesReceived,
      hopBaselineResponseId: hopBaselineResponseId
    )
  }
}
