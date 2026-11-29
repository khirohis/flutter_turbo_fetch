# iOS / macOS（Darwin）ネイティブ層仕様（URLSession）

> 共通仕様・不変条件・共通エラーコードは [`native-layer.md`](native-layer.md) を参照。

## 1. Darwin 固有仕様

- **ライフサイクル（`FlutterTurboFetchPlugin`）**: `sharedDarwinSource: true` 単一ソースで iOS / macOS 差分を吸収する。完了コールバックのメインスレッドディスパッチはプラグイン生存に依存させず（デタッチ直前の脱落防止）、デタッチ時に Pigeon 登録解除とシャットダウンを実行する。
- **共有セッション管理（`TurboSessionManager`）**:
  - HTTP キャッシュ・暗黙 Cookie 永続化・認証情報ストレージを無効化した単一共有 `URLSession` を保持する（HTTP/2 多重化・メモリ内 TLS セッション・OS プロキシは OS 標準維持）。
  - 完了コールバックは有界並列実行とし、HTTP/2 バースト時の Head-of-Line Blocking を防止する。セッション再生成を跨ぐ衝突を避けるため、セッション世代を含めてタスク状態を一意管理する。
  - タスク単位デリゲートで、非追従リダイレクト・`allowBadCertificates` 時のサーバー信頼評価（有効な信頼情報取得時のみ許可）・送信進捗によるフェーズ遷移を制御する。
- **一括受信・タイマー・上限検証（`TurboHttpExecutor`）**:
  - ストリーミングデリゲートではなく一括完了型タスクを採用し、CFNetwork 層でチャンク結合を完結させる（受信途中のストリーミング中断は行わず、完了時に `HEAD` を除く予定サイズおよび実データ長の 2 段階で `maxResponseBytes` を検証する）。
  - フェーズ別タイマー（正値のみ有効、完了・キャンセル時即時解放）でタイムアウトを分類する。接続未確立かつ `connectTimeoutMs` 有効時は後段タイマーの誤発火を抑止し、OS 標準タイムアウト（60 秒）は指定最大値が 60 秒を超える場合のみ延長する。

## 2. エラーマッピング（NSURLError / フェーズタイムアウト → 共通エラーコード）

| ネイティブエラー / 状態 | 共通エラーコード | 判定条件 |
| :--- | :--- | :--- |
| フェーズ別タイマー発火済み | `connectionTimeout` / `sendTimeout` / `receiveTimeout` | エラー応答時に最優先（発火フェーズ別） |
| `NSURLErrorCancelled` | `cancel` | リクエストキャンセル |
| `NSURLErrorTimedOut` | `connectionTimeout` | 送受信 0 バイト・応答未受信かつ接続タイムアウト有効 |
| `NSURLErrorTimedOut` | `sendTimeout` | ボディ未送信完了かつ送信タイムアウト有効 |
| `NSURLErrorTimedOut` | `receiveTimeout` | 上記以外の OS タイマーによるタイムアウト |
| `NSURLErrorServerCertificate*` / `ClientCertificate*` / `SecureConnectionFailed` | `badCertificate` | 証明書検証・TLS 接続エラー |
| `NSURLErrorNotConnectedToInternet` / `CannotFindHost` / `CannotConnectToHost` / `NetworkConnectionLost` / `DNSLookupFailed` / `HTTPTooManyRedirects` / `ResourceUnavailable` / `RedirectToNonExistentLocation` / `InternationalRoamingOff` / `CallIsActive` / `DataNotAllowed` / `BadURL` / `UnsupportedURL` | `connectionError` | 接続不良・名前解決失敗・リダイレクト異常・不正パラメータ |
| 正常応答受領後の `maxResponseBytes` 超過 | `maxResponseBytesExceeded` | 完了時の 2 段階検証で上限超過 |
| その他未分類エラー | `unknown` | 予期せぬ実行時エラー |
