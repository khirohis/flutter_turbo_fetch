# Windows ネイティブ層仕様（WinHTTP）

> 共通データモデル・3層責務分離・不変条件・共通エラーコードについては [`native-layer.md`](./native-layer.md) を参照。

---

## 1. Windows 固有の設計・実装仕様

- **Pigeon ブリッジ連携とライフサイクル（`FlutterTurboFetchPluginCApi`）**:
  - Pigeon 生成 C++ Client Wrapper（`windows/messages.g.h` / `messages.g.cpp`）を使用し、Windows C API 経由でプラグイン登録および破棄時シャットダウンを行う。
- **共有セッション・接続キャッシュ管理（`TurboSessionManager`）**:
  - OS 自動プロキシ（`WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY`）および HTTP/2（`WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL`）を有効化した単一の同期 `HINTERNET` セッションを共有する（同時接続数および HTTP/2 多重化は OS 標準制御に委ねる）。
  - 同一オリジン（`(host, port)`）への反復接続コストを抑えるため、`WinHttpConnect` ハンドルを有界キャッシュで再利用し、`Shutdown()` 時にキャッシュ済み接続およびセッションをすべて解放する。
- **OS スレッドプール実行とフェーズ・読み出し管理（`TurboHttpExecutor`）**:
  - 通信開始前の事前検証（メソッド・`http`/`https` URL・ヘッダ・WinHTTP のサイズ制約）を行い、OS スレッドプール上のワーカースレッドで同期 WinHTTP 通信を実行する。
  - キャンセル時は排他制御下でリクエストハンドルをクローズし、待機中の同期通信を即座に中断させる。
  - 実行フェーズ（接続・送信・受信）を追跡し、`ERROR_WINHTTP_TIMEOUT` 発生時のタイムアウト種別を分類する。
  - レスポンスボディの読み出しでは中間チャンクコピーを排除して結果バッファへ直接読み込み、`maxResponseBytes` を `Content-Length` と累積読み出し量の 2 段階で検証して超過時に即座に中断する。

---

## 2. エラーマッピング（WinHTTP → 共通エラーコード）

| ネイティブエラー / 状態 | 共通エラーコード | 判定条件・備考 |
| :--- | :--- | :--- |
| `maxResponseBytes` 上限超過 | `maxResponseBytesExceeded` | `Content-Length` または累積読み出し量が上限を超過 |
| キャンセル状態 / `ERROR_WINHTTP_OPERATION_CANCELLED` / `ERROR_INVALID_HANDLE` | `cancel` | リクエストキャンセルまたはシャットダウンに伴うハンドル中断 |
| `ERROR_WINHTTP_TIMEOUT`（接続フェーズ） | `connectionTimeout` | 接続・名前解決・TLS ハンドシェイク時のタイムアウト |
| `ERROR_WINHTTP_TIMEOUT`（送信フェーズ） | `sendTimeout` | リクエストボディ送信中のタイムアウト |
| `ERROR_WINHTTP_TIMEOUT`（受信フェーズ） | `receiveTimeout` | レスポンス待機・受信中のタイムアウト |
| `ERROR_WINHTTP_SECURE_FAILURE` / `ERROR_WINHTTP_CLIENT_AUTH_CERT_NEEDED` / `SEC_E_*` | `badCertificate` | 証明書検証・TLS 接続エラー |
| `ERROR_WINHTTP_NAME_NOT_RESOLVED` / `CANNOT_CONNECT` / `CONNECTION_ERROR` / `INVALID_URL` / `UNRECOGNIZED_SCHEME` / `REDIRECT_FAILED` | `connectionError` | ネットワーク接続不良・名前解決失敗・リダイレクト異常・不正 URL / ヘッダ |
| その他未分類のエラー | `unknown` | 予期せぬ実行時エラー |
