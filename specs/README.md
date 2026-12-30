# flutter_turbo_fetch 内部仕様・開発管理 (`specs/`)

AI エージェント・メンテナー向けの内部仕様および運用規約（日本語正本）。
横断ルールは [`AGENTS.md`](../AGENTS.md)、利用者向け公開リファレンス（英語）は [`docs/`](../docs/README.md) を参照。

- **ロードマップ**: [`roadmap.md`](roadmap.md) — Phase 0〜6 の開発履歴・残課題・次マイルストーン（最新の実装適合状況は [`native-layer.md`](architectures/native-layer.md) 冒頭注記を参照）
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
