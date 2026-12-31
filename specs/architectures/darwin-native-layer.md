# iOS / macOS（Darwin）ネイティブ層仕様（URLSession）

> 共通仕様・不変条件・共通テストケース表・タイマー意味論・共通エラー優先順位は [`native-layer.md`](native-layer.md) を参照。本仕様では Darwin 固有の差分のみを定義する。

> [!NOTE]
> **共通契約の適用状況（作業残件）**: 現行 Darwin 実装は [`native-layer.md`](native-layer.md) の共通契約硬化分（§1 NUL サニタイズ・ロケール非依存 `statusMessage`、§2.2 不可逆シャットダウン・重複 `requestId`・並行 `Shutdown()` 完了待機、§2.3 厳密事前検証・`GET`/`HEAD` 非空ボディ・`userinfo` 拒否・`#fragment` 除去、§2.4 `1xx`/`204`/`304` 除外、§2.5 ロック外構成フック・single-flight、§3 共通テストケース、§4 フェーズタイマー、§5 エラー分類・優先順位）が未適用であり、適用完了まで現行コードと本仕様の間には過渡的差分が存在する。適用完了後に本注記を削除する。

## 1. ファクトリ公開 API と共有セッション寿命

- **ファクトリ公開 API（`FlutterTurboFetchPlugin.setSessionFactory` / `TurboURLSessionFactory` / `TurboSessionFactoryError`）**:
  - Swift 専用の静的 API `FlutterTurboFetchPlugin.setSessionFactory(_ factory: TurboURLSessionFactory?) throws` を提供する。ロック後・生成中再入時のエラー型は **`TurboSessionFactoryError.alreadyInitialized`** とする。
  - `TurboURLSessionFactory` は既定実装エクステンションを持つプロトコルとし、以下 2 メソッドのみを公開する（`URLSession` 本体・`TurboSessionTaskDelegate`・リダイレクトスキーム制限・`delegateQueue` は置換不可）：
    - `configure(_ configuration: URLSessionConfiguration) throws`: 既定設定済み `ephemeral` 構成をインプレースで渡す（`.background` 差し替えによるクラッシュを構造的に防止）。初回リクエストの呼び出し元スレッド（通常メインスレッド）上で生成ロック外から呼び出し、キャッシュ・Cookie・プロキシ・TLS 等の構成変更自体はホスト責務とする。ホスト組み込み `URLProtocol`（`URLSession` 内部スレッド）からの同期デタッチ／`shutdown()` は非サポート（ホスト責務）。
    - `handleAuthenticationChallenge(_ challenge: URLAuthenticationChallenge, for task: URLSessionTask, completionHandler: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void)`: 認証チャレンジを委譲する（既定 `.performDefaultHandling`）。有界並列バックグラウンドキューから呼ばれるためスレッドセーフ実装前提とし、**全経路で `completionHandler` を 1 回のみ必ず呼び出す契約**とする（未呼出はハング、二重呼出は `URLSession` 契約違反）。本コールバック内からの同期デタッチ／`shutdown()` も非サポート（ホスト責務）。
- **共有セッション管理（`TurboSessionManager`）**:
  - `ephemeral` 構成（キャッシュ・Cookie［`httpShouldSetCookies = false`, `httpCookieStorage = nil`］・認証ストア無効、OS プロキシ・メモリ内 TLS 維持）の単一共有 `URLSession` を初回リクエスト時に遅延生成し、**プロセス寿命の単一インスタンスとして共有保持**する（Engine デタッチ時に `invalidateAndCancel()` せず、他 Engine に影響を与えない）。
  - **single-flight 初期化と再入安全性**: 初回生成へ同時到達した並行リクエストは single-flight で直列化する。失敗時（`configure(_:)` 例外等）は同一試行の待機者へ同一失敗を共有返却したうえで未ロック状態へ戻し、再登録および後続の新規リクエストからの再試行を可能とする。生成中（`configure(_:)` 実行中含む）の再入 `setSessionFactory(_:)` はデッドロックせず `TurboSessionFactoryError.alreadyInitialized`、同一スレッドからの再入セッション取得（`acquireSession()`）は公開エラー型を増やさず内部エラーで非デッドロック失敗させ、リクエスト側へ `unknown` を返却する。
  - 完了コールバックは有界並列実行とし、HTTP/2 バースト時の Head-of-Line Blocking を防止する。
  - `TurboSessionTaskDelegate` でリダイレクト制御・スキーム制限・認証チャレンジ・送信進捗フェーズ遷移を担う。**未登録・キャンセル済み・登録解除済みタスク**へ到達した認証チャレンジには非推奨 `allowBadCertificates`・登録ファクトリのいずれも適用せず `.cancelAuthenticationChallenge` で即終了する。有効タスクでは過渡期の非推奨 `allowBadCertificates == true` かつ `NSURLAuthenticationMethodServerTrust`（有効な `serverTrust` 取得時）のみ `.useCredential` を優先し、それ以外は登録ファクトリへ委譲する。

## 2. ライフサイクルと実行層固有仕様（`FlutterTurboFetchPlugin` / `TurboHttpExecutor` / `TurboTaskContext`）

- **ライフサイクル・シャットダウン完了待機・重複 `requestId`**:
  - `sharedDarwinSource: true` 単一ソースで iOS / macOS 差分を吸収する。完了コールバックのメインスレッドディスパッチはプラグイン生存に依存させない（デタッチ直前の脱落防止）。
  - `TurboHttpExecutor` は不可逆ステートマシン（`Active → ShuttingDown → Shutdown`）とし、外部スレッドからの並行 `shutdown()` は進行中リクエストの完了（完了コールバック実行終了含む）を待機してから復帰する。完了コールバック（`onResult`）または `configure(_:)` からの直接再入 `shutdown()` 時に限り、スレッド識別により自スレッド待機をスキップし停止要求・全キャンセルのみ行って復帰する（デッドロック回避）。
  - 開始前評価順および重複 `requestId` 管理は [`native-layer.md`](native-layer.md) §2.2・§2.3 に従う。
- **事前検証・事後 2 段階検証・サニタイズ・`statusMessage`**:
  - `URLComponents` 依存の抜け穴（前後空白メソッド・非 ASCII ホスト・代替 IPv4・`userinfo`・非 ASCII ヘッダ値・`GET`/`HEAD` 非空ボディ黙殺等）を排し、[`native-layer.md`](native-layer.md) §2.3 準拠の厳密事前検証を行う。
  - 一括完了型タスク（`URLSessionDataDelegate` 非採用）により CFNetwork 層でチャンク結合を完結させた後、完了時に 2 段階で `maxResponseBytes` を検証する（受信途中のメモリ上限防御が必要な場合はサーバー側制限または標準ストリーミングアダプタを併用）。第 1 段は `HTTPURLResponse.allHeaderFields` から大小無視で取得した `Content-Length` を厳密 ASCII 十進数パースし（重複不一致・カンマ区切り［CFNetwork 結合値 `"10, 10"` 含む］・負値・非数値・オーバーフローは第 1 段スキップ→第 2 段実データ量強制）、除外対象は `HEAD` / `1xx` / `204` / `304` / `401` / `407` とする（最終応答の `401`/`407` 実ボディは第 2 段で上限防御；透過展開後も元ヘッダが残存する場合は宣言値で第 1 段判定）。
  - チャネル返却前にレスポンスヘッダキー・値および `statusMessage` の埋め込み NUL・孤立 UTF-16 サロゲートを `U+FFFD` へサニタイズする。`statusMessage` は英語固定テーブル（未知コードは `""`）を用い、ロケール依存の `HTTPURLResponse.localizedString` は使用しない。
  - `HTTPURLResponse.allHeaderFields` は同名複数ヘッダ（複数 `Set-Cookie` 等）を単一カンマ結合文字列へ畳み込んで返すため、OS 制約としてそのまま扱う。
- **フェーズタイマー・リダイレクト再武装・CFNetwork 固有制約**:
  - 独自フェーズタイマー（正値のみ有効、完了・キャンセル時即時解放）とセッション既定タイムアウト（`URLSessionConfiguration.timeoutIntervalForRequest`［既定 60 秒、フック設定継承］；無制限化不可、指定正値最大がセッション既定超の場合のみ `URLRequest.timeoutInterval` を延長）を併用する。
  - `URLSessionTask.countOfBytesSent` はリクエストボディのみを数える Apple 仕様上、ボディなしリクエストでは接続確立と TTFB 待ちをリアルタイム分離できない。`connectTimeoutMs > 0` 指定時は接続未確立（`taskIdle`）中の `receive` 誤発火を抑止（defer）して接続保護を優先し（`taskIdle` のまま `connectTimeoutMs` 超過時は `connectionTimeout`）、`connectTimeoutMs` 発火時に既に通信開始済み（`!taskIdle`）かつ後段タイマー（`receive`／ボディ未送信完了時の `send`）が defer 済みであった場合は追加待機せず即座に該当フェーズのタイムアウトを確定する（defer 回収遅延防止）。`connectTimeoutMs` 未指定（`null` / `<= 0`）時は `receiveTimeoutMs > 0` がそのまま TTFB 待ち・受信中を `receiveTimeout` で中断する。
  - `willPerformHTTPRedirection` では、キャンセル／終了済みタスクには追従せず `completionHandler(nil)` で即終了する。追従時（`followRedirects == true` かつ `http`/`https`）は次ホップ開始時点の送受信バイト数・`response` をベースライン記録し、次ホップのボディ有無（`307`/`308` ボディ再送含む）に応じてフェーズタイマーを再武装する。非追従時（`followRedirects == false` または非 `http`/`https`）のみ接続・送信タイマーを解除し `receive` フェーズへ遷移する。

## 3. エラーマッピング（NSURLError / フェーズタイムアウト → 共通エラーコード）

一括完了型タスクの完了時において、下表の上から順に経路非依存で評価する（タイムアウト・キャンセル確定後に遅延到達した正常応答・他エラーは破棄して上位状態を優先する）。

| ネイティブエラー / 状態 | 共通エラーコード | 判定条件 |
| :--- | :--- | :--- |
| フェーズ別タイマー発火済み | `connectionTimeout` / `sendTimeout` / `receiveTimeout` | **最優先**: 独自フェーズタイマーによる中断（発火フェーズ別；遅延到達した正常応答・他エラーより優先） |
| キャンセル要求済み（`isCancelled`） / `NSURLErrorCancelled` / シャットダウン済み要求 | `cancel` | キャンセル / デタッチ一括キャンセル / シャットダウン済み要求（キャンセル後に遅延到達した正常応答・非キャンセルエラー含む） |
| 未タイムアウト・未キャンセルの正常応答受領後の `maxResponseBytes` 超過 | `maxResponseBytesExceeded` | 完了時の 2 段階検証で上限超過（上限値と観測値を明記） |
| `NSURLErrorTimedOut` | `connectionTimeout` | `didEstablishConnection == false` かつ現在ホップで未通信（送受信バイト数・`response` がベースラインから未変化）かつ接続タイムアウト有効 |
| `NSURLErrorTimedOut` | `sendTimeout` | ボディ未送信完了かつ送信タイムアウト有効 |
| `NSURLErrorTimedOut` | `receiveTimeout` | 上記以外の OS タイマーによるタイムアウト |
| `NSURLErrorServerCertificate*` / `ClientCertificate*` / `SecureConnectionFailed` | `badCertificate` | 証明書検証・TLS 接続エラー |
| `NSURLErrorNotConnectedToInternet` / `CannotFindHost` / `CannotConnectToHost` / `NetworkConnectionLost` / `DNSLookupFailed` / `HTTPTooManyRedirects` / `ResourceUnavailable` / `RedirectToNonExistentLocation` / `InternationalRoamingOff` / `CallIsActive` / `DataNotAllowed` / `BadURL` / `UnsupportedURL` / `BadServerResponse` / `ZeroByteResource` / `CannotDecodeRawData` / `CannotDecodeContentData` / `CannotParseResponse` / `AppTransportSecurityRequiresSecureConnection` / `RequestBodyStreamExhausted` | `connectionError` | 接続不良・名前解決失敗・リダイレクト異常・ATS 遮断・応答破損・非 HTTP 応答・事前検証失敗 |
| セッション生成失敗・再入初期化失敗・その他未分類エラー | `unknown` | ファクトリ例外・再入生成エラー・予期せぬ実行時エラー |
