# テスト方針・品質ガイドライン（`testing-policy.md`）

本ドキュメントは、`flutter_turbo_fetch` におけるテストコードの設計方針、モック境界、および品質評価基準を規定する。

---

## 1. 基本方針

本プロジェクトの原則 **【 安全性（Safety） ＞ シンプルさ（KISS） ＞ メモリ効率（Memory） ＞ CPU効率（CPU） 】** に基づき、以下を遵守する。

1. **契約の検証（Contract over Implementation）**:
   - 内部実装の詳細ではなく、公開 API（`TurboHttpAdapter`, `TurboTransformer`, `TurboOptions`）および Pigeon 通信ブリッジの入出力・例外・ライフサイクル契約を検証する。
2. **過度なモックの排除**:
   - モック境界は Dart ⇄ ネイティブ間の境界（`TurboFetchHostApi`）に限定し、Dart 内部ロジックの過剰なモック化（脆いテスト）を禁止する。
3. **英語での記述**:
   - [`language-policy.md`](./language-policy.md) に従い、テストコード、テスト名（`test` / `group`）、およびコード内コメントはすべて **英語（US English）** で記述する。

---

## 2. テストの階層と責務境界

| 階層 | 対象ディレクトリ | モック方針 | 主な検証責務 |
| :--- | :--- | :--- | :--- |
| **Dart 層単体テスト** | `test/` | Pigeon `TurboFetchHostApi` を Fake 化 | リクエスト/レスポンス変換、`ResponseType` デコード、Isolate 分岐（24KiB）、エラーマッピング、キャンセル伝播、クローズ状態遷移 |
| **ネイティブ層単体テスト** | `android/`（`src/test/`, `src/testOkhttp/`, `src/testCronet/`）<br>`example/darwin/RunnerTests/`（iOS / macOS 共通）<br>`windows/test/`<br>`linux/test/` | OS 標準/モック HTTP サーバー・Fake 等 | 3層責務分離、全 OS 共通不変条件、OS 例外から共通エラーコード（8種）へのマッピング、Engine デタッチ時の解放と復帰 |
| **統合テスト (E2E)** | `example/integration_test/` | 実通信環境 / 実機 / シミュレータ | プラットフォームチャネルを介した実 HTTP/2 通信およびベンチマーク基盤の結合動作 |
| **ベンチマーク監査ツールテスト** | `tool/benchmark/test_export_benchmark.py` | 合成ログ（デバイス・サーバー JSONL） | 厳密分割プロトコルのログ整合性検証、プレフィックス互換、CSV 集計・要約出力の正確性 |

### Dart 層テストのファイル構成

1ファイル集中（`flutter_turbo_fetch_test.dart`）を避け、責務単位でファイルを分割・整理する：

- `adapter_test.dart`: `TurboHttpAdapter` のリクエスト/レスポンス変換、キャンセル、ライフサイクル、エラー変換。
- `transformer_test.dart`: `TurboTransformer` の型変換、Isolate 分岐、セマフォ並行制御。
- `options_test.dart`: `TurboOptions` の引数・mapper 型安全性。
- `turbo_benchmark_test.dart`: Dart 層マイクロベンチマークおよびパフォーマンステスト。
- `test_helpers.dart`: 共通 Fake 実装およびテスト用ヘルパー。

### ネイティブ層テストの構成と実行方針

#### Android（OkHttp3 / Cronet）
- **3 分割ソースセット構成**: `android/build.gradle.kts` の `flutter_turbo_fetch.androidEngine` プロパティ（`okhttp`〔既定〕 / `cronet`）に応じてテストソースセットを切り替える（共通: `src/test/`、OkHttp3: `src/testOkhttp/`、Cronet: `src/testCronet/`）。
- **双方エンジンでの検証必須**: Android 実装またはテストを変更した際は、ローカル JVM ユニットテストを両エンジン構成で全件合格させる（不正値指定時の `GradleException` 失敗も適宜確認）。
  - OkHttp3: `gradlew -p example/android :flutter_turbo_fetch:testDebugUnitTest -Pflutter_turbo_fetch.androidEngine=okhttp`（またはプロパティ省略）
  - Cronet: `gradlew -p example/android :flutter_turbo_fetch:testDebugUnitTest -Pflutter_turbo_fetch.androidEngine=cronet`

#### Darwin（iOS / macOS）
- **単一ソース配置**: `sharedDarwinSource: true` に合わせ、XCTest 群（`FlutterTurboFetchPluginTest.swift`, `TurboSessionManagerTest.swift`, `TurboHttpExecutorTest.swift`）を `example/darwin/RunnerTests/` に一本化し、iOS / macOS 双方の Xcode プロジェクトから共通参照する。
- **CI 検証方針**: GitHub Actions（[`.github/workflows/verify-darwin.yml`](../../.github/workflows/verify-darwin.yml)、手動 `workflow_dispatch`）上で、`--config-only` 準備後の `xcodebuild test` により実ビルド兼テストを実行する（失敗・キャンセル時は `.xcresult` を Artifact 保存）。具体的なジョブ引数・シミュレータ動的選択・署名設定の正本はワークフロー YAML を参照。
- **Xcode 構成の不変条件**:
  - `@testable import flutter_turbo_fetch` の `internal` シンボル欠落を防ぐため、Debug 構成で `DEAD_CODE_STRIPPING = NO` を維持する。
  - 共有モック状態および macOS App Sandbox 付き `TEST_HOST` 起動の決定論的安定性を優先し、`Runner.xcscheme` で `parallelizable = "NO"` を維持する。
  - macOS は Apple Silicon + App Sandbox 環境の `TEST_HOST` 起動に合わせ Ad-hoc 署名を使用する（`CODE_SIGNING_REQUIRED=NO` は Flutter 側の埋め込み署名をスキップして失敗するため指定しない）。

#### Windows（WinHTTP）
- **スタンドアロン CMake テスト**: `windows/test/` 配下の C++17 単体テストを `-DBUILD_TESTING=ON`（MSVC `/W4`）でビルド・実行し、トランスポート差し替えフックおよびヘルパー単体テストにより決定論的に検証する。

#### Linux（libcurl）
- **スタンドアロン CMake テスト**: `linux/test/` 配下の C++17 単体テストを `-DBUILD_TESTING=ON`（`TURBO_STANDALONE_TEST`）でビルド・実行する。トランスポート差し替えフックに加え、外部ネットワーク非依存のローカルループバック（`127.0.0.1:0`）で実 `curl_multi` 動作を検証する。
- **警告・サニタイザ検証**: Linux / WSL2 上で GCC および Clang（`-Wall -Wextra -Werror`）に加え、ASan / UBSan / LSan（`-fsanitize=address,undefined`、`ASAN_OPTIONS=detect_leaks=1`）でメモリリーク・未定義動作ゼロを確認する。

---

## 3. 網羅性・品質評価基準（Quality Gates）

形骸化しやすい数値目標（行カバレッジ XX% 等）は設定しない。代わりに、**システムの安全性と一貫性を保証する以下の重要パスの網羅** を品質基準とする。

1. **共通エラーコード（8種）のマッピング網羅**: [`native-layer.md`](../architectures/native-layer.md) に規定された全 8 種のエラーコードが、各ネイティブ層で正しく分類され Dart 側で期待通りの `DioExceptionType` へ変換されること。
2. **全プラットフォーム共通不変条件の網羅**: [`native-layer.md`](../architectures/native-layer.md) §2 の全不変条件（3 層分離、事前検証、同期登録と 1 回限り完了、2 段階 `maxResponseBytes` 検証、Engine デタッチ時クリーンアップと復帰）を満たすこと。
3. **Dart 層の変換・分岐境界値**: 4 種の `ResponseType`、空ボディ（0 byte）、および `isolateThresholdBytes`（24KiB）境界値の挙動。
4. **キャンセルとライフサイクル**: `cancelFuture` 発火時のキャンセル伝播、および `close({force: false / true})` 後の状態遷移。

---

## 4. テスト実装・精査の実践規約

1. **決定論的同期の徹底（Flaky タイマーの排除）**:
   - `Future.delayed` 等のスリープ・タイマー待ちによる非同期アサーションを禁止する。
   - `scheduleMicrotask`、`Completer`、または同期イベントを用いて 100% 決定論的（Flaky フリー）に待機すること。
2. **仕様書との厳格な照合**:
   - 精査時は [`specs/architectures/*.md`](../architectures/) の各定義表（エラーコード一覧、境界値表、OS 共通不変条件）とテストケースを突き合わせ、仕様の抜け漏れを洗い出すこと。
3. **他モジュールとの責務重複排除**:
   - 単体テストの範囲を超えて、別モジュールですでに結合検証されているロジックを無駄に重複実行しない（単体テストとしての関心事に集中する）。
4. **テストヘルパー・モデルの設計作法**:
   - Fake クラスは標準的な正常系レスポンス（200 OK・空ボディ）をデフォルト挙動とし、テスト側のボイラープレートを排除する。
   - テスト用モデルには `toString()` を必ず実装し、アサーション失敗時の差分ログを明瞭化する。
