# Windows ネイティブ層仕様（WinHTTP）

> 共通仕様・不変条件・共通テストケース表・タイマー意味論・共通エラー優先順位は [`native-layer.md`](native-layer.md) を参照。本仕様では Windows 固有の差分のみを定義する。

## 1. 構成フック公開 C API と共有セッション寿命

- **公開 C API（`flutter_turbo_fetch_plugin_c_api.h`）**:
  - 既存の `FlutterTurboFetchPluginCApiRegisterWithRegistrar` に加え、C++ 型および WinSDK ヘッダ非露出の 2 系統個別 C API を提供する（`winhttp` は CMake `PUBLIC` 公開、`TurboWinHttpHandle` は `HINTERNET` と同一型の `void*` エイリアス）。
  - 登録順不問・スロット独立（各 `void* user_data` の寿命・解除条件は下記ステータス契約参照）で以下を提供する：
    - `FlutterTurboFetchWinHttpSetSessionConfigurator(TurboWinHttpSessionConfigurator, void*)`: 既定設定済みの非同期セッションハンドル（`WINHTTP_FLAG_ASYNC` 有効）をインプレース構成する（ロック外実行で再入安全、セッション生成ごとに適用されるためスレッドセーフ実装前提；セッション単位の `WinHttpSetStatusCallback` 登録は行わないこと）。
    - `FlutterTurboFetchWinHttpSetRequestConfigurator(TurboWinHttpRequestConfigurator, void*)`: 送信前リクエストハンドルと読み取り専用 `TurboWinHttpRequestInfo`（`struct_size`, `host`, `port`, `is_https`, `method`, `path_and_query`；コールバック呼び出し中のみ有効な null 終端 UTF-16 ビュー・ゼロコピー渡し、`host` は IPv6 リテラル時ブラケット付き、`method` は ASCII 大文字正規化済み、`path_and_query` は `#fragment` 除去済み・パス空時は `"/"` 補完）をインプレース構成する（内部コールバック・コンテキスト値はプラグインが後段で設定・所有するため上書きしないこと）。
  - **固有ステータス契約（`TurboWinHttpStatus`）**: `configurator == NULL && user_data != NULL` は常に `kTurboWinHttpInvalidArgument`。`SessionConfigurator` / `RequestConfigurator` の**両スロットとも**、初回セッション生成の開始前であれば上書きおよび `(NULL, NULL)` による解除が可能で `kTurboWinHttpOk` を返す（上書き・解除後に旧 `user_data` を解放可能）。初回セッション生成の開始中および成功後は**両 API とも** `kTurboWinHttpAlreadyInitialized` を返す（Request 側も初回セッション生成によりロックされる）。同一 `TurboSessionManager` インスタンス上で初回生成へ同時到達した並行リクエストは single-flight で直列化し、失敗時（`SessionConfigurator` の `false` 返却・例外送出または WinHTTP 初期化失敗）は候補ハンドルを即クローズして同一試行の待機者へ同一失敗を共有返却したうえで未ロック状態へ戻し、再び `kTurboWinHttpOk` での再登録・解除および後続の新規リクエストからの再試行を可能とする（`SessionConfigurator` 内からの再入生成はデッドロックさせず `unknown` で失敗させる；複数 Plugin／複数ウィンドウで別 `TurboSessionManager` が並行生成される場合はそれぞれ適用されるためスレッドセーフ実装前提）。初回成功後はプロセス寿命で不可逆ロックし（解除不可、登録 `user_data` はプロセス寿命で保持）、Plugin 破棄後の再生成時に失敗した場合もロック状態を維持したままエラー返却する。登録設定自体はプロセス寿命で維持する。
- **共有セッション・接続キャッシュ（`TurboSessionManager`）**:
  - 初回リクエスト時に `WINHTTP_FLAG_ASYNC` を有効化した単一の非同期 WinHTTP セッションを遅延生成し、OS 自動プロキシ（`WinHttpOpen` 失敗時のみ既定プロキシへフォールバック；通信時の PAC/WPAD 異常は `connectionError`）・HTTP/2（HTTP/1.1 自動フォールバック許容）・gzip/deflate 透過解凍・既定タイムアウト（60s/30s）を適用したうえで登録済み `SessionConfigurator` をロック外で適用する（透過解凍・既定タイムアウト設定の失敗は握りつぶさず初期化失敗扱いとする）。ホスト名を ASCII 小文字正規化した同一オリジン（ホスト・ポート）の接続ハンドルを有界キャッシュで再利用する。
  - WinHTTP ハンドル本体（共有セッション・接続キャッシュ）は Plugin 破棄時に全解放し、再生成時は登録済み `SessionConfigurator` を再適用する。

## 2. ライフサイクルと実行層固有仕様（`FlutterTurboFetchPlugin` / `TurboHttpExecutor` / `WinHttpTransport`）

- **破棄時解放・非同期駆動・ハンドル生存管理**:
  - `~FlutterTurboFetchPlugin()` では `TurboFetchHostApi::SetUp(messenger, nullptr)` による Host API 登録解除および不可逆シャットダウンを必ず実行する。Flutter Windows の `BinaryReply` はスレッドセーフ（任意スレッドから呼び出し可能・Engine 破棄後はラッパー側で安全に破棄）なため、完了コールバックはバックグラウンドスレッド（開始ディスパッチワーカーまたは WinHTTP 非同期コールバックスレッド）から直接返却する。
  - リクエストの開始フェーズ（セッション／接続取得・`RequestConfigurator`・`WinHttpSendRequest` 発行）は UI スレッド非ブロック維持のため軽量な Win32 スレッドプール（`TP_POOL`）上で実行し、以降の I/O 進行（送信完了・ボディ書き込み・ヘッダ受信・ボディ読み取り・`307`/`308` 再送・エラー・ハンドル閉鎖）は `WINHTTP_FLAG_ASYNC` の `WINHTTP_STATUS_CALLBACK` でイベント駆動実行する（ブロッキング I/O によるスレッド占有を排除する）。
  - Win32 スレッドプールのクリーンアップで未開始・キュー滞留中タスク（`WorkTask`）が破棄されても、リークさせず全件へ `cancel` コールバックを 1 回呼び出す。
  - **ABA / Use-After-Close / UAF の構造的防止および完了コールバック契約**:
    - 非同期 WinHTTP の各 API 呼び出し（`WinHttpSendRequest` / `WinHttpWriteData` / `WinHttpReceiveResponse` / `WinHttpReadData` / `WinHttpQueryHeaders`）はノンブロッキングで即座に返るため、呼び出し中参照カウント（`active_api_calls`）と閉鎖要求フラグを内部ロックで排他管理する。進行中 API 呼び出しが無い時点でのみロック外から `WinHttpCloseHandle` を 1 回だけ実行する（API 呼び出し中に `Cancel()` / `Shutdown()` が到達した場合は、当該ノンブロッキング API の復帰直後に即クローズする）ことで、閉鎖済み `HINTERNET` の再利用（ABA / Use-After-Close）とコールバック競合デッドロックを双方防止する。
    - リクエスト状態の所有権（`std::shared_ptr`）を `WINHTTP_OPTION_CONTEXT_VALUE` へ紐付け、`WINHTTP_CALLBACK_FLAG_HANDLES` により最終通知 `WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING` を受領した時点で解放する（遅延コールバックによる UAF 防止）。
    - **完了コールバックの送出境界**: コールバック・コンテキスト有効化**後**のリクエストは、正常完了・エラー・キャンセル・シャットダウンのいずれの終端経路でも `WinHttpCloseHandle` 後に発火する最終通知 `WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING` 内でアクティブ登録解除とハンドル状態解放を確定させたうえで、ロック外からユーザー完了コールバックをちょうど 1 回呼び出す（`Cancel()` 呼び出し元スレッド上での同期コールバックや遅延通知との競合を構造的に防止する）。コールバック・コンテキスト有効化**前**の失敗・キャンセル（フック失敗・`WinHttpSetOption` / `WinHttpSetStatusCallback` 失敗等）は `WinHttpCloseHandle` で直接クローズし、開始ディスパッチワーカー上からロック外で 1 回呼び出す。
  - 外部スレッドからの並行 `Shutdown()` は、全開始タスクの完了・全ユーザー完了コールバックの終了・および全リクエストハンドルの `WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING` 完了をすべて待機してからスレッドプールおよびセッション／接続キャッシュを解放して復帰する。完了コールバック・構成フック・WinHTTP ステータスコールバックを実行中のスレッド上からの再入 `Shutdown()` 時のみ、デッドロック回避のため自スレッド完了待機を行わない（最終 teardown は外部スレッドからの `Shutdown()` または `FlutterTurboFetchPlugin` / `TurboHttpExecutor` 破棄時に完了させる前提とし、破棄はコールバック／ワーカースレッド外で行う）。
- **構成順序・307/308 再送・タイムアウト制約・直接読み出し**:
  - リクエスト生成直後・`HINTERNET` をキャンセル中断用ハンドル管理へ紐付ける前（Executor 側のアクティブ登録は開始前に完了済みであり別段階）に **既定ステートレス設定（`WINHTTP_OPTION_AUTOLOGON_POLICY = WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH` による暗黙イントラネット自動ログオン抑止） → `RequestConfigurator` → プラグイン必須制約（`WINHTTP_DISABLE_COOKIES` による自動 Cookie 無効化および `!follow_redirects` 時の `WINHTTP_DISABLE_REDIRECTS` 併設［`WINHTTP_OPTION_DISABLE_FEATURE` は Set 専用かつ上書き仕様のため `RequestConfigurator` 側で設定した `WINHTTP_DISABLE_AUTHENTICATION` 等の他ビットは維持されない］、明示指定フェーズのみの `WINHTTP_OPTION_*_TIMEOUT` 個別上書き、非推奨 `allow_bad_certificates == true` 時の `WINHTTP_OPTION_SECURITY_FLAGS`、および内部非同期ステータスコールバック `WinHttpSetStatusCallback`・`WINHTTP_OPTION_CONTEXT_VALUE` の設定）** の順で適用する（コールバック有効化前のフック失敗・例外・設定失敗時は直接クローズして送信せず `unknown` を返却し、キャンセル到達時は `cancel` を返却する）。
  - `WinHttpReceiveResponse` の非同期エラー通知（`WINHTTP_CALLBACK_STATUS_REQUEST_ERROR` の `ERROR_WINHTTP_RESEND_REQUEST`、または即時エラー戻り値）を受けた場合は、上限回数内でリクエスト（ボディ含む）を再送する非同期遷移により `307` / `308` ボディ付きリダイレクトを完了させる。
  - WinHTTP 仕様上、`connect_timeout_ms` は Resolve・Connect 双方（`WINHTTP_OPTION_RESOLVE_TIMEOUT` / `WINHTTP_OPTION_CONNECT_TIMEOUT`）へ設定し、`receive_timeout_ms` はソケット受信アイドルである `WINHTTP_OPTION_RECEIVE_TIMEOUT` のみへ設定する（レスポンスヘッダ総受信期限 `WINHTTP_OPTION_RECEIVE_RESPONSE_TIMEOUT` 既定 90s はフック設定温存のため意図的に上書きせず OS 既定／構成フックに委譲するため、`receive_timeout_ms <= 0` または `> 90s` でもヘッダ総期限 90s は残る）。自動リダイレクト内部処理中のタイムアウトは `receiveTimeout` へ合流するが、`ERROR_WINHTTP_RESEND_REQUEST` 再送ループ内の `WinHttpSendRequest` / `WinHttpWriteData` はそれぞれ接続・送信フェーズとして分類する。
  - レスポンスボディは `WINHTTP_CALLBACK_STATUS_READ_COMPLETE` ごとに中間チャンクコピーを排除して結果バッファへ直接読み込む。

## 3. エラーマッピング（WinHTTP → 共通エラーコード）

下表の上から順に評価する（WinHTTP 標準タイムアウトのみを使用するため、キャンセル状態が `ERROR_WINHTTP_TIMEOUT` より優先）。

| ネイティブエラー / 状態 | 共通エラーコード | 判定条件 |
| :--- | :--- | :--- |
| `maxResponseBytes` 上限超過 | `maxResponseBytesExceeded` | **最優先**: `Content-Length` または累積読み出し量が上限超過 |
| キャンセル状態 / `ERROR_WINHTTP_OPERATION_CANCELLED` | `cancel` | キャンセル / シャットダウン中断 / シャットダウン済み要求（`is_cancelled == false` の `ERROR_INVALID_HANDLE` は `unknown`） |
| `ERROR_WINHTTP_TIMEOUT`（接続 / 送信 / 受信フェーズ） | `connectionTimeout` / `sendTimeout` / `receiveTimeout` | 発生フェーズに応じて分類 |
| `ERROR_WINHTTP_SECURE_FAILURE` / `CLIENT_AUTH_CERT_NEEDED` / `SECURE_CERT_*` / `SECURE_CHANNEL_ERROR` / `SECURE_INVALID_CA` / `SECURE_INVALID_CERT` / 代表 `SEC_E_*`（`SEC_E_UNTRUSTED_ROOT` / `SEC_E_CERT_EXPIRED` / `SEC_E_WRONG_PRINCIPAL` / `SEC_E_ILLEGAL_MESSAGE` / `SEC_E_INVALID_TOKEN`） | `badCertificate` | 証明書検証・TLS 接続エラー |
| `ERROR_WINHTTP_NAME_NOT_RESOLVED` / `CANNOT_CONNECT` / `CONNECTION_ERROR` / `INVALID_URL` / `UNRECOGNIZED_SCHEME` / `REDIRECT_FAILED` / `INVALID_SERVER_RESPONSE` / `HEADER_NOT_FOUND` / `RESEND_REQUEST`（再送上限超過時） / `SHUTDOWN` / `AUTO_PROXY_SERVICE_ERROR` / `AUTODETECTION_FAILED` / `UNABLE_TO_DOWNLOAD_SCRIPT` / `BAD_AUTO_PROXY_SCRIPT` | `connectionError` | 接続不良・名前解決失敗・リダイレクト異常・応答異常・プロキシ自動検出/PAC 取得失敗・事前検証失敗 |
| 構成フック失敗・コールバック例外・セッション初期化失敗（`WinHttpOpen` 失敗含む）・内部 `WinHttpSetOption` / `WinHttpSetStatusCallback` 失敗・`ERROR_INVALID_PARAMETER`・未キャンセル時の `ERROR_INVALID_HANDLE`・その他未分類エラー | `unknown` | `SessionConfigurator` / `RequestConfigurator` 失敗・例外捕捉、セッション初期化失敗、ハンドル契約違反、予期せぬ実行時エラー |
