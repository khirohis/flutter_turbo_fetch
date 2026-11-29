import Foundation

/// Cancellable handle returned by `TurboTimerScheduler.schedule(afterMs:execute:)`.
internal protocol TurboTimerHandle: AnyObject {
  func cancel()
}

/// Scheduler abstraction enabling deterministic, zero-sleep testing of phase-specific timeouts.
internal protocol TurboTimerScheduler: AnyObject {
  func schedule(afterMs delayMs: Int64, execute work: @escaping () -> Void) -> TurboTimerHandle
}

/// Production `TurboTimerScheduler` backed by a dedicated serial `DispatchQueue`.
internal final class DispatchTurboTimerScheduler: TurboTimerScheduler {
  static let shared = DispatchTurboTimerScheduler()

  private final class DispatchTimerHandle: TurboTimerHandle {
    private let workItem: DispatchWorkItem

    init(workItem: DispatchWorkItem) {
      self.workItem = workItem
    }

    func cancel() {
      workItem.cancel()
    }
  }

  private let queue: DispatchQueue

  init(label: String = "io.github.khirohis.flutter_turbo_fetch.timers") {
    self.queue = DispatchQueue(label: label)
  }

  func schedule(afterMs delayMs: Int64, execute work: @escaping () -> Void) -> TurboTimerHandle {
    let workItem = DispatchWorkItem(block: work)
    let clampedMs = Int(clamping: max(0, delayMs))
    queue.asyncAfter(deadline: .now() + .milliseconds(clampedMs), execute: workItem)
    return DispatchTimerHandle(workItem: workItem)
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
/// body send progress, and phase-specific timeout timers.
internal final class TurboTaskContext {
  let followRedirects: Bool
  let allowBadCertificates: Bool
  let hasRequestBody: Bool
  let connectTimeoutMs: Int64?
  let sendTimeoutMs: Int64?
  let receiveTimeoutMs: Int64?

  private let timerScheduler: TurboTimerScheduler
  private let lock = NSLock()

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
    timerScheduler: TurboTimerScheduler = DispatchTurboTimerScheduler.shared
  ) {
    self.followRedirects = followRedirects
    self.allowBadCertificates = allowBadCertificates
    self.hasRequestBody = hasRequestBody
    self.connectTimeoutMs = connectTimeoutMs
    self.sendTimeoutMs = sendTimeoutMs
    self.receiveTimeoutMs = receiveTimeoutMs
    self.timerScheduler = timerScheduler
    self.isBodySendCompleted = !hasRequestBody
  }

  /// Arms initial phase timers. Safe to call after registering the context in the delegate map;
  /// becomes a no-op if the task was already finished or cancelled.
  func startTimers(for task: URLSessionTask) {
    lock.lock()
    defer { lock.unlock() }

    guard !isFinished, timedOutErrorCode == nil else {
      return
    }

    if let connectMs = connectTimeoutMs, connectMs > 0, connectTimer == nil {
      connectTimer = scheduleConnectTimer(delayMs: connectMs, for: task)
    }

    if hasRequestBody {
      if let sendMs = sendTimeoutMs, sendMs > 0, sendTimer == nil {
        sendTimer = scheduleSendTimer(delayMs: sendMs, for: task)
      }
    } else if let receiveMs = receiveTimeoutMs, receiveMs > 0, receiveTimer == nil {
      receiveTimer = scheduleReceiveTimer(delayMs: receiveMs, for: task)
    }
  }

  /// Records body upload progress: cancels the connect timer on first bytes, re-arms a deferred
  /// send timer if needed, and transitions from send to receive phase upon upload completion.
  func handleBodySendProgress(
    totalBytesSent: Int64,
    totalBytesExpectedToSend: Int64,
    for task: URLSessionTask
  ) {
    var timersToCancel: [TurboTimerHandle] = []

    lock.lock()
    if !isFinished && timedOutErrorCode == nil {
      didEstablishConnection = true
      if let activeConnect = connectTimer {
        timersToCancel.append(activeConnect)
        connectTimer = nil
      }

      if totalBytesExpectedToSend > 0
        && totalBytesSent >= totalBytesExpectedToSend
        && !isBodySendCompleted
      {
        isBodySendCompleted = true
        isSendTimerDeferred = false
        if let activeSend = sendTimer {
          timersToCancel.append(activeSend)
          sendTimer = nil
        }

        if let receiveMs = receiveTimeoutMs, receiveMs > 0, receiveTimer == nil {
          isReceiveTimerDeferred = false
          receiveTimer = scheduleReceiveTimer(delayMs: receiveMs, for: task)
        }
      } else if !isBodySendCompleted && isSendTimerDeferred {
        isSendTimerDeferred = false
        if let sendMs = sendTimeoutMs, sendMs > 0, sendTimer == nil {
          sendTimer = scheduleSendTimer(delayMs: sendMs, for: task)
        }
      }
    }
    lock.unlock()

    for timer in timersToCancel {
      timer.cancel()
    }
  }

  /// Marks connection/upload complete on redirect response arrival and ensures the receive timer is armed.
  func handleRedirectReceived(for task: URLSessionTask) {
    var timersToCancel: [TurboTimerHandle] = []

    lock.lock()
    if !isFinished && timedOutErrorCode == nil {
      didEstablishConnection = true
      isBodySendCompleted = true
      isSendTimerDeferred = false
      isReceiveTimerDeferred = false

      if let activeConnect = connectTimer {
        timersToCancel.append(activeConnect)
        connectTimer = nil
      }
      if let activeSend = sendTimer {
        timersToCancel.append(activeSend)
        sendTimer = nil
      }
      if let receiveMs = receiveTimeoutMs, receiveMs > 0, receiveTimer == nil {
        receiveTimer = scheduleReceiveTimer(delayMs: receiveMs, for: task)
      }
    }
    lock.unlock()

    for timer in timersToCancel {
      timer.cancel()
    }
  }

  /// Marks the context finished, cancels all active timers, and returns an immutable final snapshot.
  @discardableResult
  func finishAndSnapshot() -> TurboTaskContextSnapshot {
    lock.lock()
    isFinished = true
    let timersToCancel = detachAllTimersLocked()
    let finalSnapshot = makeSnapshotLocked()
    lock.unlock()

    for timer in timersToCancel {
      timer.cancel()
    }
    return finalSnapshot
  }

  func snapshot() -> TurboTaskContextSnapshot {
    lock.lock()
    defer { lock.unlock() }
    return makeSnapshotLocked()
  }

  func timerSnapshot() -> TurboTaskTimerSnapshot {
    lock.lock()
    defer { lock.unlock() }
    return TurboTaskTimerSnapshot(
      isBodySendCompleted: isBodySendCompleted,
      hasConnectTimer: connectTimer != nil,
      hasSendTimer: sendTimer != nil,
      hasReceiveTimer: receiveTimer != nil
    )
  }

  // ---------------------------------------------------------------------------
  // Internal Timer Callbacks
  // ---------------------------------------------------------------------------

  private func scheduleConnectTimer(delayMs: Int64, for task: URLSessionTask) -> TurboTimerHandle {
    return timerScheduler.schedule(afterMs: delayMs) { [weak self, weak task] in
      guard let self = self, let task = task else { return }
      self.handleConnectTimerFired(delayMs: delayMs, for: task)
    }
  }

  private func scheduleSendTimer(delayMs: Int64, for task: URLSessionTask) -> TurboTimerHandle {
    return timerScheduler.schedule(afterMs: delayMs) { [weak self, weak task] in
      guard let self = self, let task = task else { return }
      self.handleSendTimerFired(delayMs: delayMs, for: task)
    }
  }

  private func scheduleReceiveTimer(delayMs: Int64, for task: URLSessionTask) -> TurboTimerHandle {
    return timerScheduler.schedule(afterMs: delayMs) { [weak self, weak task] in
      guard let self = self, let task = task else { return }
      self.handleReceiveTimerFired(delayMs: delayMs, for: task)
    }
  }

  private func isStillConnectingLocked(task: URLSessionTask) -> Bool {
    return !didEstablishConnection
      && task.countOfBytesSent == 0
      && task.countOfBytesReceived == 0
      && task.response == nil
  }

  private func handleConnectTimerFired(delayMs: Int64, for task: URLSessionTask) {
    var timersToCancel: [TurboTimerHandle] = []
    var shouldCancelTask = false

    lock.lock()
    if !isFinished && timedOutErrorCode == nil {
      if isStillConnectingLocked(task: task) {
        timedOutErrorCode = "connectionTimeout"
        timedOutTimeoutMs = delayMs
        timersToCancel = detachAllTimersLocked()
        shouldCancelTask = true
      } else {
        didEstablishConnection = true
        connectTimer = nil
        if isSendTimerDeferred && !isBodySendCompleted {
          isSendTimerDeferred = false
          if let sendMs = sendTimeoutMs, sendMs > 0, sendTimer == nil {
            sendTimer = scheduleSendTimer(delayMs: sendMs, for: task)
          }
        }
        if isReceiveTimerDeferred && isBodySendCompleted {
          isReceiveTimerDeferred = false
          if let receiveMs = receiveTimeoutMs, receiveMs > 0, receiveTimer == nil {
            receiveTimer = scheduleReceiveTimer(delayMs: receiveMs, for: task)
          }
        }
      }
    }
    lock.unlock()

    for timer in timersToCancel {
      timer.cancel()
    }
    if shouldCancelTask {
      task.cancel()
    }
  }

  private func handleSendTimerFired(delayMs: Int64, for task: URLSessionTask) {
    var timersToCancel: [TurboTimerHandle] = []
    var shouldCancelTask = false

    lock.lock()
    if !isFinished && timedOutErrorCode == nil && !isBodySendCompleted {
      if connectTimer != nil && isStillConnectingLocked(task: task) {
        // Still establishing connection within connectTimeoutMs: defer send timeout until connected.
        sendTimer = nil
        isSendTimerDeferred = true
      } else {
        timedOutErrorCode = "sendTimeout"
        timedOutTimeoutMs = delayMs
        timersToCancel = detachAllTimersLocked()
        shouldCancelTask = true
      }
    }
    lock.unlock()

    for timer in timersToCancel {
      timer.cancel()
    }
    if shouldCancelTask {
      task.cancel()
    }
  }

  private func handleReceiveTimerFired(delayMs: Int64, for task: URLSessionTask) {
    var timersToCancel: [TurboTimerHandle] = []
    var shouldCancelTask = false

    lock.lock()
    if !isFinished && timedOutErrorCode == nil {
      if connectTimer != nil && isStillConnectingLocked(task: task) {
        // Still establishing connection within connectTimeoutMs: defer receive timeout until connected.
        receiveTimer = nil
        isReceiveTimerDeferred = true
      } else {
        timedOutErrorCode = "receiveTimeout"
        timedOutTimeoutMs = delayMs
        timersToCancel = detachAllTimersLocked()
        shouldCancelTask = true
      }
    }
    lock.unlock()

    for timer in timersToCancel {
      timer.cancel()
    }
    if shouldCancelTask {
      task.cancel()
    }
  }

  private func detachAllTimersLocked() -> [TurboTimerHandle] {
    var handles: [TurboTimerHandle] = []
    if let timer = connectTimer {
      handles.append(timer)
      connectTimer = nil
    }
    if let timer = sendTimer {
      handles.append(timer)
      sendTimer = nil
    }
    if let timer = receiveTimer {
      handles.append(timer)
      receiveTimer = nil
    }
    return handles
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
