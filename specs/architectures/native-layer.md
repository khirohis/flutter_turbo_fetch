# ネイティブ層共通仕様および通信ブリッジ仕様

> 通信方式（MethodChannel/Pigeon vs FFI）の比較背景については [`docs/design-rationale.md`](../../docs/design-rationale.md) を参照。  
> 各 OS 固有の設計・エラーマッピングについては [`android-native-layer.md`](./android-native-layer.md) / [`darwin-native-layer.md`](./darwin-native-layer.md) / [`windows-native-layer.md`](./windows-native-layer.md) / [`linux-native-layer.md`](./linux-native-layer.md) を参照。

---

## 1. Dart ⇄ ネイティブ間の通信ブリッジ仕様（Pigeon）

通信ブリッジには **Pigeon（`StandardMessageCodec` ベースの型安全コード生成、`@HostApi` + `@async`）** を採用し、OS バックグラウンドで結合した単一のレスポンスボディ `Uint8List` を 1 リクエストにつき 1 往復でやり取りする。  
※ 生成コードの出力先・設定の正本は [`pigeons/messages.dart`](../../pigeons/messages.dart) とする（iOS / macOS は `darwin/` 単一 Swift、Windows は C++ Client Wrapper、Linux は GObject C API を採用）。

- **リクエスト情報（`TurboHttpRequest`）**:
  - `requestId`: リクエスト識別子（キャンセル紐付け用）
  - `url` / `method` / `headers`（`Map<String?, String?>`） / `body`（nullable `Uint8List`）
  - `connectTimeoutMs` / `receiveTimeoutMs` / `sendTimeoutMs`: 各フェーズのタイムアウト（ミリ秒）
  - `followRedirects`: リダイレクト追従設定（真偽値）
  - `allowBadCertificates`: 自己署名証明書等の許可設定（ローカル検証用、デフォルト `false`。Android Cronet では非サポート）
  - `maxResponseBytes`: レスポンスボディの最大許容バイト数（nullable、未指定時は無制限）
- **レスポンス情報（`TurboHttpResponse`）**:
  - `statusCode` / `statusMessage`
  - `headers`: マルチバリュー対応レスポンスヘッダ（`Map<String?, Object?>?`。ネイティブ層は `List<String>` 値で返却〔単一 `String` 値も許容〕し、Dart 側で小文字キーの `Map<String, List<String>>` へ正規化）
  - `body`: 一括結合済みレスポンスボディ（`Uint8List`）
  - `errorCode` / `errorMessage`: エラー発生時の共通エラーコードと詳細メッセージ
- **キャンセル API（`TurboFetchHostApi`）**:
  - `cancelRequest(requestId)`: 指定リクエストを即座に中断する。
  - ※ 全リクエストの一括破棄は、Engine デタッチ時に各ネイティブの内部 `shutdown()` で実行されるほか、Dart の `close(force: true)` からは管理中のアクティブ `requestId` ごとに `cancelRequest` が呼び出される。

---

## 2. 全プラットフォーム共通のアーキテクチャ不変条件

すべての対応 OS（Android / iOS / macOS / Windows / Linux）のネイティブ実装は、以下の共通設計原則に従う。

1. **3層クラス責務分離（SRP & テスタビリティ）**:
   - **`FlutterTurboFetchPlugin`（インターフェース層）**: Flutter Engine / Pigeon とのブリッジおよびメインスレッドへのコールバック返却を担当し、HTTP 通信ライブラリへの直接依存を持たない。
   - **`TurboHttpExecutor`（通信実行・タスク管理層）**: 実行中リクエストの排他管理、1 リクエスト単位の非同期一括受信、およびネイティブ例外から共通エラーコードへの分類を担当する。
   - **`TurboClientManager` / `TurboSessionManager`（セッション・接続管理層）**: HTTP/2 共有クライアント/セッションの保持、および Shutdown 後の自動再生成（再アタッチ復帰）を担当する。
2. **事前検証・リダイレクト安全性・競合防止とコールバック保証**:
   - 通信開始前に HTTP メソッド、URL（`http` / `https` スキーム・ホスト必須・制御文字禁止）、およびヘッダ（RFC 準拠のキー・値、制御文字禁止）を検証し、不正時はクラッシュさせずアクティブ管理へ登録する前に即座に `connectionError` レスポンスを返却する。
   - リダイレクト追従時（`followRedirects = true`）はリダイレクト先も `http` / `https` スキームのみに制限する（フェイルクローズ）。
   - 非同期通信タスクを開始する **前に必ず同期的に `requestId` をアクティブ管理マップへ登録** し、直後のキャンセル呼び出しや即時完了との競合（Race Condition）を防止する。
   - 正常完了・エラー・キャンセルのいずれの経路でも、通信ハンドルと登録情報を確実に解放した上でコールバックを **1 リクエストにつき 1 回のみ** 呼び出す。
3. **`maxResponseBytes` の 2 段階フェイルセーフ検証**:
   - 上限指定時（負値は `0` に正規化）は、(1) `Content-Length` ヘッダ（リダイレクト中間応答等を除く）および (2) 実データ量の 2 段階で検証し、超過時は切り詰めて正常返却せず `maxResponseBytesExceeded` を返却する（ストリーム読み出しを行う OS では超過検知時点で即座に通信を中断する）。
4. **Engine デタッチ時のクリーンアップと自動復帰**:
   - Engine デタッチ（またはプラグイン破棄）時は、実行中の全リクエストを一括キャンセルし、共有セッション・接続プール・ワーカースレッドを確実に解放する。
   - 再アタッチや再リクエスト時の自動再生成復帰は `TurboClientManager` / `TurboSessionManager`（および再アタッチ時に新規生成される `FlutterTurboFetchPlugin`）が担う（C++ 層のシャットダウン済み `TurboHttpExecutor` インスタンス自体は不可逆とし、以降の要求は `cancel` で拒否する）。

---

## 3. プラットフォーム共通エラーコード体系

ネイティブ層で発生した例外・エラーは、Dart 層の `DioExceptionType` と整合する以下の共通エラーコードへ正規化して返却する。複合状態が重なった場合は原則として **`maxResponseBytesExceeded` → フェーズ別タイムアウト → `cancel` → 各種通信・証明書・その他エラー** の優先順で判定する。

| 共通エラーコード | 対応する `DioExceptionType` | 発生契機 |
| :--- | :--- | :--- |
| `cancel` | `DioExceptionType.cancel` | `cancelRequest` 呼び出し、または通信中断 |
| `connectionTimeout` | `DioExceptionType.connectionTimeout` | TCP 接続確立 / TLS ハンドシェイク時のタイムアウト |
| `sendTimeout` | `DioExceptionType.sendTimeout` | リクエストボディ送信中のタイムアウト |
| `receiveTimeout` | `DioExceptionType.receiveTimeout` | レスポンス待機・ボディ受信中のタイムアウト |
| `badCertificate` | `DioExceptionType.badCertificate` | SSL/TLS 証明書検証エラー |
| `maxResponseBytesExceeded` | `DioExceptionType.unknown` | 受信データ量が `maxResponseBytes` 上限を超過（上限値をメッセージに明記） |
| `connectionError` | `DioExceptionType.connectionError` | DNS 解決失敗、接続拒否、到達不能、不正な URL / ヘッダ等 |
| `unknown` | `DioExceptionType.unknown` | 非サポート設定、ネイティブエンジン初期化失敗、その他予期せぬ実行時例外 |
