# iOS / macOS（Darwin）ネイティブ層仕様（URLSession）

> 共通データモデル・3層責務分離・不変条件・共通エラーコードについては [`native-layer.md`](./native-layer.md) を参照。

---

## 1. Darwin 固有の設計・実装仕様

- **iOS / macOS フレームワーク差分の吸収とライフサイクル（`FlutterTurboFetchPlugin`）**:
  - `#if os(iOS) import Flutter #elseif os(macOS) import FlutterMacOS #endif` により単一ソース（`sharedDarwinSource: true`）で両 OS に対応する。
  - `FlutterPluginRegistrar` からの `FlutterBinaryMessenger` 取得差分（iOS のメソッド `messenger()` vs macOS のプロパティ `messenger`）を内部ヘルパーで吸収する。
  - 完了コールバックのメインスレッドディスパッチはプラグインインスタンスの生存に依存しない形式で行い、Engine デタッチ直前の完了であっても Pigeon コールバックを脱落させない。
  - `detachFromEngine(for:)` で Pigeon API 登録解除（`api: nil`）と `executor.shutdown()` を実行する。
- **共有セッション管理と Delegate 委譲（`TurboSessionManager` / `TurboSessionTaskDelegate`）**:
  - OS 標準設定（`URLSessionConfiguration.default`）の単一共有 `URLSession` を保持する（HTTP/1.1 の接続数制限および HTTP/2 多重化は OS 標準制御に委ねる）。
  - セッション再生成時の `taskIdentifier` 衝突を防ぐため、`ObjectIdentifier(task)` をキーとしてタスク単位の実行コンテキスト（`TurboTaskContext`）を管理する。
  - `URLSessionTaskDelegate` を介し、タスク単位で以下を制御する：
    - **リダイレクト制御（`willPerformHTTPRedirection`）**: `followRedirects = false` の場合は追従せず 3xx レスポンスを返却する。`followRedirects = true` の場合もリダイレクト先スキームが `http` / `https` 以外であれば追従を拒否する。リダイレクト応答到達時点で接続・送信タイマーを解除して受信フェーズへ遷移する。
    - **証明書検証制御（`didReceive challenge`）**: `allowBadCertificates = true` かつ `NSURLAuthenticationMethodServerTrust` で非 `nil` の `SecTrust` が得られた場合のみ `.useCredential` を返し、それ以外は OS 標準検証（`.performDefaultHandling`）に委ねる。
    - **送信進捗追跡（`didSendBodyData`）**: ボディ送信の開始で接続タイマーを解除し、送信完了で送信タイマーを解除して受信タイマーを開始する。
- **CFNetwork 一括受信・実行パイプライン・フェーズ監視（`TurboHttpExecutor` / `TurboTaskContext` / `TurboUrlSessionHelpers`）**:
  - **事前検証とリクエスト構築**: 通信開始前に HTTP メソッド（空文字・空白・RFC 非準拠トークン文字禁止）、URL（`http` / `https`・ホスト必須・制御文字禁止）、ヘッダ（RFC 準拠のキー・値、制御文字禁止）を検証し、不正時はアクティブ管理へ登録せず即座に `connectionError` を返却する。
  - **CFNetwork 一括受信**: `URLSessionDataDelegate`（細切れチャンク）を意図的に使わず、`session.dataTask(with:completionHandler:)` を使用することで、CFNetwork C/C++ 層でチャンク一括結合を完結させて Dart へ返却する。
  - **競合安全なタスク管理と 1 回限り完了保証**: タスク開始前に `requestId` とタスクコンテキストを登録し（ロック入れ子を避け、コンテキスト登録後にタイマーを開始する）、完了時は同一タスク一致を確認した上でアクティブ管理から除去し、コールバックを **1 リクエストにつき 1 回のみ** 呼び出す。完了後のエラー分類では、ロック保護下で採取した不変スナップショットを参照する。
  - **フェーズ別タイマーと `URLRequest.timeoutInterval` 制御**:
    - `URLSession` 標準の単一タイマーではフェーズを区別できないため、抽象化されたスケジューラ（`TurboTimerScheduler`）を用いたフェーズ別タイマー（`connect` / `send` / `receive`）と `didSendBodyData` による送信進捗追跡を組み合わせてタイムアウトを検知・分類する（各タイムアウト値は `> 0` の正値のみ有効）。
    - 接続未確立（送受信バイト 0 かつレスポンスヘッダ未受信）かつ `connectTimeoutMs` が有効な間は、後段フェーズ（`send` / `receive`）のタイマーが先に誤発火しないようガードする。
    - `URLRequest.timeoutInterval` は、未設定フェーズが存在する場合に OS 標準タイマーを不用意に短縮して誤タイムアウトを起こさないよう、指定タイムアウトの最大値が OS 標準値（60 秒）を上回る場合のみ延長する。
  - **`maxResponseBytes` の 2 段階検証**: `maxResponseBytes` 指定時（負値は `0` に正規化）は、`completionHandler` 内で (1) `HTTPURLResponse.expectedContentLength`（ただしレスポンスボディを持たない `HEAD` リクエストではスキップ）と (2) 一括受信データ `data.count` の 2 段階検証を行い、超過時は `maxResponseBytesExceeded` を返却する（`URLSessionDataDelegate` による途中中断は行わない）。

---

## 2. エラーマッピング（NSURLError / TurboTaskContext → 共通エラーコード）

| ネイティブエラー / 状態 | 共通エラーコード | 判定条件・備考 |
| :--- | :--- | :--- |
| `TurboTaskContext` の `timedOutErrorCode` 設定済み | `connectionTimeout` / `sendTimeout` / `receiveTimeout` | **最優先判定**: フェーズ別タイマー発火によるタイムアウト中断 |
| `NSURLErrorCancelled` | `cancel` | リクエストキャンセル |
| `NSURLErrorTimedOut` | `connectionTimeout` | 送受信バイト 0 かつ `task.response == nil` かつ `connectTimeoutMs > 0` |
| `NSURLErrorTimedOut` | `sendTimeout` | ボディ未送信完了かつ `sendTimeoutMs > 0` |
| `NSURLErrorTimedOut` | `receiveTimeout` | 上記以外の OS タイマーによるタイムアウト |
| `NSURLErrorServerCertificate*` / `ClientCertificate*` / `SecureConnectionFailed` | `badCertificate` | サーバー/クライアント証明書検証・TLS 接続エラー |
| `NSURLErrorNotConnectedToInternet` / `CannotFindHost` / `CannotConnectToHost` / `NetworkConnectionLost` / `DNSLookupFailed` / `HTTPTooManyRedirects` / `ResourceUnavailable` / `RedirectToNonExistentLocation` / `InternationalRoamingOff` / `CallIsActive` / `DataNotAllowed` / `BadURL` / `UnsupportedURL` | `connectionError` | ネットワーク接続不良・名前解決失敗・リダイレクト異常・不正 URL / メソッド / ヘッダ |
| その他未分類のエラー | `unknown` | 予期せぬ実行時エラー |
