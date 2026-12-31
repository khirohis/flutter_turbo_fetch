# flutter_turbo_fetch 内部仕様・開発管理 (`specs/`)

AI エージェント・メンテナー向けの内部仕様および運用規約（日本語正本）。
横断ルールは [`AGENTS.md`](../AGENTS.md)、利用者向け公開リファレンス（英語）は [`docs/`](../docs/README.md) を参照。推奨閲覧順は **`AGENTS.md` → `roadmap.md` → `architecture.md` → 対象層の仕様書・運用ガイドライン** とする。

- **ロードマップ**: [`roadmap.md`](roadmap.md) — Phase 0〜6 の開発履歴・残課題・次マイルストーン
- **運用ガイドライン (`guidelines/`)**:
  - [`directory-structure.md`](guidelines/directory-structure.md) — ディレクトリ構成・配置・禁止事項
  - [`language-policy.md`](guidelines/language-policy.md) — 日英言語分離・表記規約
  - [`branch-strategy.md`](guidelines/branch-strategy.md) — ブランチ戦略・品質ゲート・リリース手順
  - [`testing-policy.md`](guidelines/testing-policy.md) — テスト原則・プラットフォーム別検証要件
- **アーキテクチャ仕様 (`architectures/`) — What / Why**:
  - [`architecture.md`](architectures/architecture.md) — 対象環境・全体パイプライン・設計禁止事項
  - [`native-layer.md`](architectures/native-layer.md) — Pigeon ブリッジ・共通不変条件・共通エラーコード
  - [`android-native-layer.md`](architectures/android-native-layer.md) — Android（OkHttp3 / Cronet）固有仕様
  - [`darwin-native-layer.md`](architectures/darwin-native-layer.md) — iOS / macOS（URLSession）固有仕様
  - [`windows-native-layer.md`](architectures/windows-native-layer.md) — Windows（WinHTTP）固有仕様
  - [`linux-native-layer.md`](architectures/linux-native-layer.md) — Linux（libcurl）固有仕様
  - [`dart-layer.md`](architectures/dart-layer.md) — `TurboHttpAdapter` / `TurboTransformer` / `TurboOptions`
  - [`benchmark.md`](architectures/benchmark.md) — 性能検証プロトコル・メトリクス契約

## 仕様書の保守原則（非記載ルール・正本境界）

仕様書の簡潔さ（短く高密度）を保ち、二重管理・陳腐化・過剰ガバナンスを防ぐため、以下を常設原則とする。

- **正本の一元化（二重管理・陳腐化回避）**: ネイティブ層の内部定数（並行度・有界キャッシュ上限等）、ベンチマークの詳細実験手順（正本: `example/server/`・`tool/benchmark/`）、OS/SDK 全組合せ互換マトリクスや個別テストへの参照リンク、および利用者向けアプリ設定前提（ATS・macOS App Sandbox 等、正本: `README.md`・`docs/`）は `specs/` へ転記しない。
- **過剰ガバナンス回避（KISS・実態先行）**: 未導入の CI 検査や GitHub 保護ルールを先行規約化せず（CI 実装時に反映）、コミット scope 一覧・`!` 細則・独立した用語集の新設・過去ロードマップへの日付／PR 遡及追記・エラーコード細分化・KB/KiB 丸め規定等は設けない。
- **終了系用語の文脈別使い分け**: **Engine デタッチ**＝Flutter Engine からの切り離し契機（Host API 登録解除＋当該 Engine の進行中リクエスト一括キャンセル）、**Plugin 破棄**＝プラグインインスタンス自体の teardown（Windows / Linux では通信クライアント・ワーカー解放を含む）、**シャットダウン**＝`TurboHttpExecutor` の不可逆停止（`Active → ShuttingDown → Shutdown` および進行中完了待機）として使い分ける。
