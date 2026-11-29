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
  func lock() {
    os_unfair_lock_lock(pointer)
  }

  @inline(__always)
  func unlock() {
    os_unfair_lock_unlock(pointer)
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
        guard let self = self else { return }
        let activeTimer: DispatchSourceTimer? = self.lock.withLock {
          let current = self.timer
          self.timer = nil
          return current
        }
        guard let activeTimer = activeTimer else { return }
        activeTimer.cancel()
        activeTimer.setEventHandler(handler: nil)
        work()
      }
      source.resume()
    }

    func cancel() {
      let activeTimer: DispatchSourceTimer? = lock.withLock {
        let current = timer
        timer = nil
        return current
      }
      if let activeTimer = activeTimer {
        activeTimer.cancel()
        activeTimer.setEventHandler(handler: nil)
      }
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
    lock.withLock {
      attachedTask = task
    }
  }

  /// Invokes the registered `onResult` callback at most once and immediately releases its reference.
  func finishOnce(_ response: TurboHttpResponse) {
    let callback: ((TurboHttpResponse) -> Void)? = lock.withLock {
      if hasCompletedCallback {
        return nil
      }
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
    let plan: (connectMs: Int64?, sendMs: Int64?, receiveMs: Int64?) = lock.withLock {
      guard !isFinished, timedOutErrorCode == nil else {
        return (nil, nil, nil)
      }
      let cMs = (connectTimeoutMs.flatMap { $0 > 0 ? $0 : nil } != nil && connectTimer == nil)
        ? connectTimeoutMs : nil
      let sMs: Int64?
      let rMs: Int64?
      if hasRequestBody {
        sMs = (sendTimeoutMs.flatMap { $0 > 0 ? $0 : nil } != nil && sendTimer == nil)
          ? sendTimeoutMs : nil
        rMs = nil
      } else {
        sMs = nil
        rMs = (receiveTimeoutMs.flatMap { $0 > 0 ? $0 : nil } != nil && receiveTimer == nil)
          ? receiveTimeoutMs : nil
      }
      return (cMs, sMs, rMs)
    }

    if let connectMs = plan.connectMs {
      armTimer(.connect, delayMs: connectMs, for: task)
    }
    if let sendMs = plan.sendMs {
      armTimer(.send, delayMs: sendMs, for: task)
    }
    if let receiveMs = plan.receiveMs {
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
    var receiveMsToArm: Int64?
    var sendMsToArm: Int64?

    lock.lock()
    if !isFinished && timedOutErrorCode == nil {
      didEstablishConnection = true
      if let activeConnect = connectTimer {
        connectToCancel = activeConnect
        connectTimer = nil
      }

      if totalBytesExpectedToSend > 0
        && totalBytesSent >= totalBytesExpectedToSend
        && !isBodySendCompleted
      {
        isBodySendCompleted = true
        isSendTimerDeferred = false
        if let activeSend = sendTimer {
          sendToCancel = activeSend
          sendTimer = nil
        }

        if let receiveMs = receiveTimeoutMs, receiveMs > 0, receiveTimer == nil {
          isReceiveTimerDeferred = false
          receiveMsToArm = receiveMs
        }
      } else if !isBodySendCompleted && isSendTimerDeferred {
        isSendTimerDeferred = false
        if let sendMs = sendTimeoutMs, sendMs > 0, sendTimer == nil {
          sendMsToArm = sendMs
        }
      }
    }
    lock.unlock()

    connectToCancel?.cancel()
    sendToCancel?.cancel()
    if let receiveMs = receiveMsToArm {
      armTimer(.receive, delayMs: receiveMs, for: task)
    }
    if let sendMs = sendMsToArm {
      armTimer(.send, delayMs: sendMs, for: task)
    }
  }

  /// Marks connection/upload complete on redirect response arrival and ensures the receive timer is armed.
  func handleRedirectReceived(for task: URLSessionTask) {
    var connectToCancel: TurboTimerHandle?
    var sendToCancel: TurboTimerHandle?
    var receiveMsToArm: Int64?

    lock.lock()
    if !isFinished && timedOutErrorCode == nil {
      didEstablishConnection = true
      isBodySendCompleted = true
      isSendTimerDeferred = false
      isReceiveTimerDeferred = false

      if let activeConnect = connectTimer {
        connectToCancel = activeConnect
        connectTimer = nil
      }
      if let activeSend = sendTimer {
        sendToCancel = activeSend
        sendTimer = nil
      }
      if let receiveMs = receiveTimeoutMs, receiveMs > 0, receiveTimer == nil {
        receiveMsToArm = receiveMs
      }
    }
    lock.unlock()

    connectToCancel?.cancel()
    sendToCancel?.cancel()
    if let receiveMs = receiveMsToArm {
      armTimer(.receive, delayMs: receiveMs, for: task)
    }
  }

  /// Marks the context finished, cancels all active timers, and returns an immutable final snapshot.
  @discardableResult
  func finishAndSnapshot() -> TurboTaskContextSnapshot {
    lock.lock()
    isFinished = true
    let detached = detachAllTimersLocked()
    let finalSnapshot = makeSnapshotLocked()
    lock.unlock()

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

  private func armTimer(_ phase: TimerPhase, delayMs: Int64, for task: URLSessionTask) {
    let stillActive: Bool = lock.withLock {
      guard !isFinished && timedOutErrorCode == nil else { return false }
      switch phase {
      case .connect:
        return !didEstablishConnection && connectTimer == nil
      case .send:
        return !isBodySendCompleted && sendTimer == nil
      case .receive:
        return receiveTimer == nil
      }
    }
    guard stillActive else { return }

    let handle: TurboTimerHandle
    switch phase {
    case .connect:
      handle = timerScheduler.schedule(afterMs: delayMs) { [weak self, weak task] in
        guard let self = self, let task = task else { return }
        self.handleConnectTimerFired(delayMs: delayMs, for: task)
      }
    case .send:
      handle = timerScheduler.schedule(afterMs: delayMs) { [weak self, weak task] in
        guard let self = self, let task = task else { return }
        self.handleSendTimerFired(delayMs: delayMs, for: task)
      }
    case .receive:
      handle = timerScheduler.schedule(afterMs: delayMs) { [weak self, weak task] in
        guard let self = self, let task = task else { return }
        self.handleReceiveTimerFired(delayMs: delayMs, for: task)
      }
    }

    let shouldCancelHandle: Bool = lock.withLock {
      guard !isFinished && timedOutErrorCode == nil else { return true }
      switch phase {
      case .connect:
        if didEstablishConnection || connectTimer != nil { return true }
        connectTimer = handle
        return false
      case .send:
        if isBodySendCompleted || sendTimer != nil { return true }
        sendTimer = handle
        return false
      case .receive:
        if receiveTimer != nil { return true }
        receiveTimer = handle
        return false
      }
    }
    if shouldCancelHandle {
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

  private func handleConnectTimerFired(delayMs: Int64, for task: URLSessionTask) {
    let taskIdle = Self.isTaskNetworkIdle(task)
    var detached: DetachedTimers = (nil, nil, nil)
    var shouldCancelTask = false
    var deferredSendMs: Int64?
    var deferredReceiveMs: Int64?

    lock.lock()
    if !isFinished && timedOutErrorCode == nil {
      if !didEstablishConnection && taskIdle {
        detached = recordTimeoutLocked(errorCode: "connectionTimeout", delayMs: delayMs)
        shouldCancelTask = true
      } else {
        didEstablishConnection = true
        connectTimer = nil
        if isSendTimerDeferred && !isBodySendCompleted {
          isSendTimerDeferred = false
          if let sendMs = sendTimeoutMs, sendMs > 0, sendTimer == nil {
            deferredSendMs = sendMs
          }
        }
        if isReceiveTimerDeferred && isBodySendCompleted {
          isReceiveTimerDeferred = false
          if let receiveMs = receiveTimeoutMs, receiveMs > 0, receiveTimer == nil {
            deferredReceiveMs = receiveMs
          }
        }
      }
    }
    lock.unlock()

    completeTimeoutActions(detached: detached, shouldCancelTask: shouldCancelTask, task: task)
    if let sendMs = deferredSendMs {
      armTimer(.send, delayMs: sendMs, for: task)
    }
    if let receiveMs = deferredReceiveMs {
      armTimer(.receive, delayMs: receiveMs, for: task)
    }
  }

  private func handleSendTimerFired(delayMs: Int64, for task: URLSessionTask) {
    let taskIdle = Self.isTaskNetworkIdle(task)
    var detached: DetachedTimers = (nil, nil, nil)
    var shouldCancelTask = false

    lock.lock()
    if !isFinished && timedOutErrorCode == nil && !isBodySendCompleted {
      if connectTimer != nil && !didEstablishConnection && taskIdle {
        // Still establishing connection within connectTimeoutMs: defer send timeout until connected.
        sendTimer = nil
        isSendTimerDeferred = true
      } else {
        detached = recordTimeoutLocked(errorCode: "sendTimeout", delayMs: delayMs)
        shouldCancelTask = true
      }
    }
    lock.unlock()

    completeTimeoutActions(detached: detached, shouldCancelTask: shouldCancelTask, task: task)
  }

  private func handleReceiveTimerFired(delayMs: Int64, for task: URLSessionTask) {
    let taskIdle = Self.isTaskNetworkIdle(task)
    var detached: DetachedTimers = (nil, nil, nil)
    var shouldCancelTask = false

    lock.lock()
    if !isFinished && timedOutErrorCode == nil {
      if connectTimer != nil && !didEstablishConnection && taskIdle {
        // Still establishing connection within connectTimeoutMs: defer receive timeout until connected.
        receiveTimer = nil
        isReceiveTimerDeferred = true
      } else {
        detached = recordTimeoutLocked(errorCode: "receiveTimeout", delayMs: delayMs)
        shouldCancelTask = true
      }
    }
    lock.unlock()

    completeTimeoutActions(detached: detached, shouldCancelTask: shouldCancelTask, task: task)
  }

  private func recordTimeoutLocked(errorCode: String, delayMs: Int64) -> DetachedTimers {
    timedOutErrorCode = errorCode
    timedOutTimeoutMs = delayMs
    return detachAllTimersLocked()
  }

  private func completeTimeoutActions(
    detached: DetachedTimers,
    shouldCancelTask: Bool,
    task: URLSessionTask
  ) {
    cancelTimers(detached)
    if shouldCancelTask {
      task.cancel()
    }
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
