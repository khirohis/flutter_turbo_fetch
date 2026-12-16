# Windows ネイティブ層仕様（WinHTTP）

> 共通仕様・不変条件・共通エラーコードは [`native-layer.md`](native-layer.md) を参照。

## 1. 構成フック公開 C API と共有セッション寿命

- **公開 C API（`flutter_turbo_fetch_plugin_c_api.h`）**:
  - 既存の `FlutterTurboFetchPluginCApiRegisterWithRegistrar` に加え、C++ 型および WinSDK ヘッダ非露出の 2 系統個別 C API を提供する（`winhttp` は CMake `PUBLIC` 公開、`TurboWinHttpHandle` は `HINTERNET` と同一型の `void*` エイリアス）。
  - 登録順不問・スロット独立（各 `void* user_data` はホスト側がプロセス寿命で管理）で以下を提供する：
    - `FlutterTurboFetchWinHttpSetSessionConfigurator(TurboWinHttpSessionConfigurator, void*)`: 既定設定済みの同期セッションハンドルをインプレース構成する（`WINHTTP_FLAG_ASYNC` 誤指定防止、セッション生成ごとに適用されるためスレッドセーフ実装前提）。
    - `FlutterTurboFetchWinHttpSetRequestConfigurator(TurboWinHttpRequestConfigurator, void*)`: 送信前リクエストハンドルと読み取り専用 `TurboWinHttpRequestInfo`（`struct_size`, `host`, `port`, `is_https`, `method`, `path_and_query`；コールバック呼び出し中のみ有効な null 終端 UTF-16 ビュー・ゼロコピー渡し）をインプレース構成する。
  - **登録契約（`TurboWinHttpStatus`）**: `configurator == NULL && user_data != NULL` は常に `kTurboWinHttpInvalidArgument`。未生成時は上書き・`NULL` リセットを許容し（`kTurboWinHttpOk`）、**初回セッション生成成功で全登録 API をプロセス寿命で不可逆ロックし以降は `kTurboWinHttpAlreadyInitialized` を返す**（生成中コールバックからの再入も非デッドロックで同エラー；途中入れ替え非サポート）。`SessionConfigurator` 失敗・例外時は候補ハンドルを即クローズし未生成・未ロックのまま `unknown` を返す。登録設定自体はプロセス寿命で維持する。
- **共有セッション・接続キャッシュ（`TurboSessionManager`）**:
  - 初回リクエスト時に OS 自動プロキシ・HTTP/2・gzip/deflate 透過解凍を有効化した単一の同期 WinHTTP セッションを遅延生成して登録済み `SessionConfigurator` を適用し、同一オリジン（ホスト・ポート）の接続ハンドルを有界キャッシュで再利用する。
  - WinHTTP ハンドル本体（共有セッション・接続キャッシュ）は Plugin 破棄時に全解放し、再生成時は登録済み `SessionConfigurator` を再適用する。

## 2. ライフサイクルと実行層（`FlutterTurboFetchPlugin` / `TurboHttpExecutor` / `WinHttpTransport`）

- **ブリッジ連携**: Windows C API 経由で Pigeon Host API の登録および破棄時シャットダウンを行う（`FlutterTurboFetchPlugin` 本体は WinHTTP 非依存）。
- **同期実行・構成順序・直接読み出し**:
  - WinHTTP 固有のサイズ上限を含む事前検証後、OS スレッドプール上で同期通信を実行する。
  - リクエスト生成直後・キャンセル対象登録（`RequestContext`）前に **`RequestConfigurator` → プラグイン必須制約（明示指定フェーズのみの `WINHTTP_OPTION_*_TIMEOUT` 個別上書き、`!follow_redirects` 時の `WINHTTP_DISABLE_REDIRECTS`、非推奨 `allow_bad_certificates == true` 時の `WINHTTP_OPTION_SECURITY_FLAGS`）** の順で適用し、フック実行中のハンドル破棄競合を防止する（`RequestConfigurator` 失敗・例外時は即クローズし送信せず `unknown` を返却）。
  - キャンセル時は排他制御下でリクエストハンドルをクローズして即時中断し、シャットダウン時は実行スレッド完了待機後にトランスポートを全解放する。
  - 接続・送信・受信フェーズを追跡してタイムアウトを分類し、レスポンスボディは中間チャンクコピーを排除して結果バッファへ直接読み込む。

## 3. エラーマッピング（WinHTTP → 共通エラーコード）

読み出し経路の `maxResponseBytes` 超過は最優先で `maxResponseBytesExceeded` とし、WinHTTP API エラー時は下表の上から順に評価する（WinHTTP 標準タイムアウトのみを使用するため、キャンセル状態が `ERROR_WINHTTP_TIMEOUT` より優先）。

| ネイティブエラー / 状態 | 共通エラーコード | 判定条件 |
| :--- | :--- | :--- |
| `maxResponseBytes` 上限超過 | `maxResponseBytesExceeded` | `Content-Length` または累積読み出し量が上限超過 |
| キャンセル状態 / `ERROR_WINHTTP_OPERATION_CANCELLED` / `ERROR_INVALID_HANDLE` | `cancel` | キャンセルまたはシャットダウンに伴うハンドル中断（リクエストハンドルは排他制御下で中断時のみ別スレッドからクローズされる前提） |
| `ERROR_WINHTTP_TIMEOUT`（接続 / 送信 / 受信フェーズ） | `connectionTimeout` / `sendTimeout` / `receiveTimeout` | 発生フェーズに応じて分類 |
| `ERROR_WINHTTP_SECURE_FAILURE` / `ERROR_WINHTTP_CLIENT_AUTH_CERT_NEEDED` / `SEC_E_*` | `badCertificate` | 証明書検証・TLS 接続エラー |
| `ERROR_WINHTTP_NAME_NOT_RESOLVED` / `CANNOT_CONNECT` / `CONNECTION_ERROR` / `INVALID_URL` / `UNRECOGNIZED_SCHEME` / `REDIRECT_FAILED` | `connectionError` | 接続不良・名前解決失敗・リダイレクト異常・不正 URL / ヘッダ |
| 構成フック失敗・その他未分類エラー | `unknown` | `SessionConfigurator` / `RequestConfigurator` の `false` 返却・例外捕捉、予期せぬ実行時エラー |
