# iOS / macOS（Darwin）ネイティブ層仕様（URLSession）

> 共通仕様・不変条件・共通エラーコードは [`native-layer.md`](native-layer.md) を参照。

## 1. ファクトリ公開 API と共有セッション寿命

- **ファクトリ公開 API（`FlutterTurboFetchPlugin.setSessionFactory` / `TurboURLSessionFactory` / `TurboSessionFactoryError`）**:
  - Swift 専用の静的 API `FlutterTurboFetchPlugin.setSessionFactory(_ factory: TurboURLSessionFactory?) throws` を提供する。
  - `TurboURLSessionFactory` は既定実装エクステンションを持つプロトコルとし、以下 2 メソッドのみを公開する（`URLSession` 本体・`TurboSessionTaskDelegate`・リダイレクト制御・`delegateQueue` は置換不可）：
    - `configure(_ configuration: URLSessionConfiguration) throws`: 既定設定済み `ephemeral` 構成をインプレースで渡す（`.background` 構成への差し替えによる一括受信クラッシュを構造的に防止）。
    - `handleAuthenticationChallenge(_ challenge: URLAuthenticationChallenge, for task: URLSessionTask, completionHandler: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void)`: 認証チャレンジを委譲する（既定は `.performDefaultHandling`）。有界並列バックグラウンドキューから呼ばれるためスレッドセーフ実装前提とし、**全経路で `completionHandler` を 1 回のみ必ず呼び出す契約**とする（未呼出はタスクハング、二重呼出は `URLSession` 契約違反。フェーズタイマー有効時はタイマー発火でタスク自体はタイムアウト中断されるが、未完了チャレンジ滞留防止のため呼出責務は不変）。
  - 未生成時は `nil`（既定復帰）を含む上書きを許容し、**一度生成・保持された後の再呼び出しはフェイルオープン防止のため `TurboSessionFactoryError.alreadyInitialized` をスローする**（`configure(_:)` 例外による生成失敗時は未生成のまま維持し、途中入れ替えは非サポート）。
- **共有セッション管理（`TurboSessionManager`）**:
  - HTTP キャッシュ・暗黙 Cookie 永続化・認証情報ストレージを無効化した `ephemeral` 構成の単一共有 `URLSession`（HTTP/2 多重化・メモリ内 TLS セッション・OS プロキシは OS 標準維持）を初回リクエスト時に遅延生成し、**プロセス寿命の単一インスタンスとして共有保持**する。Engine デタッチ時に `invalidateAndCancel()` せず、`activeGeneration` は設けない。
  - 完了コールバックは有界並列実行とし、HTTP/2 バースト時の Head-of-Line Blocking を防止する。
  - タスク単位デリゲート（`TurboSessionTaskDelegate`）で、非追従リダイレクト・リダイレクト先スキーム制限（`http` / `https` のみ）・認証チャレンジ制御・送信進捗によるフェーズ遷移を担う。認証チャレンジは、過渡期の非推奨 `allowBadCertificates == true` かつ `NSURLAuthenticationMethodServerTrust`（有効な `serverTrust` 取得時）のみ `.useCredential` を優先し、それ以外は登録ファクトリの `handleAuthenticationChallenge` へ委譲する。

## 2. ライフサイクルと実行層（`FlutterTurboFetchPlugin` / `TurboHttpExecutor`）

- **ライフサイクル（`FlutterTurboFetchPlugin`）**: `sharedDarwinSource: true` 単一ソースで iOS / macOS 差分を吸収する。完了コールバックのメインスレッドディスパッチはプラグイン生存に依存させず（デタッチ直前の脱落防止）、デタッチ時に Pigeon 登録解除とシャットダウンを実行する。
- **デタッチ時の進行中タスク管理（`TurboHttpExecutor`）**: `shutdown()` ではその Engine（`TurboHttpExecutor` インスタンス）が追跡中の進行中タスク（`activeTasks`）のみを個別キャンセル・デリゲート登録解除し、共有 `URLSession` 本体や他 Engine の進行中タスクには影響を与えない（シャットダウンと並行した `execute()` でも 1 回限り完了・リークゼロを維持する）。
- **一括受信・タイマー・上限検証（`TurboHttpExecutor`）**:
  - ストリーミングデリゲートではなく一括完了型タスクを採用し、CFNetwork 層でチャンク結合を完結させる（受信途中のストリーミング中断は行わず、完了時に `HEAD` を除く予定サイズおよび透過解凍後の実データ長の 2 段階で `maxResponseBytes` を検証する。巨大・未信頼ペイロードに対する受信途中でのメモリ上限防御が必要な場合は、サーバー側制限または標準ストリーミングアダプタを併用する）。
  - フェーズ別タイマー（正値のみ有効、完了・キャンセル時即時解放）でタイムアウトを分類する。接続未確立かつ `connectTimeoutMs` 有効時は後段タイマーの誤発火を抑止し、OS 標準タイムアウト（60 秒）は指定最大値が 60 秒を超える場合のみ延長する。
  - `configure(_:)` が例外をスローしてセッション生成に失敗した場合は、タスクをアクティブ登録せず即座に `unknown` エラーを返却する。

## 3. エラーマッピング（NSURLError / フェーズタイムアウト → 共通エラーコード）

エラー応答時は下表の上から順に評価する（一括完了型タスクのため、`maxResponseBytesExceeded` はエラーなしの正常応答受領後にのみ検証され、エラー経路とは競合しない）。

| ネイティブエラー / 状態 | 共通エラーコード | 判定条件 |
| :--- | :--- | :--- |
| フェーズ別タイマー発火済み | `connectionTimeout` / `sendTimeout` / `receiveTimeout` | エラー応答時に最優先（発火フェーズ別） |
| `NSURLErrorCancelled` | `cancel` | リクエストキャンセル / Engine デタッチ時の一括キャンセル |
| `NSURLErrorTimedOut` | `connectionTimeout` | 送受信 0 バイト・応答未受信かつ接続タイムアウト有効 |
| `NSURLErrorTimedOut` | `sendTimeout` | ボディ未送信完了かつ送信タイムアウト有効 |
| `NSURLErrorTimedOut` | `receiveTimeout` | 上記以外の OS タイマーによるタイムアウト |
| `NSURLErrorServerCertificate*` / `ClientCertificate*` / `SecureConnectionFailed` | `badCertificate` | 証明書検証・TLS 接続エラー |
| `NSURLErrorNotConnectedToInternet` / `CannotFindHost` / `CannotConnectToHost` / `NetworkConnectionLost` / `DNSLookupFailed` / `HTTPTooManyRedirects` / `ResourceUnavailable` / `RedirectToNonExistentLocation` / `InternationalRoamingOff` / `CallIsActive` / `DataNotAllowed` / `BadURL` / `UnsupportedURL` | `connectionError` | 接続不良・名前解決失敗・リダイレクト異常・不正パラメータ |
| 正常応答受領後の `maxResponseBytes` 超過 | `maxResponseBytesExceeded` | 完了時の 2 段階検証で上限超過 |
| セッション生成失敗・その他未分類エラー | `unknown` | ファクトリ例外・予期せぬ実行時エラー |
