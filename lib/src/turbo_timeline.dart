import 'dart:developer' as developer;

/// Compile-time flag equivalent to Flutter's `!kReleaseMode` without adding a
/// `package:flutter` dependency. In release builds (`dart.vm.product == true`),
/// guarded tracing code is tree-shaken away completely.
const bool turboTimelineEnabled = !bool.fromEnvironment('dart.vm.product');

/// Lightweight event payload emitted to [debugTurboTimelineObserver] in tests.
final class TurboTimelineEvent {
  const TurboTimelineEvent({
    required this.phase,
    required this.name,
    this.arguments,
  });

  final String phase;
  final String name;
  final Map<String, Object?>? arguments;
}

/// Internal test observer hook for verifying Timeline span lifecycle and
/// redaction invariants without exposing a public API.
typedef TurboTimelineObserver = void Function(TurboTimelineEvent event);

TurboTimelineObserver? debugTurboTimelineObserver;

/// Wraps a [developer.TimelineTask] with idempotent [finish] semantics.
final class TurboTimelineSpan {
  TurboTimelineSpan._(this._name, this._task);

  final String _name;
  final developer.TimelineTask _task;
  bool _finished = false;

  void finish({Map<String, Object?>? arguments}) {
    if (!turboTimelineEnabled || _finished) {
      return;
    }
    _finished = true;
    _task.finish(arguments: arguments);
    debugTurboTimelineObserver?.call(
      TurboTimelineEvent(
        phase: 'finish',
        name: _name,
        arguments: arguments,
      ),
    );
  }
}

/// Starts an asynchronous Timeline span when [turboTimelineEnabled] is `true`.
TurboTimelineSpan? startTurboTimeline(
  String name, {
  Map<String, Object?>? arguments,
  TurboTimelineSpan? parent,
}) {
  if (!turboTimelineEnabled) {
    return null;
  }
  final task = developer.TimelineTask(parent: parent?._task);
  task.start(name, arguments: arguments);
  debugTurboTimelineObserver?.call(
    TurboTimelineEvent(
      phase: 'start',
      name: name,
      arguments: arguments,
    ),
  );
  return TurboTimelineSpan._(name, task);
}

/// Times a synchronous block on the current Isolate Timeline when
/// [turboTimelineEnabled] is `true`.
T timeTurboTimelineSync<T>(
  String name,
  T Function() action, {
  Map<String, Object?>? arguments,
}) {
  if (!turboTimelineEnabled) {
    return action();
  }
  debugTurboTimelineObserver?.call(
    TurboTimelineEvent(
      phase: 'syncStart',
      name: name,
      arguments: arguments,
    ),
  );
  return developer.Timeline.timeSync(
    name,
    () {
      try {
        return action();
      } finally {
        debugTurboTimelineObserver?.call(
          TurboTimelineEvent(
            phase: 'syncFinish',
            name: name,
            arguments: arguments,
          ),
        );
      }
    },
    arguments: arguments,
  );
}
