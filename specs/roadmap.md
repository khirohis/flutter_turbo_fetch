# 開発ロードマップ・履歴

本プロジェクト（`flutter_turbo_fetch`）の段階的な開発フェーズと達成履歴。各層の現行仕様は [`specs/architectures/`](architectures/) を参照。

---

## Phase 0: 事前設計・アーキテクチャ確定

- [x] **0-1. 既存パッケージ評価**: `rhttp` 等との比較検証を経て、OS 標準/軽量スタックによるネイティブ一括受信プラグインの自作方針を確定（[`docs/design-rationale.md`](../docs/design-rationale.md)）。
- [x] **0-2. Dart 層責務定義**: `TurboHttpAdapter` / `TurboTransformer` / `TurboOptions` の責務と 4 種の `ResponseType` 対応仕様を確定。
- [x] **0-3. 通信ブリッジ選定**: Pigeon（`StandardMessageCodec` ベースの型安全コード生成、`@HostApi` + `@async`）を採用。
- [x] **0-4. 初期ターゲット定義**: Flutter `>=3.24.0`, Dart `^3.5.0`, `dio: ^5.4.0`, Android `minSdk = 24`（`okhttp:4.12.0`）, iOS `13.0+` に確定。

## Phase 1: Plugin 雛形構築 & 最小パイプライン実証（PoC）

- [x] **1-1. プロジェクト雛形構築**: 単一パッケージ構成および Pigeon コード生成基盤を構築。
- [x] **1-2. ベンチマーク環境準備**: HTTP/2 モックサーバー（`example/server/`）と比較ベンチマークアプリ（`example/`）を実装。
- [x] **1-3. Android 基本実装**: `OkHttp3` 共有クライアントによるバックグラウンド一括受信を実装。
- [x] **1-4. iOS 基本実装**: `URLSession.dataTask(completionHandler:)` による一括受信を実装。
- [x] **1-5. パイプライン結合検証**: ネイティブ一括受信〜ゼロコピー Isolate 変換を結合し、既存アダプタに対する速度・UI スムーズネスの優位性を実証。

## Phase 2: プロダクション機能の本実装

- [x] **2-1. Pigeon スキーマ拡張**: `maxResponseBytes`・`errorCode`・`cancelRequest(requestId)` 等を含む本番スキーマを確定。
- [x] **2-2. Android プロダクション対応**: 3 層クラス分離、`maxResponseBytes` 上限チェック、3 フェーズタイムアウト分類、Engine デタッチ時クリーンアップを実装。
- [x] **2-3. iOS プロダクション対応**: 3 層クラス分離、`maxResponseBytes` 上限チェック、フェーズ別タイマー、Engine デタッチ時クリーンアップを実装。
- [x] **2-4. Dart API 仕上げ**: `TurboOptions<T>`（型安全ファクトリ `.json` / `.bytes` / `.plain` 含む）、`ResponseType.stream` 単一チャンク統一、動的デフォルトセマフォ制御を実装。
- [x] **2-5. エラーマッピング統一**: ネイティブ共通エラーコードと `DioExceptionType` の一貫したマッピングおよび異常系検証を完了。

## Phase 3: テスト・パッケージ品質・公開基盤整備

- [x] **3-1. 自動テスト & マイクロベンチマーク整備**: Dart 層・各 OS ネイティブ層の単体テスト、Dart マイクロベンチマーク、結合テストを整備。
- [x] **3-2. ドキュメント整備 & 言語分離**: `specs/`（日本語内部仕様）と `docs/`（英語技術リファレンス）の分離、`README.md` 整備、`pub.dev` 公開設定（v0.0.1 リリース）を完了。

## Phase 4: パフォーマンス比較ベンチマーク基盤の確立

- [x] **4-1. 分離計測エンジン実装**: Net Time / Parse Time 分離計測ラッパー、並列スイープ実行エンジン、Jank（`FrameTiming`）およびメモリ（RSS）監視を実装。
- [x] **4-2. ベンチマーク UI & エクスポート**: シナリオ A / B / C の一括比較実行 UI および Markdown テーブル出力機能を実装。
- [x] **4-3. 実測レポート作成**: 実機・デスクトップでの計測結果および技術分析を [`docs/benchmark-results.md`](../docs/benchmark-results.md) および `docs/benchmarks/` に体系化。

## Phase 5: デスクトップ対応拡張（Windows / macOS / Linux）

- [x] **5-1. Windows サポート追加（v0.0.2）**: C++17 `WinHTTP`（HTTP/2 共有セッション ＋ OS スレッドプール）による 3 層ネイティブ実装、C++ 単体テスト、Windows ベンチマーク実測レポートを追加（現行の非同期 `WINHTTP_FLAG_ASYNC` モデルは [`windows-native-layer.md`](architectures/windows-native-layer.md) を参照）。
- [x] **5-2. macOS サポート追加 & Darwin 共通化（v0.0.3）**: `sharedDarwinSource: true` による `darwin/` 単一ソース化（CocoaPods / SPM 両対応）を実施し、iOS `13.0+` / macOS `10.15+` 共通の `URLSession` 実装および XCTest を整備。
- [x] **5-3. Linux サポート追加（v0.0.4）**: Pigeon GObject コード生成、C++17 `libcurl` による 3 層ネイティブ実装、CMake ビルド定義、C++ 単体テスト（WSL2 / Linux 共通）、Linux ベンチマーク実測レポートを追加。
- [x] **5-4. iOS 実機ベンチマーク・厳密測定プロトコルの確立**: iPhone 17 実機（Release モード）での計測実施、分割パイプライン厳密プロトコル（N=10 ラウンドロビン ＋ サーバー監査）の確立、iOS 実測レポート（[`docs/benchmarks/ios.md`](../docs/benchmarks/ios.md)）およびディレクトリルール（`specs/guidelines/directory-structure.md`）の策定。

## Phase 6: マルチエンジン拡張・ベンチマーク共通標準化 & パフォーマンス最適化

- [x] **6-1. Android Cronet エンジン対応（ビルド時切替）**: `OkHttp3`（既定）と `Cronet` のビルド時切替実装、決定論的ユニットテスト、および Android 実機（Pixel 10a）での厳密ベンチマーク・比較レポート統合を完了。
- [ ] **6-2. 全プラットフォーム共通厳密プロトコル移行 & 再計測**: 厳密プロトコル（`tool/benchmark/`、`TURBO_BENCHMARK` / `platform`・`engine` メタデータ対応）への移行を進め、Android（`OkHttp3` / `Cronet`）・iOS・Windows・Linux の再計測およびレポート統合を完了（残課題: macOS 実機計測）。
- [x] **6-3. 全プラットフォームネイティブ層リファクタリング（v0.1.3）**: Android（OkHttp3 / Cronet）・Windows（WinHTTP）・Linux（libcurl 単一 `curl_multi` イベントループへ刷新）・Darwin（URLSession）の全ネイティブ実装で初期の責務分離・ホットパス最適化・決定論的単体テスト拡充を完了。
- [ ] **6-4. TurboTransformer 閾値最適化**: Apple Silicon 等の超高速シングルコア環境向けに、24KiB 閾値のカスタマイズ（動的チューニング・オプション指定）の設計と実装。
- [ ] **6-5. ネイティブ通信クライアント・ファクトリ段階導入**: TLS・証明書ピンニング・mTLS・共有クライアント利用に向けたプラットフォーム別静的ファクトリ導入および `allowBadCertificates` の段階廃止。Android（`OkHttp3` / `Cronet`）・iOS / macOS（`URLSession`）・Windows（`WinHTTP`）・Linux（`libcurl`）の全 OS ファクトリ／構成フック実装・`@Deprecated` 付与を完了（残課題: `allowBadCertificates` 完全削除）。
- [ ] **6-6. ネイティブ層共通契約の統一・安全性硬化**: 全 OS 共通契約（[`native-layer.md`](architectures/native-layer.md)）の集約と各 OS 適用。Android（`OkHttp3` / `Cronet`）・Windows（非同期 `WINHTTP_FLAG_ASYNC` 移行含む）・Linux（`libcurl` 硬化含む）の適用・単体テスト拡充・公開 `docs/` 反映を完了（残課題: Darwin `URLSession` への共通契約適用および公開 `docs/` 横断確認）。

### 残課題の優先順位と次マイルストーン

1. **優先 1 — `6-6` 完了（Darwin `URLSession` 共通契約適用 ＆ 公開 `docs/` 横断確認）**
   - Darwin（`URLSession`）へ [`native-layer.md`](architectures/native-layer.md) の共通契約（不可逆シャットダウン・重複 `requestId`・厳密事前検証・`maxResponseBytes` 除外・NUL サニタイズ・ロック外構成フック／single-flight・フェーズタイマー修正）を適用し、Darwin CI（iOS / macOS XCTest）全通過および公開 `docs/` の横断確認を完了する。
2. **優先 2 — `6-5` 完了（次マイナーリリース `0.3.0` 破壊的変更: `allowBadCertificates` 完全削除）**
   - ※ `0.2.0` は `ResponseType.json` の `Content-Type` 判定整合・カスタム `responseDecoder` 対応等で公開済み。
   - **実施範囲**: Dart / Pigeon / 全ネイティブ実装から `allowBadCertificates` を削除し、`example/` をネイティブ設定へ移行する（Pigeon スキーマ変更に伴い、Dart・Android `OkHttp3`/`Cronet`・Darwin CI・Windows・Linux 全 OS の単体テスト修正・再通過を必須とする）。
   - **着手前論点（`example/` Release ベンチマーク）**: Release (AOT) でローカル／LAN IP の自己署名モックサーバーへ接続するため、単純な `#if DEBUG` 限定ではベンチマークが通らない。モック証明書信頼・ビルドフラグ切替・`example/` 専用ローカル許可フックのいずれを採用するか、および `example/lib/main.dart` の UI スイッチの扱いを着手前に確定する。
3. **優先 3 — `6-2` 完了（macOS 実機ベンチマーク計測）**
   - macOS 実機で分割パイプライン厳密プロトコル（N=10＋サーバー監査）を計測し、実測レポートを統合する。
4. **優先 4 — `6-4`（`TurboTransformer` 閾値最適化）**
   - Apple Silicon 等の高速シングルコア環境向けに、24KiB 閾値の動的チューニング／オプション設計を検討・実装する。

> **保留事項**: ネイティブクライアントの先行初期化（`prewarm`）および実行中のファクトリ途中入れ替えは、実需が顕在化した段階で再評価する。
