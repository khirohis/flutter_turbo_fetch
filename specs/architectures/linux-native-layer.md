# Linux ネイティブ層仕様（libcurl）

> 共通仕様・不変条件・共通テストケース表・タイマー意味論・共通エラー優先順位は [`native-layer.md`](native-layer.md) を参照。本仕様では Linux 固有の差分のみを定義する。

## 1. 構成フック公開 C API と共有セッション寿命

- **公開 C API（`include/flutter_turbo_fetch/flutter_turbo_fetch_plugin.h`）**:
  - 既存の `flutter_turbo_fetch_plugin_register_with_registrar` に加え、`<curl/curl.h>` ヘッダ非露出の単一 C API を提供する（libcurl は CMake `PUBLIC` 公開、`TurboCurlHandle` は `CURL*` と同一型の `void*` エイリアス、`CURLM*` は単一イベントループ専有不変条件保護のため非露出）。
  - `flutter_turbo_fetch_curl_set_request_configurator(TurboCurlRequestConfigurator, void*)`: 送信前 easy handle（`TurboCurlHandle`）と読み取り専用 `TurboCurlRequestInfo`（`struct_size`, `url`, `host`, `port`, `is_https`, `method`, `path_and_query`；コールバック呼び出し中のみ有効な null 終端 UTF-8 ビュー、`host` は IPv6 リテラル時ブラケット付き、`url` / `path_and_query` は `#fragment` 除去済み・パス空時は先頭 `"/"` 補完、`method` は大文字正規化済み）をインプレース構成する。
  - **公開ヘッダへ明記すべきホスト契約**:
    - `void* user_data` はプロセス寿命で有効に保持すること（初回初期化後は解除不可）。
    - 単一イベントループスレッド上で同期実行されるため、ブロッキング I/O や長時間待機を行わないこと（全並行リクエスト停止の原因）。複数インスタンス並行実行を想定しスレッドセーフ実装とし、ハンドル破棄・リセットおよび C++ 例外送出を禁止する。
    - easy handle はプールで `curl_easy_reset` のうえ再利用されるため、リクエストごとに必要な設定を行うこと（per-request teardown フック非提供）。プラグインがフック後に再強制するオプション境界（§2）を公開ヘッダに明記する。
  - **固有ステータス契約（`TurboCurlStatus`）**: `configurator == NULL && user_data != NULL` は常に `kTurboCurlInvalidArgument`。未生成時は `kTurboCurlOk`、初回マルチハンドル生成開始・ロック後は `kTurboCurlAlreadyInitialized` を返す。登録設定自体はプロセス寿命で維持する。
- **共有接続・セッション管理（`TurboSessionManager`）**:
  - `curl_global_init(CURL_GLOBAL_ALL)` は初回マルチハンドル生成時（`AcquireMultiHandle`）にプロセス寿命で最大 1 回のみスレッドセーフに遅延実行する（失敗時は再試行可能；初回起動に失敗した同一 `TurboHttpExecutor` は停止扱い）。マルチスレッド未定義動作およびホスト競合防止のため、破棄時に `curl_global_cleanup()` は呼び出さない。
  - 単一イベントループ専有の `CURLM*` で HTTP/2 多重化（`CURLPIPE_MULTIPLEX`）を有効化し、接続キャッシュを有界管理する（マルチスレッド非安全な共有ハンドル方式は禁止）。`CURLM*` は実行層シャットダウン完了後に `curl_multi_cleanup()` で解放し、再要求時に自動再生成する。

## 2. ライフサイクルと実行層固有仕様（`FlutterTurboFetchPlugin` / `TurboHttpExecutor` / `CurlMultiTransport`）

- **GTK メインループ連携と `FlValue` 安全性**:
  - Pigeon GObject 経由で登録し、完了通知は GLib/GTK メインループ経由（ループ破棄時の解放保証付き）でメインスレッドへ返却する。`FlValue` 構築前にレスポンスヘッダ・`statusMessage` の非 UTF-8・埋め込み NUL をサニタイズする。
- **単一イベントループ多重実行の固有安全性**:
  - 単一バックグラウンドイベントループ上で非同期多重実行する（リクエスト毎のスレッド分離生成は禁止）。イベントループスレッド（完了コールバック・構成フック）からの再入 `Shutdown()` で自スレッド `join`（`std::terminate()`）を起こさない。
  - イベントループスレッド起動失敗等の例外経路でも、内部状態ロールバックと GObject 参照（`response_handle`）解放を保証する。
- **構成順序・libcurl 固有のヘッダ／タイマー／リダイレクト処理**:
  - 空値リクエストヘッダは libcurl の削除解釈（`"Name: "`）を避け `"Name;"` 形式で送信する。
  - 通常要求は easy handle に対し **既定オプション（URL・HTTP/2・`CURLOPT_PIPEWAIT`・受信バッファ・`CURLOPT_MAXREDIRS`・`Accept-Encoding` 未指定時の透過圧縮解凍・TLS 検証有効・`Expect: 100-continue` 遅延抑止・空ボディ `POST` のハング防止を含むメソッド／ボディ／ヘッダ） → `TurboCurlRequestConfigurator` → プラグイン必須不変条件（`http`/`https` プロトコル＆リダイレクト制限、`CURLOPT_FOLLOWLOCATION`、`CURLOPT_NOSIGNAL`、`connect_timeout_ms` 指定時の `CURLOPT_CONNECTTIMEOUT_MS`［`<= 0` は `0L` 明示設定で既定 300s・フック値を無効化］、非推奨 `allow_bad_certificates == true` 時のみの証明書検証無効化、内部 `HEADER`/`WRITE`/`XFERINFO` コールバックおよび `CURLOPT_NOPROGRESS`）** の順で適用する。フック失敗・例外時は `curl_multi_add_handle` せず再利用プールへ戻さず即時 `curl_easy_cleanup` して `unknown` を返却する。
  - 接続タイムアウトの起点はリクエスト個別の登録時点で計測し、リダイレクト次ホップ遷移時はフェーズ・進捗カウンタをリセットする。なお `PUT` / `PATCH` / `DELETE` は `CURLOPT_CUSTOMREQUEST` を用いるため、303 リダイレクトでも libcurl 仕様上元メソッドが維持される。
  - libcurl の `HEADERFUNCTION` には中間応答・トレーラが連続流入するため、ヘッダ終端ステート管理によりトレーラを分離し、`Location` なし最終 `3xx` 確定時の第 1 段検証漏れを防ぐ。

## 3. エラーマッピング（libcurl → 共通エラーコード）

下表の上から順に経路非依存で評価する。

| ネイティブエラー / 状態 | 共通エラーコード | 判定条件 |
| :--- | :--- | :--- |
| `maxResponseBytes` 上限超過 | `maxResponseBytesExceeded` | **最優先**: ヘッダまたはボディ受信中の上限超過による即時中断 |
| フェーズ別タイムアウト検知済み | `connectionTimeout` / `sendTimeout` / `receiveTimeout` | 進捗・経過時間監視による中断 |
| キャンセル状態 / `CURLE_ABORTED_BY_CALLBACK`（キャンセル起因） | `cancel` | キャンセル / シャットダウン中断 / シャットダウン済み要求 |
| `CURLE_OPERATION_TIMEDOUT`（接続 / 送信 / 受信フェーズ） | `connectionTimeout` / `sendTimeout` / `receiveTimeout` | 発生フェーズに応じて分類 |
| `CURLE_PEER_FAILED_VERIFICATION` / `CURLE_SSL_*`（`PINNEDPUBKEYNOTMATCH`・`INVALIDCERTSTATUS`・`CLIENTCERT` 含む） | `badCertificate` | SSL/TLS 証明書検証・ピンニング不一致・OCSP・mTLS 失敗 |
| `CURLE_COULDNT_RESOLVE_HOST` / `CURLE_COULDNT_RESOLVE_PROXY` / `CURLE_COULDNT_CONNECT` / `CURLE_PROXY` / `CURLE_GOT_NOTHING` / `CURLE_RECV_ERROR` / `CURLE_SEND_ERROR` / `CURLE_PARTIAL_FILE` / `CURLE_WEIRD_SERVER_REPLY` / `CURLE_SEND_FAIL_REWIND` / `CURLE_INTERFACE_FAILED` / `CURLE_HTTP2` / `CURLE_HTTP2_STREAM` / `CURLE_UNSUPPORTED_PROTOCOL` / `CURLE_TOO_MANY_REDIRECTS` / `CURLE_URL_MALFORMAT` | `connectionError` | 接続不良・途中切断・プロキシ接続失敗・名前解決失敗・リダイレクト異常・事前検証失敗 |
| 構成フック失敗・コールバック例外・その他未分類の `CURLcode` | `unknown` | `TurboCurlRequestConfigurator` 失敗・例外捕捉、コールバック例外、予期せぬ実行時エラー |
