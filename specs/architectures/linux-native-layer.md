# Linux ネイティブ層仕様（libcurl）

> 共通仕様・不変条件・共通テストケース表・タイマー意味論・共通エラー優先順位は [`native-layer.md`](native-layer.md) を参照。本仕様では Linux 固有の差分のみを定義する。

## 1. 構成フック公開 C API と共有セッション寿命

- **公開 C API（`include/flutter_turbo_fetch/flutter_turbo_fetch_plugin.h`）**:
  - 既存の `flutter_turbo_fetch_plugin_register_with_registrar` に加え、`<curl/curl.h>` ヘッダ非露出の単一 C API を提供する（libcurl は CMake `PUBLIC` 公開、`TurboCurlHandle` は `CURL*` と同一型の `void*` エイリアス、`CURLM*` は単一イベントループ専有不変条件保護のため非露出）。
  - `flutter_turbo_fetch_curl_set_request_configurator(TurboCurlRequestConfigurator, void*)`: 送信前 easy handle（`TurboCurlHandle`）と読み取り専用 `TurboCurlRequestInfo`（`struct_size`［将来の構造体拡張に対する互換性確認用］, `url`, `host`, `port`［既定ポート `80`/`443` 補完済みの実効ポート］, `is_https`, `method`, `path_and_query`；コールバック呼び出し中のみ有効な null 終端 UTF-8 ビュー、`host` は IPv6 リテラル時ブラケット付き、`url` は `#fragment` 除去済み、`path_and_query` は `#fragment` 除去済みかつパス空時は先頭 `"/"` 補完、`method` は大文字正規化済み）をインプレース構成する。
  - **公開ヘッダへ明記すべきホスト契約**:
    - `void* user_data` はプロセス寿命で有効に保持すること（初回マルチハンドル初期化の開始前であれば、別値への上書きまたは `(NULL, NULL)` リセット後に旧 `user_data` を解放可能；初回初期化成功後は解除不可）。
    - 単一イベントループスレッド上で同期実行されるため、ブロッキング I/O や長時間待機を行わないこと（全並行リクエスト停止の原因）。複数インスタンス並行実行を想定しスレッドセーフ実装とし、`easy_handle` のコールバック外保持・破棄・リセットおよび C++ 例外送出を禁止する。
    - easy handle はプールで `curl_easy_reset` のうえ再利用されるため、リクエストごとに必要な設定を行うこと（per-request teardown フック非提供；`curl_easy_reset` は接続キャッシュや Cookie エンジン等のライブ状態を保持するため、ステートレス既定を変更する設定はホスト責務）。プラグインがフック後に再強制するオプション境界（§2）を公開ヘッダに明記する。
  - **固有ステータス契約（`TurboCurlStatus`）**: `configurator == NULL && user_data != NULL` は常に `kTurboCurlInvalidArgument`。未生成時は `kTurboCurlOk`、初回マルチハンドル生成中および生成成功後は `kTurboCurlAlreadyInitialized` を返す（初回生成が失敗した場合は未ロック状態へ戻り再登録可能）。登録設定自体はプロセス寿命で維持する。
- **共有接続・セッション管理（`TurboSessionManager`）**:
  - `curl_global_init(CURL_GLOBAL_ALL)` は初回マルチハンドル生成時（`AcquireMultiHandle`）にプロセス寿命で最大 1 回のみスレッドセーフに遅延実行する（`AcquireMultiHandle` は単一イベントループスレッド上で開始前キャンセル・シャットダウン未到達を確認した初回リクエストから逐次呼び出されるため、同一インスタンス内で複数スレッドの同時初期化競合や失敗共有は発生しない。生成失敗時は未ロックのまま後続リクエストから再試行可能とする）。マルチスレッド未定義動作およびホスト競合防止のため、破棄時に `curl_global_cleanup()` は呼び出さない。
  - 単一イベントループ専有の `CURLM*` で HTTP/2 多重化（`CURLPIPE_MULTIPLEX`）を有効化し、`CURLMOPT_MAXCONNECTS` により接続キャッシュを有界管理する（マルチスレッド非安全な共有ハンドル方式は禁止）。`CURLM*` は実行層シャットダウン完了後に `curl_multi_cleanup()` で解放し、再要求時に自動再生成する。

## 2. ライフサイクルと実行層固有仕様（`FlutterTurboFetchPlugin` / `TurboHttpExecutor` / `CurlMultiTransport`）

- **GTK メインループ連携と `FlValue` 安全性**:
  - Pigeon GObject 経由で登録し、完了通知は GLib/GTK メインループ経由（ループ破棄時の解放保証付き）でメインスレッドへ返却する。`on_execute_request` の `response_handle` は RAII で保護し、`on_execute_request` / `on_cancel_request` / `dispose` / `register_with_registrar` および公開 `extern "C"` 登録 API を含む全 GLib・C ABI 境界へ C++ 例外を流出させない（`method == nullptr` 等はフェイルクローズ、`FlutterTurboFetchPlugin` の注入 `executor == nullptr` 時もヌル参照せず安全に処理する）。
  - `FlValue` 構築前にレスポンスヘッダ（キー・値）・`statusMessage`（およびエラー文）の非 UTF-8・埋め込み NUL を `U+FFFD` へサニタイズする。
- **単一イベントループ多重実行の固有安全性**:
  - 単一バックグラウンドイベントループ上で非同期多重実行する（リクエスト毎のスレッド分離生成は禁止）。`curl_multi_poll` がエラーを返した場合もビジーループを避ける防御を行う。
  - 外部スレッドからの並行 `Shutdown()` は、全呼び出し側がイベントループ終了および保留／進行中リクエストの完了コールバック消化完了を待機してから復帰する（UAF 防止）。イベントループスレッド（完了コールバック・構成フック）からの再入 `Shutdown()` 判定はイベントループ稼働中（`!event_loop_exited_`）かつスレッド ID 一致で行い（ループ終了後の OS スレッド ID 再利用による誤判定を防止）、再入時は停止要求のみ立てて自スレッド `join`（`std::terminate()`）を回避し、`FlutterTurboFetchPlugin::Shutdown()` も再入中は `owned_session_manager_->Shutdown()`（`curl_multi_cleanup`）を先送りする（最終 `join`・解放は外部スレッドの `Shutdown()` または破棄時に完了させる前提）。
  - イベントループスレッド起動失敗（`std::thread` 例外）・キュー投入時の確保失敗・イベントループ内部（バッチ登録／コールバック等）の確保失敗を含む例外経路でも、`event_loop_started_`・保留キュー・アクティブ登録をロールバック／回収して `std::terminate()` を回避し、ロック外で `unknown` を 1 回返却して GObject 参照（`response_handle`）を解放する。
- **構成順序・libcurl 固有のヘッダ／タイマー／リダイレクト処理**:
  - 空値および空白（SP/HTAB）のみのリクエストヘッダは libcurl の削除解釈（`"Name: "`）を避け `"Name;"` 形式で送信する。
  - 通常要求は easy handle に対し **既定オプション（`#fragment` 除去済み URL・HTTP/2・`CURLOPT_PIPEWAIT`・受信バッファ・`CURLOPT_MAXREDIRS`・`Accept-Encoding` 未指定時の透過圧縮解凍・TLS 検証有効・`Expect: 100-continue` 遅延抑止・空ボディ `POST` のハング防止を含む大文字正規化メソッド／ボディ／ヘッダ） → `TurboCurlRequestConfigurator` → プラグイン必須不変条件（`http`/`https` プロトコル＆リダイレクト制限、`CURLOPT_FOLLOWLOCATION`、`CURLOPT_NOSIGNAL`、`connect_timeout_ms` 指定時のみの `CURLOPT_CONNECTTIMEOUT_MS` 上書き［未指定（`null`）は上書きせず libcurl 既定 300s またはフック設定を継承、正値は内部オーバーフロー安全な `INT_MAX` ms 上限へクランプ、`<= 0` はアプリ側接続タイマーを無効化しつつ `0L` 明示設定でフック値をリセットするが libcurl 仕様上組み込み既定 300s 上限は残る］、非推奨 `allow_bad_certificates == true` 時のみの証明書検証無効化、内部 `HEADER`/`WRITE`/`XFERINFO` コールバックおよび `CURLOPT_NOPROGRESS`）** の順で適用する。フック失敗・例外時は `curl_multi_add_handle` せず再利用プールへ戻さず即時 `curl_easy_cleanup` して `unknown` を返却する。
  - 接続タイムアウトの起点はリクエスト個別に `TurboCurlRequestConfigurator` 完了後・`curl_multi_add_handle` 直前で計測し（バッチ共通時刻による食いつぶし防止）、リダイレクト次ホップ遷移時（`CURLINFO_REDIRECT_COUNT` 増加検知時）はフェーズ・時刻起点・進捗カウンタおよび `PRETRANSFER_TIME_T` / `CURLINFO_REQUEST_SIZE` ベースラインを更新する。Keep-Alive や HTTP/2 接続再利用で次ホップの `PRETRANSFER_TIME_T` が既に完了済みまたは `0` の場合でも、`CURLINFO_REQUEST_SIZE` の増加により接続完了を確実に検知して `kSendingBody` / `kReceiving` へ遷移しタイマーを武装する。`1xx`（`100 Continue` 等）受信時は `kSendingBody` フェーズを維持しつつ送信アイドル起点を更新する。なお `PUT` / `PATCH` / `DELETE` は `CURLOPT_CUSTOMREQUEST` を用いるため、303 リダイレクトでも libcurl 仕様上元メソッドが維持される。
  - libcurl の `HEADERFUNCTION` には中間応答・トレーラが連続流入するため、応答ステータス行は厳密な HTTP バージョン部（`HTTP/<major>[.<minor>]`＋単一 SP＋3 桁コード `100..599`）のみを受理し、ヘッダ終端（空行）ステート管理によりトレーラを分離する。ヘッダ終端時点で第 1 段 `maxResponseBytes` 検証（除外対象: `HEAD` / `1xx` / `204` / `304` / リダイレクト中間応答 / `401` / `407`、重複不一致・不正 `Content-Length` は第 2 段フォールバック）を一括評価することで、`Location` なし最終 `3xx` の検証漏れとトレーラによる誤検知を防ぐ。なお `401` / `407` は既定構成（最終応答）における OOM 防御を優先して第 2 段（実ボディ）を通常通り計上するため、構成フックで自動認証再試行を有効化した際に `401` / `407` 中間応答の実ボディが上限を超過した場合は中断される。事前確保上限は単一受信バッファ相当の小上限以下に抑制する。なお透過圧縮解凍後も応答に元の `Content-Encoding` / `Content-Length` ヘッダが残存する場合がある。

## 3. エラーマッピング（libcurl → 共通エラーコード）

下表の上から順に経路非依存で評価する。

| ネイティブエラー / 状態 | 共通エラーコード | 判定条件 |
| :--- | :--- | :--- |
| `maxResponseBytes` 上限超過 | `maxResponseBytesExceeded` | **最優先**: ヘッダまたはボディ受信中の上限超過による即時中断（上限値と観測値をメッセージに明記） |
| フェーズ別タイムアウト検知済み | `connectionTimeout` / `sendTimeout` / `receiveTimeout` | 進捗・経過時間監視による中断（キャンセル確定後は新規発火させない） |
| キャンセル状態 / `CURLE_ABORTED_BY_CALLBACK`（キャンセル起因） | `cancel` | キャンセル / シャットダウン中断 / シャットダウン済み要求（コールバック例外起因の中断は `unknown`） |
| `CURLE_OPERATION_TIMEDOUT`（接続 / 送信 / 受信フェーズ） | `connectionTimeout` / `sendTimeout` / `receiveTimeout` | 発生フェーズに応じて分類 |
| `CURLE_PEER_FAILED_VERIFICATION` / `CURLE_SSL_*`（`PINNEDPUBKEYNOTMATCH`・`INVALIDCERTSTATUS`、および libcurl 7.77+ の `CLIENTCERT` 含む） | `badCertificate` | SSL/TLS 証明書検証・ピンニング不一致・OCSP・mTLS 失敗 |
| `CURLE_COULDNT_RESOLVE_HOST` / `CURLE_COULDNT_RESOLVE_PROXY` / `CURLE_COULDNT_CONNECT` / `CURLE_PROXY`（libcurl 7.73+） / `CURLE_QUIC_CONNECT_ERROR`（libcurl 7.69+） / `CURLE_GOT_NOTHING` / `CURLE_RECV_ERROR` / `CURLE_SEND_ERROR` / `CURLE_PARTIAL_FILE` / `CURLE_WEIRD_SERVER_REPLY` / `CURLE_BAD_CONTENT_ENCODING` / `CURLE_SEND_FAIL_REWIND` / `CURLE_INTERFACE_FAILED` / `CURLE_HTTP2` / `CURLE_HTTP2_STREAM` / `CURLE_UNSUPPORTED_PROTOCOL` / `CURLE_TOO_MANY_REDIRECTS` / `CURLE_URL_MALFORMAT` | `connectionError` | 接続不良・途中切断・プロキシ接続失敗・名前解決失敗・透過解凍／プロトコル異常・リダイレクト異常・事前検証失敗 |
| 構成フック失敗・コールバック例外・マルチハンドル初期化／スレッド起動失敗・その他未分類の `CURLcode` | `unknown` | `TurboCurlRequestConfigurator` 失敗・例外捕捉、コールバック例外（`XferInfoCallback` 含む）、予期せぬ実行時エラー |
