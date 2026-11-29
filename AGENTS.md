# flutter_turbo_fetch — Agent Instructions

## 1. プロジェクト概要

`flutter_turbo_fetch` は、Flutter（`package:dio`）向け **ネイティブ層 HTTP/2 一括受信 & ゼロコピー変換対応の Flutter Plugin** です。

---

## 2. 意思決定の優先順位

トレードオフが生じた際は、常に以下の優先順位に従って判断すること。
**【 安全性（Safety） ＞ シンプルさ（KISS） ＞ メモリ効率（Memory） ＞ CPU効率（CPU） 】**

1. **安全性の最優先（Defensive Programming）**: フェイルセーフ、厳格な型安全、確実なリソース解放（リーク・競合ゼロ）を徹底する。
2. **シンプルさの維持（KISS 原則 & 驚き最小の原則）**: 独自の複雑な仕組みを作らず標準機構に素直に乗せ、利用側・メンテナーに驚きを与えない。
3. **メモリ効率の優先（Avoid Premature Optimization）**: わずかな CPU サイクル短縮のためにメモリを犠牲にせず、不要なコピーやピークメモリ増大を抑える。

---

## 3. 開発・リファクタリングの標準サイクル

機能追加やリファクタリングを行う際は、必ず以下の **3ステップのサイクル** を順に回すこと（ドキュメント整備のみの場合はステップ 1 のみで完結する）。
**各ステップの完了時は必ずユーザーのレビューを受け、ユーザーからの合図（承認・進行指示）を待ってから次のステップへ進むこと。勝手に次のステップへ進んではならない。**

1. **ドキュメント修正（最重要ディスカッション）**: 仕様（`specs/architectures/*.md` 等）をユーザーと合意して確定する。
2. **テストコード修正**: 合意された仕様に基づきテストを追加・修正し（この時点では失敗してよい）、レビュー・合意を得る。
3. **コード修正**: テストをパスさせるように実装し、全テスト合格を確認してレビューを受ける。

---

## 4. グローバル運用ルール（全作業共通）

- **事前確認の徹底**: 実装・変更前に判断が必要な選択肢がある場合は、作業を始める前に必ずユーザーへ質問して方針を確定させる。
- **MoSCoW 形式による提案・レビュー**: 精査・改善提案時は指摘事項を以下の 4 段階に分類して提示し、ユーザーの合意を得てから変更を行うこと：
  - `[Must]`: 仕様違反・矛盾・重大な欠落・クリティカルな不具合（マージ不可・必須対応）
  - `[Should]`: 設計改善・曖昧さや重複の排除・安定性向上（強く推奨）
  - `[Could]`: 些細なスリム化・可読性や表現の微調整（余力があれば対応、省略可能）
  - `[Won't]`: 今回は意図的にスコープ外とする領域・将来の課題（スコープクリープ防止）
- **FVM の使用**: 本リポジトリは FVM（`.fvmrc`）でバージョンを固定しているため、必ず `fvm flutter ...` および `fvm dart ...` を使用すること。
- **Git ブランチ運用**: [`specs/guidelines/branch-strategy.md`](specs/guidelines/branch-strategy.md) に従うこと（`main` 直接コミット禁止、作業ブランチ作成、`--no-ff` マージ必須）。
- **言語運用ポリシー**: [`specs/guidelines/language-policy.md`](specs/guidelines/language-policy.md) に従うこと（ユーザー対話および `specs/` は日本語、コード・テスト・コミット・公開ドキュメント等の成果物は英語 [US English]）。

---

## 5. 作業領域別の参照先

- **内部仕様・開発管理（日本語正本）**: [`specs/README.md`](specs/README.md)
- **公開リファレンス（英語正本）**: [`docs/README.md`](docs/README.md)
- **アーキテクチャ仕様・対象環境・設計禁止事項**: [`specs/architectures/architecture.md`](specs/architectures/architecture.md)
- **ファイル配置・構成変更時**: [`specs/guidelines/directory-structure.md`](specs/guidelines/directory-structure.md)
- **テスト作成・検証時**: [`specs/guidelines/testing-policy.md`](specs/guidelines/testing-policy.md)
