# Windows ネイティブ層仕様（WinHTTP）

> 共通仕様・不変条件・共通テストケース表・タイマー意味論・共通エラー優先順位は [`native-layer.md`](native-layer.md) を参照。本仕様では Windows 固有の差分のみを定義する。

## 1. 構成フック公開 C API と共有セッション寿命

- **公開 C API（`flutter_turbo_fetch_plugin_c_api.h`）**:
  - 既存の `FlutterTurboFetchPluginCApiRegisterWithRegistrar` に加え、C++ 型および WinSDK ヘッダ非露出の 2 系統個別 C API を提供する（`winhttp` は CMake `PUBLIC` 公開、`TurboWinHttpHandle` は `HINTERNET` と同一型の `void*` エイリアス）。
  - 登録順不問・スロット独立（各 `void* user_data` はホスト側がプロセス寿命で管理）で以下を提供する：
    - `FlutterTurboFetchWinHttpSetSessionConfigurator(TurboWinHttpSessionConfigurator, void*)`: 既定設定済みの同期セッションハンドルをインプレース構成する（`WINHTTP_FLAG_ASYNC` 誤指定防止、ロック外実行で再入安全、セッション生成ごとに適用されるためスレッドセーフ実装前提）。
    - `FlutterTurboFetchWinHttpSetRequestConfigurator(TurboWinHttpRequestConfigurator, void*)`: 送信前リクエストハンドルと読み取り専用 `TurboWinHttpRequestInfo`（`struct_size`, `host`, `port`, `is_https`, `method`, `path_and_query`；コールバック呼び出し中のみ有効な null 終端 UTF-16 ビュー・ゼロコピー渡し、`path_and_query` は `#fragment` 除去済み）をインプレース構成する。
  - **固有ステータス契約（`TurboWinHttpStatus`）**: `configurator == NULL && user_data != NULL` は常に `kTurboWinHttpInvalidArgument`。未生成時は `kTurboWinHttpOk`、初回生成開始・ロック後は `kTurboWinHttpAlreadyInitialized` を返す（`SessionConfigurator` 失敗時は候補ハンドルを即クローズし未ロック維持）。登録設定自体はプロセス寿命で維持する。
- **共有セッション・接続キャッシュ（`TurboSessionManager`）**:
  - 初回リクエスト時に OS 自動プロキシ・HTTP/2・gzip/deflate 透過解凍を有効化した単一の同期 WinHTTP セッションを遅延生成して登録済み `SessionConfigurator` を適用し、ホスト名を ASCII 小文字正規化した同一オリジン（ホスト・ポート）の接続ハンドルを有界キャッシュで再利用する。
  - WinHTTP ハンドル本体（共有セッション・接続キャッシュ）は Plugin 破棄時に全解放し、再生成時は登録済み `SessionConfigurator` を再適用する。

## 2. ライフサイクルと実行層固有仕様（`FlutterTurboFetchPlugin` / `TurboHttpExecutor` / `WinHttpTransport`）

- **破棄時解放とスレッドプール安全性**:
  - `~FlutterTurboFetchPlugin()` では `TurboFetchHostApi::SetUp(messenger, nullptr)` による Host API 登録解除および不可逆シャットダウンを必ず実行する。完了コールバックおよび構成フック（`SessionConfigurator` / `RequestConfigurator`）を含むスレッドプールワーカースレッド上からの再入 `Shutdown()` で自スレッド待機（デッドロック）を起こさない。
  - Win32 スレッドプールのクリーンアップで未開始・キュー滞留中タスク（`WorkTask`）が破棄されても、リークさせず全件へ `cancel` コールバックを 1 回呼び出す。
  - キャンセル時のハンドル中断では、閉鎖済み `HINTERNET` の再利用（ABA / Use-After-Close）を防止する排他・生存管理を行う。
- **構成順序・307/308 再送・タイムアウト制約・直接読み出し**:
  - リクエスト生成直後・キャンセル対象登録前に **`RequestConfigurator` → プラグイン必須制約（`WINHTTP_DISABLE_COOKIES` による自動 Cookie 無効化、明示指定フェーズのみの `WINHTTP_OPTION_*_TIMEOUT` 個別上書き、`!follow_redirects` 時の `WINHTTP_DISABLE_REDIRECTS`、非推奨 `allow_bad_certificates == true` 時の `WINHTTP_OPTION_SECURITY_FLAGS`）** の順で適用する（フック失敗・例外時は即クローズし送信せず `unknown` を返却）。
  - `WinHttpReceiveResponse` が `ERROR_WINHTTP_RESEND_REQUEST` を返した場合は、上限回数内でリクエスト（ボディ含む）を再送するループにより `307` / `308` ボディ付きリダイレクトを完了させる。
  - WinHTTP 仕様上、`connect_timeout_ms` は Resolve・Connect 双方へ設定され、リダイレクト次ホップのタイムアウトは `receiveTimeout` へ合流する。
  - レスポンスボディは中間チャンクコピーを排除して結果バッファへ直接読み込む。

## 3. エラーマッピング（WinHTTP → 共通エラーコード）

下表の上から順に評価する（WinHTTP 標準タイムアウトのみを使用するため、キャンセル状態が `ERROR_WINHTTP_TIMEOUT` より優先）。

| ネイティブエラー / 状態 | 共通エラーコード | 判定条件 |
| :--- | :--- | :--- |
| `maxResponseBytes` 上限超過 | `maxResponseBytesExceeded` | **最優先**: `Content-Length` または累積読み出し量が上限超過 |
| キャンセル状態 / `ERROR_WINHTTP_OPERATION_CANCELLED` / `ERROR_INVALID_HANDLE` | `cancel` | キャンセル / シャットダウン中断 / シャットダウン済み要求 |
| `ERROR_WINHTTP_TIMEOUT`（接続 / 送信 / 受信フェーズ） | `connectionTimeout` / `sendTimeout` / `receiveTimeout` | 発生フェーズに応じて分類 |
| `ERROR_WINHTTP_SECURE_FAILURE` / `CLIENT_AUTH_CERT_NEEDED` / `SECURE_CERT_*` / `SECURE_CHANNEL_ERROR` / `SECURE_INVALID_CA` / `SECURE_INVALID_CERT` / `SEC_E_*` | `badCertificate` | 証明書検証・TLS 接続エラー |
| `ERROR_WINHTTP_NAME_NOT_RESOLVED` / `CANNOT_CONNECT` / `CONNECTION_ERROR` / `INVALID_URL` / `UNRECOGNIZED_SCHEME` / `REDIRECT_FAILED` / `INVALID_SERVER_RESPONSE` / `HEADER_NOT_FOUND` / `RESEND_REQUEST`（再送上限超過時） / `SHUTDOWN` / プロキシ接続失敗系 | `connectionError` | 接続不良・名前解決失敗・リダイレクト異常・応答異常・事前検証失敗 |
| 構成フック失敗・コールバック例外・内部 `WinHttpSetOption` 失敗・その他未分類エラー | `unknown` | `SessionConfigurator` / `RequestConfigurator` 失敗・例外捕捉、予期せぬ実行時エラー |
