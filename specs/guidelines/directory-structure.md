# ディレクトリ構成・配置ガイドライン（`directory-structure.md`）

## 1. ルートディレクトリと責務

| ディレクトリ | 責務 | 言語 | 備考 |
| :--- | :--- | :---: | :--- |
| `lib/` | プラグイン本体の Dart 公開 API と内部実装（`src/`） | 英語 | Flutter パッケージ標準構造 |
| `android/` | Android ネイティブ実装（Kotlin, OkHttp3 / Cronet） | 英語 | ビルド時切替ソースセット含む |
| `darwin/` | iOS / macOS 共通実装（Swift, URLSession） | 英語 | `sharedDarwinSource: true` |
| `windows/` / `linux/` | Windows（WinHTTP）/ Linux（libcurl）ネイティブ実装（C++17） | 英語 | CMake 構成 |
| `pigeons/` | Dart ⇄ ネイティブ通信スキーマ正本（`pigeons/*.dart`） | 英語 | コード生成入力（生成物 `*.g.*` は手編集禁止） |
| `test/` | プラグイン本体の Dart 単体・結合テスト（`*_test.dart`） | 英語 | — |
| `example/` | サンプル 兼 ベンチマーク実行アプリ（`server/`, `integration_test/` 含む） | 英語 | エントリは `lib/main.dart` のみ |
| `docs/` | 利用者向け公開技術ドキュメント | 英語 | Markdown と `assets/` 画像のみ |
| `specs/` | メンテナー・AI 向け内部仕様（`architectures/`）と規約（`guidelines/`） | 日本語 | — |
| `tool/` | 開発・ベンチマーク支援 CLI（`tool/<category>/`）と検証データ | 英語 | 生 CSV 隔離先 |
| `.github/workflows/` | CI ワークフロー定義 | 英語 | Darwin ビルド・XCTest 検証等 |

## 2. 配置ルール & 禁止事項

- **`docs/` に生データ（CSV・生ログ）を置かない**: 検証用データは `tool/benchmark/data/<platform>/` に隔離する。複数エンジン構成（Android 等）はサブディレクトリを切らず `<YYYY-MM-DD>-<engine>-*.csv` でフラット管理する。
- **`docs/benchmarks/` はフラット配置**: レポートは日付なしの `<platform>.md` とし、画像は `docs/benchmarks/assets/` に置く（OS 別サブフォルダ禁止）。
- **`example/` のエントリは `example/lib/main.dart` に一本化**: 別 `*_main.dart` の追加を禁止し、モード差分は引数・環境定義で分岐する。Python 等の支援スクリプトも `example/` ではなく `tool/` に置く。
- **Darwin テストの単一管理**: iOS / macOS 共通 XCTest は `example/darwin/RunnerTests/` に一本化し、双方の Xcode プロジェクトから参照する（OS 別二重管理禁止）。
- **Pigeon 生成ファイルの手編集禁止**: `lib/src/messages.g.dart`・`android/.../Messages.g.kt`・`darwin/.../Messages.g.swift`・`windows/messages.g.*`・`linux/messages.g.*` は `pigeons/messages.dart` からの自動生成物であり、直接編集してはならない。
- **`specs/architectures/` のファイル粒度**: OS 固有ネイティブ層仕様（`<platform>-native-layer.md`）以外の特定プラットフォーム専用ファイル（例: `ios-benchmark.md`）は作成せず、既存の共通仕様書（`benchmark.md` 等）に統合する。
