# Linux ネイティブ層仕様（libcurl）

> 共通仕様・不変条件・共通エラーコードは [`native-layer.md`](native-layer.md) を参照。

## 1. 構成フック公開 C API と共有セッション寿命

- **公開 C API（`include/flutter_turbo_fetch/flutter_turbo_fetch_plugin.h`）**:
  - 既存の `flutter_turbo_fetch_plugin_register_with_registrar` に加え、`<curl/curl.h>` ヘッダ非露出の単一 C API を提供する（libcurl は CMake `PUBLIC` 公開、`TurboCurlHandle` は `CURL*` と同一型の `void*` エイリアス、`CURLM*` は単一イベントループ専有不変条件保護のため非露出）。
  - `flutter_turbo_fetch_curl_set_request_configurator(TurboCurlRequestConfigurator, void*)`: 送信前 easy handle（`TurboCurlHandle`）と読み取り専用 `TurboCurlRequestInfo`（`struct_size`, `url`, `host`, `port`, `is_https`, `method`, `path_and_query`；コールバック呼び出し中のみ有効な null 終端 UTF-8 ビュー、`host` は IPv6 リテラル時ブラケット付き、`path_and_query` はフラグメント除外・パス空時は先頭 `"/"` 補完）をインプレース構成する。`void* user_data` はホスト側がプロセス寿命で管理し、コールバックは複数インスタンス並行実行を想定したスレッドセーフ実装前提（ハンドル破棄・リセットおよび C++ 例外送出禁止）。
  - **登録契約（`TurboCurlStatus`）**: `configurator == NULL && user_data != NULL` は常に `kTurboCurlInvalidArgument`。初回マルチハンドル生成前は上書き・`(NULL, NULL)` による既定復帰を許容し（`kTurboCurlOk`）、**初回マルチハンドル生成成功で登録 API をプロセス寿命で不可逆ロックし以降は `kTurboCurlAlreadyInitialized` を返す**（初期化中・構成コールバック中からの再入も非デッドロックで同エラー；途中入れ替え非サポート）。初期化失敗時は未生成・未ロックのまま。登録設定自体はプロセス寿命で維持する。
- **共有接続・セッション管理（`TurboSessionManager`）**:
  - `curl_global_init(CURL_GLOBAL_ALL)` は初回マルチハンドル生成時（`AcquireMultiHandle`）にプロセス寿命で最大 1 回のみスレッドセーフに遅延実行する（失敗時は `TurboSessionManager` 単体または新規インスタンスで次回再試行可能；初回起動に失敗した同一 `TurboHttpExecutor` は停止扱い）。マルチスレッド環境での未定義動作およびホストアプリ／他コンポーネントとの競合を防ぐため、プラグイン破棄時に `curl_global_cleanup()` は呼び出さない。
  - DNS・TLS・HTTP/2 接続プールを競合なく共有するため、単一イベントループ専有のマルチハンドル（`CURLM*`）で HTTP/2 多重化（`CURLPIPE_MULTIPLEX`）を有効化する（マルチスレッド非安全な共有ハンドル方式は禁止）。`CURLM*` と接続プール本体は実行層シャットダウン完了後に `curl_multi_cleanup()` で解放し、再要求時に自動再生成する。

## 2. ライフサイクルと実行層（`FlutterTurboFetchPlugin` / `TurboHttpExecutor` / `CurlMultiTransport`）

- **GTK メインループ連携（`FlutterTurboFetchPlugin`）**: Pigeon GObject 経由で登録し、イベントループからの完了通知は GLib/GTK メインループ経由（ループ破棄時の解放保証付き）でメインスレッドへ返却する。破棄時は実行層のシャットダウン完了後に共有セッションを解放する。
- **単一イベントループ多重実行・構成順序（`TurboHttpExecutor` / `CurlMultiTransport`）**:
  - 単一バックグラウンドイベントループ上で非同期多重実行する（リクエスト毎のスレッド分離生成は禁止）。登録・キャンセル・シャットダウン時はスレッドセーフな状態更新後にイベントループを即時起床させ、シャットダウン時は全要求を回収してスレッド終了を待機する。
  - プリキャンセル済み要求は構成フックを呼び出さず即座に `cancel` を返す。通常要求は easy handle に対し **既定オプション（URL・HTTP/2・`CURLOPT_PIPEWAIT`・受信バッファ・`CURLOPT_MAXREDIRS`・`Accept-Encoding` 未指定時の透過圧縮解凍・TLS 検証有効・`Expect: 100-continue` 遅延抑止・空ボディ `POST` のハング防止を含むメソッド／ボディ／ヘッダ） → `TurboCurlRequestConfigurator` → プラグイン必須不変条件（`http`/`https` プロトコル＆リダイレクト制限、`CURLOPT_FOLLOWLOCATION`、`CURLOPT_NOSIGNAL`、明示指定時のみの `CURLOPT_CONNECTTIMEOUT_MS`、非推奨 `allow_bad_certificates == true` 時のみの証明書検証無効化、内部 `HEADER`/`WRITE`/`XFERINFO` コールバックおよび `CURLOPT_NOPROGRESS`）** の順で適用する。`TurboCurlRequestConfigurator` の `false` 返却または例外捕捉時は `curl_multi_add_handle` せず当該 easy handle を再利用プールへ戻さず即時 `curl_easy_cleanup` して `unknown` を返却する。
  - 接続確立（TLS ハンドシェイク完了含む）・送信進捗・応答開始でフェーズ遷移し、送信・受信は無通信アイドル時間でタイムアウト中断する（イベントループ待機時間はアクティブ要求の最短デッドラインに調整）。
  - リダイレクト追従時は中間応答のヘッダ・ボディを破棄して最終応答のみ採用する（リダイレクト中間応答や `HEAD` の `Content-Length` では上限超過の誤中断をしない）。

## 3. エラーマッピング（libcurl → 共通エラーコード）

| ネイティブエラー / 状態 | 共通エラーコード | 判定条件 |
| :--- | :--- | :--- |
| `maxResponseBytes` 上限超過 | `maxResponseBytesExceeded` | **最優先**: ヘッダまたはボディ受信中の上限超過による即時中断 |
| フェーズ別タイムアウト検知済み | `connectionTimeout` / `sendTimeout` / `receiveTimeout` | 進捗・経過時間監視による中断 |
| キャンセル状態 / `CURLE_ABORTED_BY_CALLBACK` | `cancel` | リクエストキャンセル（タイムアウト未設定時） |
| `CURLE_OPERATION_TIMEDOUT`（接続 / 送信 / 受信フェーズ） | `connectionTimeout` / `sendTimeout` / `receiveTimeout` | 発生フェーズに応じて分類 |
| `CURLE_PEER_FAILED_VERIFICATION` / `CURLE_SSL_*` | `badCertificate` | SSL/TLS 証明書検証・ハンドシェイク失敗 |
| `CURLE_COULDNT_RESOLVE_HOST` / `CURLE_COULDNT_CONNECT` / `CURLE_HTTP2` / `CURLE_HTTP2_STREAM` / `CURLE_UNSUPPORTED_PROTOCOL` / `CURLE_TOO_MANY_REDIRECTS` / `CURLE_URL_MALFORMAT` | `connectionError` | 接続不良・名前解決失敗・リダイレクト異常・不正 URL / ヘッダ |
| 構成フック失敗・その他未分類の `CURLcode` | `unknown` | `TurboCurlRequestConfigurator` の `false` 返却・例外捕捉、予期せぬ実行時エラー |
