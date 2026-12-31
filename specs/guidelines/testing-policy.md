# テスト方針・品質ガイドライン（`testing-policy.md`）

## 1. 基本原則

- **契約の検証**: 内部実装ではなく公開 API・Pigeon 境界の入出力・例外・ライフサイクル契約を検証する（他モジュールと結合済みの責務を重複検証しない）。
- **最小モック境界**: Dart 単体テストのモック境界は `TurboFetchHostApi`（Fake 化）に限定し、Dart 内部の過剰なモックを禁止する。
- **決定論的同期**: 時間待ちスリープによる非同期アサーションを禁止し、イベント駆動・完了通知で Flaky フリーに検証する。
- **記述作法**: [`language-policy.md`](language-policy.md) に従い英語（US English）で記述する。Fake は正常応答（200 OK・空ボディ）を既定とし、テスト用モデルには `toString()` を実装する。

## 2. 階層・プラットフォーム別の検証要件

| 階層 / OS | 対象パス | 検証要件 |
| :--- | :--- | :--- |
| **Dart 層** | `test/` | 責務別分割（adapter / transformer / options / benchmark / helpers）。`TurboFetchHostApi` のみ Fake 化 |
| **Android** | `android/src/{test,testOkhttp,testCronet}/` | 変更時は `okhttp` / `cronet` **双方** のローカル JVM 単体テストを全件合格（不正エンジン値でのビルド即失敗も適宜確認） |
| **Darwin** | `example/darwin/RunnerTests/` | iOS / macOS 単一ソース。[`.github/workflows/verify-darwin.yml`](../../.github/workflows/verify-darwin.yml) にて実ビルド兼テストを実行（失敗時は結果バンドル保存） |
| **Windows** | `windows/test/` | 外部ネットワーク非依存（差し替えフック・ヘルパー単体＋ローカルループバック検証）で決定論的検証・高警告レベルで警告ゼロ |
| **Linux** | `linux/test/` | 差し替えフック＋ローカルループバック検証。GCC・Clang 双方での警告ゼロ、および ASan / UBSan / LSan でリーク・UB ゼロ |
| **統合 (E2E)** | `example/integration_test/` | 実通信環境でのプラットフォームチャネル結合動作・ベンチマーク基盤確認 |
| **監査ツール** | `tool/benchmark/test_export_benchmark.py` | 合成 JSONL によるログ整合性・プレフィックス互換・CSV 集計検証 |

- **実行主体**: Darwin は GitHub Actions（[`.github/workflows/verify-darwin.yml`](../../.github/workflows/verify-darwin.yml)、`workflow_dispatch` 手動実行）の CI で検証し、Dart・Android・Windows・Linux・統合テスト・監査ツールはローカル環境での実行を前提とする。
- **補助スイートの実行タイミング**: 統合テスト（E2E）はプラグイン通信経路・ネイティブ層変更時やリリース前の実機／ローカル結合確認で実行し、監査ツールテスト（`tool/benchmark/test_export_benchmark.py`）および `example/test/` は `tool/benchmark/` や `example/` ベンチマーク基盤変更時に実行する。

### Darwin Xcode 構成の不変条件（Why）

- Debug 構成のデッドコード削除を無効に維持する（テストからの内部シンボル参照欠落防止）。
- テストターゲットの並列実行を無効に維持する（共有モック状態と macOS App Sandbox の決定論的安定性担保）。
- macOS テストホスト起動は App Sandbox 要件のため Ad-hoc 署名を使用する（埋め込み署名無効化はビルド失敗を招くため禁止）。

## 3. 品質評価基準（必須網羅パス）

行カバレッジの数値目標は設けず、以下の重要パス網羅を基準とする（精査時は [`specs/architectures/*.md`](../architectures/) の定義表と突合すること）：

1. **共通エラーコード（8 種）**: [`native-layer.md`](../architectures/native-layer.md) 全 8 種のネイティブ分類および Dart 側 `DioExceptionType` 変換。
2. **ネイティブ層共通不変条件および共通テストケース表**: [`native-layer.md`](../architectures/native-layer.md) §2 の全項目および §3（§3.1 事前検証ベクタ・§3.2 `maxResponseBytes` 境界ケース・§3.3 ライフサイクル／優先順位確認項目）。
3. **Dart 層境界値**: 4 種 `ResponseType`、`Content-Type` 判定（JSON / 非 JSON MIME）、カスタム `responseDecoder`、空ボディ（0 byte）、`isolateThresholdBytes` 境界（負値拒否 / `0` / 24KiB 閾値）、レスポンスヘッダ衝突マージ。
4. **キャンセルとライフサイクル**: `cancelFuture` 伝播、`close(force: false / true)` 後の状態遷移。
