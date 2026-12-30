# ブランチ戦略・リリース運用ガイドライン（`branch-strategy.md`）

## 1. ブランチ運用ルール

- **`main` 1 本化（GitHub Flow 拡張型）**: `main` を唯一の安定ブランチとし、`develop` は設けない。`main` への直接コミットは禁止。
- **作業ブランチ命名**: `feature/<name>`, `fix/<name>`, `refactor/<name>`, `docs/<name>`, `chore/<name>`, `ci/<name>`, `release/vX.Y.Z`, `hotfix/vX.Y.Z`。
- **コミット・マージ**: Conventional Commits 形式（US English）でコミットし、`main` 統合時は例外なく **`--no-ff` マージ**（Fast-forward 禁止）を行い、マージ後に作業ブランチを削除する。

## 2. マージ前品質ゲート

1. `fvm flutter test`: 全テスト合格
2. `fvm dart analyze`: 警告・エラー 0 件
3. ネイティブ層変更時: [`testing-policy.md`](testing-policy.md) に従い該当プラットフォームのネイティブ単体テスト全件合格
4. 仕様・契約変更時（[`AGENTS.md`](../../AGENTS.md) のドキュメント先行サイクル準拠）: 対応する `specs/architectures/*.md`（ネイティブ層変更時は [`native-layer.md`](../architectures/native-layer.md) §6 差分サマリー含む）への追随漏れがないことを確認
5. 公開契約変更時（公開 API・既定値・エラー分類・制約・対応プラットフォーム）: 対応する `README.md` および `docs/` への反映漏れがないことを確認

## 3. リリース運用（`pub.dev` 公開）

- **バージョニング（`0.x.y`）**: 後方互換のある機能追加・改善・バグ修正はパッチ（`Z`）、破壊的変更を含む場合のみマイナー（`Y`）を上げる。
- **手順**:
  1. `release/vX.Y.Z`（緊急時は `hotfix/vX.Y.Z`）で `pubspec.yaml` と `CHANGELOG.md` を更新する（機能変更不可）。
  2. `README.md` および `docs/`（`docs/benchmarks/` 除く）を横断レビューし、最新実装・実測値との乖離がないことを確認してコミットする。
  3. 品質ゲート（`fvm flutter test` / `fvm dart analyze`）およびクリーン状態での `fvm dart pub publish --dry-run`（**警告 0 件**）を通過させる。
  4. `main` へ `--no-ff` マージし、タグ `vX.Y.Z` を付与して `git push origin main --tags` を実行する。
  5. `main` のクリーン状態から `fvm dart pub publish` で公開し、公開完了後に準備ブランチを削除する。
  - **公開失敗・誤公開時の対応**: `pub publish` が失敗した場合は原因を修正して再実行する（タグ未プッシュなら差し替え可、タグ公開後にコード修正が必要なら新パッチバージョンで出し直す）。公開済みバージョンに致命的不具合が判明した場合は削除不可のため `pub.dev` の **retract** 機能で取り下げ、修正パッチを公開する。
