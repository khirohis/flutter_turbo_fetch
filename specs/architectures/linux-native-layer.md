# Linux ネイティブ層仕様（libcurl）

> 共通仕様・不変条件・共通エラーコードは [`native-layer.md`](native-layer.md) を参照。

## 1. Linux 固有仕様

- **GTK メインループ連携（`FlutterTurboFetchPlugin`）**: Pigeon GObject 経由で登録し、イベントループからの完了通知は GLib/GTK メインループ経由（ループ破棄時の解放保証付き）でメインスレッドへ返却する。破棄時は実行層のシャットダウン完了後に共有セッションを解放する。
- **共有接続・セッション管理（`TurboSessionManager`）**:
  - libcurl グローバル状態の初期化・解放をスレッドセーフに管理する。
  - DNS・TLS・HTTP/2 接続プールを競合なく共有するため、単一イベントループ専有のマルチハンドルで HTTP/2 多重化を有効化する（マルチスレッド非安全な共有ハンドル方式は禁止）。実行層シャットダウン後に解放し、再要求時に自動再生成する。
- **単一イベントループ多重実行（`TurboHttpExecutor`）**:
  - 単一バックグラウンドイベントループ上で非同期多重実行する（リクエスト毎のスレッド分離生成は禁止）。登録・キャンセル・シャットダウン時はスレッドセーフな状態更新後にイベントループを即時起床させ、シャットダウン時は全要求を回収してスレッド終了を待機する。
  - HTTP/2 多重化・シグナル非依存タイムアウト・透過的圧縮解凍（`Accept-Encoding` 未指定時）・`Expect: 100-continue` 遅延抑止・空ボディ `POST` のハング防止を適用する。
  - 接続確立（TLS ハンドシェイク完了含む）・送信進捗・応答開始でフェーズ遷移し、送信・受信は無通信アイドル時間でタイムアウト中断する（イベントループ待機時間はアクティブ要求の最短デッドラインに調整）。
  - リダイレクト追従時は中間応答のヘッダ・ボディを破棄して最終応答のみ採用する（リダイレクト中間応答や `HEAD` の `Content-Length` では上限超過の誤中断をしない）。

## 2. エラーマッピング（libcurl → 共通エラーコード）

| ネイティブエラー / 状態 | 共通エラーコード | 判定条件 |
| :--- | :--- | :--- |
| `maxResponseBytes` 上限超過 | `maxResponseBytesExceeded` | **最優先**: ヘッダまたはボディ受信中の上限超過による即時中断 |
| フェーズ別タイムアウト検知済み | `connectionTimeout` / `sendTimeout` / `receiveTimeout` | 進捗・経過時間監視による中断 |
| キャンセル状態 / `CURLE_ABORTED_BY_CALLBACK` | `cancel` | リクエストキャンセル（タイムアウト未設定時） |
| `CURLE_OPERATION_TIMEDOUT`（接続 / 送信 / 受信フェーズ） | `connectionTimeout` / `sendTimeout` / `receiveTimeout` | 発生フェーズに応じて分類 |
| `CURLE_PEER_FAILED_VERIFICATION` / `CURLE_SSL_*` | `badCertificate` | SSL/TLS 証明書検証・ハンドシェイク失敗 |
| `CURLE_COULDNT_RESOLVE_HOST` / `CURLE_COULDNT_CONNECT` / `CURLE_HTTP2` / `CURLE_HTTP2_STREAM` / `CURLE_UNSUPPORTED_PROTOCOL` / `CURLE_TOO_MANY_REDIRECTS` / `CURLE_URL_MALFORMAT` | `connectionError` | 接続不良・名前解決失敗・リダイレクト異常・不正 URL / ヘッダ |
| その他未分類の `CURLcode` | `unknown` | 予期せぬ実行時エラー |
