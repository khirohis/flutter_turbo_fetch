# iOS / macOS（Darwin）ネイティブ層仕様（URLSession）

> 共通仕様・不変条件・共通テストケース表・タイマー意味論・共通エラー優先順位は [`native-layer.md`](native-layer.md) を参照。本仕様では Darwin 固有の差分のみを定義する。

> [!NOTE]
> **共通契約の適用状況（作業残件）**: 現行 Darwin 実装は [`native-layer.md`](native-layer.md) の共通契約硬化分（§1 NUL サニタイズ・ロケール非依存 `statusMessage`、§2.2 不可逆シャットダウン・重複 `requestId`・並行 `Shutdown()` 完了待機、§2.3 厳密事前検証・`GET`/`HEAD` 非空ボディ・`userinfo` 拒否・`#fragment` 除去、§2.4 `1xx`/`204`/`304` 除外、§2.5 ロック外構成フック・single-flight、§3 共通テストケース、§4 フェーズタイマー、§5 エラー分類・優先順位）が未適用であり、適用完了まで現行コードと本仕様の間には過渡的差分が存在する。適用完了後に本注記を削除する。

## 1. ファクトリ公開 API と共有セッション寿命

- **ファクトリ公開 API（`FlutterTurboFetchPlugin.setSessionFactory` / `TurboURLSessionFactory` / `TurboSessionFactoryError`）**:
  - Swift 専用の静的 API `FlutterTurboFetchPlugin.setSessionFactory(_ factory: TurboURLSessionFactory?) throws` を提供する。ロック後・生成中再入時のエラー型は **`TurboSessionFactoryError.alreadyInitialized`** とする。
  - `TurboURLSessionFactory` は既定実装エクステンションを持つプロトコルとし、以下 2 メソッドのみを公開する（`URLSession` 本体・`TurboSessionTaskDelegate`・リダイレクトスキーム制限・`delegateQueue` は置換不可）：
    - `configure(_ configuration: URLSessionConfiguration) throws`: 既定設定済み `ephemeral` 構成をインプレースで渡す（`.background` 差し替えによるクラッシュを構造的に防止）。生成ロック外で呼び出して再入デッドロック（`shutdown()` 再入含む）を防止し、キャッシュ・Cookie・プロキシ・TLS 等の構成変更自体はホスト責務とする。ホストが組み込んだ独自 `URLProtocol`（`URLSession` 内部スレッド）からプラグインのデタッチ／`shutdown()` を同期呼び出しすることは非サポート（完了待機による自己デッドロック回避はホスト責務）。
    - `handleAuthenticationChallenge(_ challenge: URLAuthenticationChallenge, for task: URLSessionTask, completionHandler: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void)`: 認証チャレンジを委譲する（既定 `.performDefaultHandling`）。有界並列バックグラウンドキューから呼ばれるためスレッドセーフ実装前提とし、**全経路で `completionHandler` を 1 回のみ必ず呼び出す契約**とする（未呼出はタスクハング、二重呼出は `URLSession` 契約違反）。本コールバック内からの同期デタッチ／`shutdown()` 呼び出しも非サポート（ホスト責務）。
- **共有セッション管理（`TurboSessionManager`）**:
  - `ephemeral` 構成（キャッシュ・Cookie［`httpShouldSetCookies = false`, `httpCookieStorage = nil`］・認証ストア無効、OS プロキシ・メモリ内 TLS 維持）の単一共有 `URLSession` を初回リクエスト時に遅延生成し、**プロセス寿命の単一インスタンスとして共有保持**する（Engine デタッチ時に `invalidateAndCancel()` せず、他 Engine に影響を与えない）。
  - 完了コールバックは有界並列実行とし、HTTP/2 バースト時の Head-of-Line Blocking を防止する。
  - `TurboSessionTaskDelegate` で非追従リダイレクト・スキーム制限・認証チャレンジ・送信進捗フェーズ遷移を担う。キャンセル済み・登録解除済みタスクへ遅延到達した認証チャレンジにはファクトリを呼び出さず `.cancelAuthenticationChallenge` 等で終了する。過渡期の非推奨 `allowBadCertificates == true` かつ `NSURLAuthenticationMethodServerTrust`（有効な `serverTrust` 取得時）のみ `.useCredential` を優先し、それ以外は登録ファクトリへ委譲する。

## 2. ライフサイクルと実行層固有制約（`FlutterTurboFetchPlugin` / `TurboHttpExecutor`）

- **ライフサイクル**: `sharedDarwinSource: true` 単一ソースで iOS / macOS 差分を吸収する。完了コールバックのメインスレッドディスパッチはプラグイン生存に依存させない（デタッチ直前の脱落防止）。
- **一括完了型タスクによる事後検証**: ストリーミングデリゲートではなく一括完了型タスクを採用し、CFNetwork 層でチャンク結合を完結させた後、完了時に 2 段階で `maxResponseBytes` を検証する（受信途中のメモリ上限防御が必要な場合はサーバー側制限または標準ストリーミングアダプタを併用する）。
- **タイマー・CFNetwork 固有制約**:
  - 独自フェーズタイマー（正値のみ有効、完了・キャンセル時即時解放）と OS 標準タイムアウト（60 秒、無制限化不可・指定最大値が 60 秒超の場合のみ延長）を併用する。
  - `URLSessionTask.countOfBytesSent` はリクエストボディのみを数える Apple 仕様上、ボディなしリクエストの応答待ち（TTFB）と接続待ちの厳密分離には CFNetwork 制約がある。
  - `HTTPURLResponse.allHeaderFields` は同名複数ヘッダ（複数 `Set-Cookie` 等）を単一カンマ結合文字列へ畳み込んで返すため、OS 制約としてそのまま扱う。

## 3. エラーマッピング（NSURLError / フェーズタイムアウト → 共通エラーコード）

下表の上から順に評価する（一括完了型タスクのため、`maxResponseBytesExceeded` はエラーなしの正常応答受領後にのみ検証される）。

| ネイティブエラー / 状態 | 共通エラーコード | 判定条件 |
| :--- | :--- | :--- |
| エラーなしの正常応答受領後（未キャンセル時）の `maxResponseBytes` 超過 | `maxResponseBytesExceeded` | **最優先（未キャンセル正常受領後）**: 完了時の 2 段階検証で上限超過 |
| フェーズ別タイマー発火済み | `connectionTimeout` / `sendTimeout` / `receiveTimeout` | エラー応答時に最優先（発火フェーズ別） |
| `NSURLErrorCancelled` / シャットダウン済み要求 | `cancel` | キャンセル / デタッチ一括キャンセル / シャットダウン済み要求 |
| `NSURLErrorTimedOut` | `connectionTimeout` | 送受信 0 バイト・応答未受信かつ接続タイムアウト有効 |
| `NSURLErrorTimedOut` | `sendTimeout` | ボディ未送信完了かつ送信タイムアウト有効 |
| `NSURLErrorTimedOut` | `receiveTimeout` | 上記以外の OS タイマーによるタイムアウト |
| `NSURLErrorServerCertificate*` / `ClientCertificate*` / `SecureConnectionFailed` | `badCertificate` | 証明書検証・TLS 接続エラー |
| `NSURLErrorNotConnectedToInternet` / `CannotFindHost` / `CannotConnectToHost` / `NetworkConnectionLost` / `DNSLookupFailed` / `HTTPTooManyRedirects` / `ResourceUnavailable` / `RedirectToNonExistentLocation` / `InternationalRoamingOff` / `CallIsActive` / `DataNotAllowed` / `BadURL` / `UnsupportedURL` / `BadServerResponse` / `ZeroByteResource` / `CannotDecodeRawData` / `CannotDecodeContentData` / `CannotParseResponse` / `AppTransportSecurityRequiresSecureConnection` / `RequestBodyStreamExhausted` | `connectionError` | 接続不良・名前解決失敗・リダイレクト異常・ATS 遮断・応答破損・事前検証失敗 |
| セッション生成失敗・その他未分類エラー | `unknown` | ファクトリ例外・予期せぬ実行時エラー |
