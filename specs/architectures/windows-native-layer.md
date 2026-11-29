# Windows ネイティブ層仕様（WinHTTP）

> 共通仕様・不変条件・共通エラーコードは [`native-layer.md`](native-layer.md) を参照。

## 1. Windows 固有仕様

- **ブリッジ連携（`FlutterTurboFetchPluginCApi`）**: Windows C API 経由で Pigeon Host API の登録および破棄時シャットダウンを行う。
- **共有セッション・接続キャッシュ（`TurboSessionManager`）**: OS 自動プロキシと HTTP/2 を有効化した単一の同期 WinHTTP セッションを共有し（多重化・接続数は OS 標準制御）、同一オリジン（ホスト・ポート）への接続ハンドルを有界キャッシュで再利用する（シャットダウン時に全解放）。
- **同期実行と直接読み出し（`TurboHttpExecutor`）**:
  - WinHTTP 固有のサイズ上限を含む事前検証後、OS スレッドプール上で同期通信を実行する。
  - キャンセル時は排他制御下でリクエストハンドルをクローズし、待機中の同期通信を即座に中断する。
  - 接続・送信・受信フェーズを追跡してタイムアウトを分類し、レスポンスボディは中間チャンクコピーを排除して結果バッファへ直接読み込む。

## 2. エラーマッピング（WinHTTP → 共通エラーコード）

| ネイティブエラー / 状態 | 共通エラーコード | 判定条件 |
| :--- | :--- | :--- |
| `maxResponseBytes` 上限超過 | `maxResponseBytesExceeded` | `Content-Length` または累積読み出し量が上限超過 |
| キャンセル状態 / `ERROR_WINHTTP_OPERATION_CANCELLED` / `ERROR_INVALID_HANDLE` | `cancel` | キャンセルまたはシャットダウンに伴うハンドル中断 |
| `ERROR_WINHTTP_TIMEOUT`（接続 / 送信 / 受信フェーズ） | `connectionTimeout` / `sendTimeout` / `receiveTimeout` | 発生フェーズに応じて分類 |
| `ERROR_WINHTTP_SECURE_FAILURE` / `ERROR_WINHTTP_CLIENT_AUTH_CERT_NEEDED` / `SEC_E_*` | `badCertificate` | 証明書検証・TLS 接続エラー |
| `ERROR_WINHTTP_NAME_NOT_RESOLVED` / `CANNOT_CONNECT` / `CONNECTION_ERROR` / `INVALID_URL` / `UNRECOGNIZED_SCHEME` / `REDIRECT_FAILED` | `connectionError` | 接続不良・名前解決失敗・リダイレクト異常・不正 URL / ヘッダ |
| その他未分類エラー | `unknown` | 予期せぬ実行時エラー |
