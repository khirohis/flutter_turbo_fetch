# ベンチマーク・性能検証仕様（`benchmark.md`）

> 実測結果および各 OS の再現手順は [`docs/benchmark-results.md`](../../docs/benchmark-results.md) および [`docs/benchmarks/`](../../docs/benchmarks/) を参照。

## 1. 比較プリセットとシナリオ（10 周スイープ）

| プリセット | アダプタ / トランスフォーマー | 特徴 |
| :--- | :--- | :--- |
| **① IO (HTTP/1.1)** | `IOHttpClientAdapter` / `BackgroundTransformer` | Dio 標準（50KiB 超で都度 `compute`） |
| **② dio_http2** | `Http2Adapter` / `BackgroundTransformer` | 純 Dart HTTP/2（64KiB 初期ウィンドウ） |
| **③ TurboFetch** | **`TurboHttpAdapter`** / **`TurboTransformer`** | **ネイティブ一括受信 ＋ 24KiB 閾値ゼロコピー変換** |

※ `native_dio_adapter` は Windows フォールバックおよび Android 自己署名証明書非対応のため比較対象外。

| シナリオ | サイズ構成（1 周） | 最大並列度 | 総リクエスト数（10 周） | 検証観点 |
| :--- | :--- | :---: | :---: | :--- |
| **A** | 5KiB〜45KiB（5KiB 刻み・9 段階） | 3 | 90 req | 24KiB 境界・軽量応答性 |
| **B** | 10KiB〜100KiB（10KiB 刻み・10 段階） | 5 | 100 req | 実運用標準負荷 |
| **C** | 20KiB〜200KiB（20KiB 刻み・10 段階） | 10 | 100 req | 高多重・HTTP/2・ピークメモリ耐性 |

## 2. 計測プロトコルとメトリクス契約

- **分割パイプライン厳密プロトコル（公式標準）**: 全方式で `ResponseType.bytes` により **Net Time**（`fetch()` 開始〜全本文バイト受領）と **Parse Time**（`transformResponse` 開始〜デコード・マッピング完了、セマフォ待ち含む）を厳密分離する。**ウォームアップ 1 試行 ＋ 本測定 10 試行（N=10）** をラウンドロビン順で実行し、モックサーバー（`example/server/`）の独立イベントログと 1 リクエスト単位で監査する（Android `OkHttp3`/`Cronet`・iOS・Windows・Linux 採用済み、macOS 未実施）。
- **通常パイプライン（補助）**: `example/` GUI 通常スイート・`integration_test` による `ResponseType.json` 補助計測（ストリーミング型では Parse Time に通信時間が混入する）。
- **Profile フレーム実測モード（補助）**: Profile ビルド＋`BENCHMARK_FRAME_METRICS=true` 指定時のみ、アニメーション稼働下で `FrameTiming`（16.67ms 超の `jank_frames` と `max_frame_ms`、0 フレーム時は `N/A`）および `Timeline` を採取する。Release / Debug での誤指定は起動時に拒否し、`export_benchmark.py` も `--allow-profile` 明示時のみ `mode == "profile"` を受理する（公式 Release 計測への混入防止）。
- **収集メトリクス・集計粒度と位置づけ**: Total Wall Time (ms)、Net Time / Parse Time（1 試行内の全リクエスト［90〜100 req］に対する Avg / P50 / P95, ms を算出し、N=10 試行間は中央値・平均・標本標準偏差等で要約）、Jank Frames（16.67ms 超［60Hz 基準；120Hz 端末での 8.33ms 基準は参考解釈］、Release では N/A・Profile フレーム実測モードで採取）、Max Frame Duration (ms)、Peak RSS / Delta (MiB)。各計測値は同一セッション・同一環境内での相対比較（参考値）として位置づけ、異なる端末・ネットワーク条件間の絶対ランキングには用いない。
- **証跡契約**: 構造化ログプレフィックスは `TURBO_BENCHMARK `（後方互換で `IOS_BENCHMARK ` も受理）、一時ファイルは固定名 `turbo-benchmark.jsonl` / `turbo-benchmark-diagnostic.txt`（同一ホストでの並列ベンチマーク同時実行は非想定）とし、`session_start` に `platform` / `engine` メタデータを含める（公開レポートには Flutter / Dart / Dio / OS バージョンを記録する）。デスクトップ自動実行時は `session_complete` / `session_failed` 出力を検知して停止する。

## 3. 実行前提・安全性・プラットフォーム別構成

- **必須条件**: 公式計測は **Release ビルド必須**。未取得・全失敗・取得不能な値（Release のフレーム計測等）はゼロ置換せず **N/A** とする。
- **公開安全性**: ログ・レポートに端末 ID、ユーザー名、LAN アドレス、秘密鍵、証明書、署名情報を含めない。Simulator・ホストテスト結果を実機値として流用しない。
- **ビルド時パラメータ契約**: `BENCHMARK_BASE_URL` / `BENCHMARK_LOCAL_TLS` / `BENCHMARK_ENGINE` / `BENCHMARK_SOURCE_SHA` / `BENCHMARK_FRAME_METRICS`（既定 `false`）を注入して `VerifiedBenchmarkApp` を起動する。Android のリポジトリ既定は `okhttp` を維持し、`cronet` 計測時のみ一時切替する。

| プラットフォーム | `BENCHMARK_ENGINE` | `BENCHMARK_LOCAL_TLS` | 証跡保存先（`tool/benchmark/` 配下） |
| :--- | :--- | :---: | :--- |
| **Android (OkHttp3)** | `okhttp`（既定） | `true` | `data/android/<DATE>-okhttp-*.csv` |
| **Android (Cronet)** | `cronet`（一時切替） | `false`（Network Security Config 利用） | `data/android/<DATE>-cronet-*.csv` |
| **iOS / macOS** | `urlsession` | `true` | `data/ios/<DATE>-*.csv` / `data/macos/<DATE>-*.csv` |
| **Windows / Linux** | `winhttp` / `libcurl` | `true` | `data/windows/<DATE>-*.csv` / `data/linux/<DATE>-*.csv` |
