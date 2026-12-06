import 'dart:convert';
import 'dart:io';

import 'package:flutter/foundation.dart';
import 'package:flutter/material.dart';

import 'benchmark_models.dart';
import 'verified_benchmark.dart';

const benchmarkLogPrefix = 'TURBO_BENCHMARK';
const benchmarkEvidenceFileName = 'turbo-benchmark.jsonl';
const benchmarkDiagnosticFileName = 'turbo-benchmark-diagnostic.txt';

String defaultBenchmarkEngineForPlatform(String platform) {
  switch (platform.toLowerCase()) {
    case 'android':
      return 'okhttp';
    case 'ios':
    case 'macos':
      return 'urlsession';
    case 'windows':
      return 'winhttp';
    case 'linux':
      return 'libcurl';
    default:
      return 'unknown';
  }
}

String resolveBenchmarkBuildMode({
  required bool isReleaseMode,
  bool isProfileMode = false,
}) {
  if (isReleaseMode) return 'release';
  if (isProfileMode) return 'profile';
  return 'debug';
}

bool _isPrivateBenchmarkHost(String host) {
  if (host == 'localhost' || host == '127.0.0.1') return true;
  final parts = host.split('.').map(int.tryParse).toList();
  if (parts.length != 4 || parts.any((p) => p == null || p < 0 || p > 255)) {
    return false;
  }
  return parts[0] == 10 ||
      (parts[0] == 192 && parts[1] == 168) ||
      (parts[0] == 172 && parts[1]! >= 16 && parts[1]! <= 31);
}

void validateVerifiedBenchmarkConfiguration({
  required String baseUrl,
  required bool allowLocalCertificate,
  bool collectFrameMetrics = false,
  bool isProfileMode = false,
}) {
  final uri = Uri.parse(baseUrl);
  if (uri.scheme != 'https' ||
      uri.userInfo.isNotEmpty ||
      uri.query.isNotEmpty ||
      uri.fragment.isNotEmpty ||
      (uri.path.isNotEmpty && uri.path != '/')) {
    throw StateError(
        'Requires an HTTPS origin without paths or query parameters');
  }
  if (allowLocalCertificate && !_isPrivateBenchmarkHost(uri.host)) {
    throw StateError('Local TLS bypass requires a private IPv4 or localhost');
  }
  if (collectFrameMetrics && !isProfileMode) {
    throw StateError(
        'BENCHMARK_FRAME_METRICS=true requires a Flutter Profile build');
  }
}

Map<String, Object?> buildSessionStartRecord({
  required String platform,
  required String engineOverride,
  required String sourceSha,
  required String osVersion,
  required bool allowLocalCertificate,
  required bool isReleaseMode,
  bool isProfileMode = false,
  String? utc,
}) {
  final normalizedPlatform = platform.trim().toLowerCase();
  final trimmedEngine = engineOverride.trim().toLowerCase();
  final engine = trimmedEngine.isNotEmpty
      ? trimmedEngine
      : defaultBenchmarkEngineForPlatform(normalizedPlatform);
  return {
    'type': 'session_start',
    'schema': 1,
    'mode': resolveBenchmarkBuildMode(
      isReleaseMode: isReleaseMode,
      isProfileMode: isProfileMode,
    ),
    'utc': utc ?? DateTime.now().toUtc().toIso8601String(),
    'source_sha': sourceSha,
    'platform': normalizedPlatform,
    'engine': engine,
    'os': osVersion,
    'local_tls_bypass': allowLocalCertificate,
  };
}

String formatBenchmarkLogLine(Map<String, Object?> row) =>
    '$benchmarkLogPrefix ${jsonEncode(row)}';

/// Standalone runner widget for headless or automated split-pipeline benchmark execution.
class VerifiedBenchmarkApp extends StatelessWidget {
  const VerifiedBenchmarkApp({
    super.key,
    required this.baseUrl,
    this.allowLocalCertificate = false,
    this.collectFrameMetrics = false,
  });

  final String baseUrl;
  final bool allowLocalCertificate;
  final bool collectFrameMetrics;

  @override
  Widget build(BuildContext context) {
    return MaterialApp(
      title: 'flutter_turbo_fetch Verified Benchmark',
      theme: ThemeData(
        colorScheme: ColorScheme.fromSeed(seedColor: Colors.teal),
        useMaterial3: true,
      ),
      home: VerifiedBenchmarkSession(
        baseUrl: baseUrl,
        allowLocalCertificate: allowLocalCertificate,
        collectFrameMetrics: collectFrameMetrics,
      ),
    );
  }
}

class VerifiedBenchmarkSession extends StatefulWidget {
  const VerifiedBenchmarkSession({
    super.key,
    required this.baseUrl,
    this.allowLocalCertificate = false,
    this.collectFrameMetrics = false,
  });

  final String baseUrl;
  final bool allowLocalCertificate;
  final bool collectFrameMetrics;

  @override
  State<VerifiedBenchmarkSession> createState() =>
      _VerifiedBenchmarkSessionState();
}

class _VerifiedBenchmarkSessionState extends State<VerifiedBenchmarkSession>
    with SingleTickerProviderStateMixin {
  String status = 'Preparing';
  late File evidence;
  AnimationController? _frameDriver;

  @override
  void initState() {
    super.initState();
    validateVerifiedBenchmarkConfiguration(
      baseUrl: widget.baseUrl,
      allowLocalCertificate: widget.allowLocalCertificate,
      collectFrameMetrics: widget.collectFrameMetrics,
      isProfileMode: kProfileMode,
    );
    if (widget.collectFrameMetrics) {
      _frameDriver = AnimationController(
        vsync: this,
        duration: const Duration(milliseconds: 1000),
      )..repeat();
    }
    WidgetsBinding.instance.addPostFrameCallback((_) => _run());
  }

  @override
  void dispose() {
    _frameDriver?.dispose();
    super.dispose();
  }

  Future<void> _run() async {
    evidence = File('${Directory.systemTemp.path}/$benchmarkEvidenceFileName');
    evidence.writeAsStringSync('');
    final buildMode = resolveBenchmarkBuildMode(
      isReleaseMode: kReleaseMode,
      isProfileMode: kProfileMode,
    );
    try {
      _emit(buildSessionStartRecord(
        platform: Platform.operatingSystem,
        engineOverride: const String.fromEnvironment('BENCHMARK_ENGINE'),
        sourceSha: const String.fromEnvironment('BENCHMARK_SOURCE_SHA'),
        osVersion: Platform.operatingSystemVersion,
        allowLocalCertificate: widget.allowLocalCertificate,
        isReleaseMode: kReleaseMode,
        isProfileMode: kProfileMode,
      ));

      for (final scenario in BenchmarkScenario.values) {
        final clients = {
          for (final p in BenchmarkPreset.values)
            p: VerifiedBenchmarkClient(
              p,
              widget.baseUrl,
              widget.allowLocalCertificate,
              mode: buildMode,
              collectFrameMetrics: widget.collectFrameMetrics,
            )
        };
        try {
          for (var trial = -1; trial < 10; trial++) {
            final order = rotatedPresets(trial < 0 ? 0 : trial);
            for (var position = 0; position < order.length; position++) {
              final preset = order[position];
              if (mounted) {
                setState(() => status =
                    '${scenario.id} / ${preset.id} / ${trial < 0 ? "warmup" : "trial ${trial + 1}/10"}');
              }
              await WidgetsBinding.instance.endOfFrame;
              final result =
                  await clients[preset]!.run(scenario, trial, position);
              final requests =
                  result.remove('requests') as List<Map<String, Object?>>;
              _emit({'type': 'trial', ...result});
              for (final request in requests) {
                _emit({
                  'type': 'request',
                  'scenario': scenario.id,
                  'preset': preset.id,
                  'trial': trial,
                  ...request,
                });
              }
              if (result['failure'] != 0) {
                throw StateError('Trial failed; results are incomplete');
              }
            }
          }
        } finally {
          for (final client in clients.values) {
            client.close();
          }
        }
      }
      _emit({'type': 'session_complete', 'trials': 90, 'warmups': 9});
      if (mounted) {
        setState(() => status = 'Complete: 90 measured trials, 9 warmups');
      }
    } catch (error, stack) {
      File('${Directory.systemTemp.path}/$benchmarkDiagnosticFileName')
          .writeAsStringSync('$error\n$stack');
      _emit({'type': 'session_failed'});
      if (mounted) setState(() => status = 'Failed: inspect host log');
    }
  }

  void _emit(Map<String, Object?> row) {
    final line = formatBenchmarkLogLine(row);
    evidence.writeAsStringSync('$line\n', mode: FileMode.append, flush: true);
    // ignore: avoid_print
    print(line);
  }

  @override
  Widget build(BuildContext context) => Scaffold(
        appBar: AppBar(
          title: Text(
            widget.collectFrameMetrics
                ? 'Verified Profile Frame Benchmark'
                : 'Verified Release Benchmark',
          ),
        ),
        body: Padding(
          padding: const EdgeInsets.all(24),
          child: Column(
            crossAxisAlignment: CrossAxisAlignment.start,
            children: [
              Row(
                children: [
                  if (_frameDriver != null) ...[
                    RotationTransition(
                      turns: _frameDriver!,
                      child: const Icon(Icons.sync, size: 24),
                    ),
                    const SizedBox(width: 12),
                  ],
                  const Expanded(child: LinearProgressIndicator()),
                ],
              ),
              const SizedBox(height: 24),
              Text(status),
              const SizedBox(height: 24),
              Text(
                widget.collectFrameMetrics
                    ? 'Keep this screen open. Results are streamed to stdout/host log.\n'
                        'Frame metrics: collecting FrameTiming (>16.67 ms jank) in Profile mode.'
                    : 'Keep this screen open. Results are streamed to stdout/host log.\n'
                        'Frame metrics: N/A in this Release protocol.',
              ),
            ],
          ),
        ),
      );
}
