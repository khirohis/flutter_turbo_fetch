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

/// Immutable snapshot of a task context's execution state, safe to inspect without locks.
internal struct TurboTaskContextSnapshot: Equatable {
  let followRedirects: Bool
  let allowBadCertificates: Bool
  let hasRequestBody: Bool
  let isBodySendCompleted: Bool
  let timedOutErrorCode: String?
  let timedOutTimeoutMs: Int64?
}

/// Immutable snapshot of currently armed phase timers for deterministic testing.
internal struct TurboTaskTimerSnapshot: Equatable {
  let isBodySendCompleted: Bool
  let hasConnectTimer: Bool
  let hasSendTimer: Bool
  let hasReceiveTimer: Bool
}

/// Thread-safe per-task execution context tracking redirect policy, certificate trust,
/// body send progress, phase-specific timeout timers, and guaranteed one-shot completion.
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
  private let lock = TurboUnfairLock()

  private weak var attachedTask: URLSessionDataTask?
  private var onResult: ((TurboHttpResponse) -> Void)?
  private var hasCompletedCallback = false

  private var isBodySendCompleted: Bool
  private var didEstablishConnection = false
  private var isFinished = false
  private var isSendTimerDeferred = false
  private var isReceiveTimerDeferred = false
  private var timedOutErrorCode: String?
  private var timedOutTimeoutMs: Int64?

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
    onResult: ((TurboHttpResponse) -> Void)? = nil
  ) {
    self.followRedirects = followRedirects
    self.allowBadCertificates = allowBadCertificates
    self.hasRequestBody = hasRequestBody
    self.connectTimeoutMs = connectTimeoutMs
    self.sendTimeoutMs = sendTimeoutMs
    self.receiveTimeoutMs = receiveTimeoutMs
    self.timerScheduler = timerScheduler
    self.onResult = onResult
    self.isBodySendCompleted = !hasRequestBody
  }

  var task: URLSessionDataTask? {
    return lock.withLock { attachedTask }
  }

  func attachTask(_ task: URLSessionDataTask) {
    lock.withLock { attachedTask = task }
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

  /// Arms initial phase timers outside `lock`. Safe to call after registering the context;
  /// becomes a no-op if the task was already finished or cancelled.
  func startTimers(for task: URLSessionTask) {
    if let connectMs = positiveTimeout(connectTimeoutMs) {
      armTimer(.connect, delayMs: connectMs, for: task)
    }
    if hasRequestBody {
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
      guard !isFinished && timedOutErrorCode == nil else { return }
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

  /// Marks connection/upload complete on redirect response arrival and ensures the receive timer is armed.
  func handleRedirectReceived(for task: URLSessionTask) {
    var connectToCancel: TurboTimerHandle?
    var sendToCancel: TurboTimerHandle?
    var receiveMsToArm: Int64?

    lock.withLock {
      guard !isFinished && timedOutErrorCode == nil else { return }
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
    guard !isFinished && timedOutErrorCode == nil else { return false }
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

  /// Reads `URLSessionTask` progress outside `lock` to prevent AB-BA deadlocks with CFNetwork internals.
  @inline(__always)
  private static func isTaskNetworkIdle(_ task: URLSessionTask) -> Bool {
    return task.countOfBytesSent == 0
      && task.countOfBytesReceived == 0
      && task.response == nil
  }

  private func handleTimerFired(phase: TimerPhase, delayMs: Int64, for task: URLSessionTask) {
    let taskIdle = Self.isTaskNetworkIdle(task)
    var detached: DetachedTimers = (nil, nil, nil)
    var shouldCancelTask = false
    var deferredSendMs: Int64?
    var deferredReceiveMs: Int64?

    lock.withLock {
      guard !isFinished && timedOutErrorCode == nil else { return }

      switch phase {
      case .connect:
        if !didEstablishConnection && taskIdle {
          detached = recordTimeoutLocked(errorCode: phase.errorCode, delayMs: delayMs)
          shouldCancelTask = true
        } else {
          didEstablishConnection = true
          connectTimer = nil
          if isSendTimerDeferred && !isBodySendCompleted {
            isSendTimerDeferred = false
            deferredSendMs = (sendTimer == nil) ? positiveTimeout(sendTimeoutMs) : nil
          }
          if isReceiveTimerDeferred && isBodySendCompleted {
            isReceiveTimerDeferred = false
            deferredReceiveMs = (receiveTimer == nil) ? positiveTimeout(receiveTimeoutMs) : nil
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
    if let sendMs = deferredSendMs {
      armTimer(.send, delayMs: sendMs, for: task)
    }
    if let receiveMs = deferredReceiveMs {
      armTimer(.receive, delayMs: receiveMs, for: task)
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
      hasRequestBody: hasRequestBody,
      isBodySendCompleted: isBodySendCompleted,
      timedOutErrorCode: timedOutErrorCode,
      timedOutTimeoutMs: timedOutTimeoutMs
    )
  }
}
