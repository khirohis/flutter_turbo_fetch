# Android ネイティブ層仕様（OkHttp3 / Cronet）

> 共通仕様・不変条件・共通テストケース表・タイマー意味論・共通エラー優先順位は [`native-layer.md`](native-layer.md) を参照。本仕様では Android 固有の差分のみを定義する。

## 1. Android 共通仕様（ビルド時切替・ファクトリ・寿命）

- **ビルド時エンジン切替（Gradle）**:
  - プロパティ `flutter_turbo_fetch.androidEngine` で `okhttp`（既定）または `cronet` を選択する。未選択側の依存・ソース（エンジン固有の公開 API を含む）はコンパイル対象から完全除外し（警告抑止回避は禁止）、不正値は暗黙フォールバックせずビルドを即失敗させる。
  - 公開 API に露出するエンジン依存はホストアプリへ推移的に公開する（Gradle `api`）。
  - `FlutterTurboFetchPlugin` はエンジン非依存の共通実行インターフェースのみに依存する。
- **ファクトリ公開 API 固有契約**:
  - 選択されたエンジンビルド限定で、Kotlin / Java 双方から利用可能な静的登録 API を提供する（`Application.onCreate()` 等の初回通信前登録を前提）。
  - 既定設定済み `Builder` を渡し、ホスト側でカスタマイズまたはアプリ既存共有インスタンスを返却できる。ロック後・生成中再入時のエラー型は **`IllegalStateException`** とする。構成フック（`OkHttpClientFactory` / `CronetEngineFactory`）実行中からの `shutdown()` 再入でもデッドロックを起こさない（`native-layer.md` §2.2 準拠）。初回生成へ同時到達した並行リクエストは single-flight で直列化し、失敗時は同一試行の待機者へ同一失敗を共有返却したうえで未ロック状態を維持し、後続の新規リクエストから再試行可能とする。
- **プロセス寿命共有と再アタッチ復帰**:
  - クライアント／エンジン本体は初回リクエスト時に遅延生成し、**プロセス寿命の単一インスタンスとして共有保持**する（Engine デタッチ時に破棄しない）。
  - 同一 `FlutterTurboFetchPlugin` インスタンスが再アタッチ（`onAttachedToEngine`）された場合は、Plugin 層で新しい `TurboHttpExecutor` を生成して共有クライアント／エンジンを引き継ぐことで、Executor の不可逆契約を保ったまま再アタッチ復帰を保証する。

## 2. OkHttp3 固有仕様（既定）

- **公開 API**: `FlutterTurboFetchOkHttp.setClientFactory` / `OkHttpClientFactory`。既定の HTTP/2・接続プール・同時実行設定を適用済みの `OkHttpClient.Builder` を渡す。ホストが組み込んだカスタム `Interceptor` / `EventListener` 等（OkHttp 内部ワーカースレッド上で実行されるコード）からプラグインのデタッチ／`shutdown()` を同期呼び出しすることは非サポート（完了待機による自己デッドロック回避はホスト責務）。
- **遅延生成と派生キャッシュ（`OkHttpClientManager`）**: 初回リクエスト時に呼び出しスレッド（プラグイン経由では通常メインスレッド）で同期的に遅延生成し、リクエスト固有設定（タイムアウト・リダイレクト・非推奨 `allowBadCertificates`）ごとの派生クライアントを有界キャッシュで共有再利用する（アイドル接続・スレッドは OkHttp 標準の自動回収に委ねる）。
- **実行・読み出し（`OkHttpTurboHttpExecutor`）**:
  - OkHttp の `Request.Builder` は `ws://`/`wss://` 暗黙変換や一部文字を許容するため、構築前段で独自に共通事前検証を完結させる。
  - ホストの `EventListener.Factory` を透過ラップした内部フェーズ追跡（接続・TLS ハンドシェイク・送信・受信）と非空ボディ送信追跡により、例外メッセージ文字列に依存せず `connectionTimeout` / `sendTimeout` / `receiveTimeout` を識別する（空配列ボディは非空ボディとして追跡しない）。中間バッファリングを避けてストリーム読み出しする（透過 gzip 展開時は OkHttp 標準により `content-encoding` / `content-length` が除去される）。

| ネイティブ例外 / 状態 | 共通エラーコード | 判定条件 |
| :--- | :--- | :--- |
| `maxResponseBytes` 上限超過 | `maxResponseBytesExceeded` | **最優先**: `Content-Length` または実読み出し量が上限超過 |
| キャンセル状態 | `cancel` | キャンセル / デタッチ一括キャンセル / シャットダウン済み要求 |
| `SocketTimeoutException` / `InterruptedIOException` | `connectionTimeout` | 接続確立・TLS ハンドシェイク中のタイムアウト（`callTimeout` 含む） |
| `SocketTimeoutException` / `InterruptedIOException` | `sendTimeout` | 非空リクエストボディ送信中のタイムアウト |
| `SocketTimeoutException` / `InterruptedIOException` | `receiveTimeout` | 上記以外のタイムアウト |
| `InterruptedIOException` | `cancel` | タイムアウト以外のスレッド中断 |
| `SSLException` / `CertificateException` | `badCertificate` | TLS / 証明書検証・ピンニングエラー |
| `UnknownHostException` / `ConnectException` / `NoRouteToHostException` / `SocketException` / `EOFException` / `StreamResetException` / `ConnectionShutdownException` / `ProtocolException` / `UnknownServiceException` | `connectionError` | 接続不良・途中切断・HTTP/2 ストリームリセット・プロトコル違反・事前検証失敗 |
| クライアント生成失敗・その他 `IOException` / `Throwable` | `unknown` | ファクトリ例外・予期せぬ実行時例外 |

## 3. Cronet 固有仕様

- **公開 API**: `FlutterTurboFetchCronet.setEngineFactory` / `CronetEngineFactory`。既定設定（HTTP/2 有効／QUIC 無効）を適用済みの `CronetEngine.Builder` を渡す。
- **プロバイダ責務と非ブロッキング遅延生成（`CronetClientManager`）**:
  - プラグインは Cronet API のみに依存し、プロバイダ導入（Play Services 版の事前インストール含む）はアプリ側責務とする。
  - 初回リクエスト時にバックグラウンド非ブロッキングで遅延生成する（ファクトリ実装は UI スレッド非依存；同時到達時の single-flight 直列化および失敗時未ロック維持は §1 参照）。
- **実行・固有制約（`CronetTurboHttpExecutor`）**:
  - Engine 固有リソース（コールバック Executor・タイマー・有界 DirectByteBuffer プール）はシャットダウン時に全進行中完了通知（`inFlightCompletions`）の完了を待って復帰し、native 終端（`onCanceled` 等）または非同期初期化中のファクトリ実行が残存する場合は全 native 終端完了後に `ownedCallbackExecutor` を非同期解放する（不可逆 Executor 設計により `execute()` と `shutdown()` の競合・リークおよびデタッチ時の不要なブロックを排除）。リクエスト開始時は native ライフサイクル登録（`inFlightNativeCallbacks` 計上）をタイマー武装より先に行い、開始直後のタイマー即発火と並行 `shutdown()` による Executor 解放・`urlRequest.start()` 間の競合を構造的に防止する。
  - キャンセル要求（`cancelRequest` / `shutdown`）後は、`onCanceled` 到達前に配送された後続コールバック（`onRedirectReceived` / `onResponseStarted` / `onReadCompleted` / `onSucceeded` / `onFailed`）でも処理・リダイレクト追従を進行させず、すでに確定済みの最優先状態（`maxResponseBytesExceeded`・発火済みフェーズタイマー・非追従 3xx）を除き即座に `cancel` を確定・中断する。
  - 組み込みフェーズタイムアウトを持たないため、世代管理付き独自タイマー（キャンセル済み旧タイマーの遅延発火を無視し、発火時は外部コールバックへ依存せず即中断）とリダイレクト時の `CONNECTING` 再武装で制御する：
    - **接続・ヘッダ待機**: `connectTimeoutMs > 0` 指定時は `connectionTimeout` を武装する（ボディなし時は `onResponseStarted` まで接続完了通知がない Cronet 制約により `connectTimeoutMs` が担当）。`connectTimeoutMs` 未指定（`null`/`<= 0`）の場合、ボディなし（`301`/`302`/`303` 等でボディが消えるリダイレクト次ホップ含む）では `receiveTimeoutMs > 0` を事前武装し、ボディあり（`307`/`308` リダイレクト次ホップ含む）では `sendTimeoutMs > 0`（`sendTimeoutMs` も未指定時は `receiveTimeoutMs > 0`）を事前武装して接続/TLS 段階・TTFB 待ちの無期限ハングを防ぐ。
    - **ボディ送信**: 複数チャンク送信中（`offset < size`）は `sendTimeoutMs > 0` を武装する。全バイト供給完了（`offset >= size`、1 チャンク未満の小ボディ含む）後は、`receiveTimeoutMs > 0` があれば `RECEIVING`（`receiveTimeout`）へ移行して TTFB 待ちの誤切断を防ぎ、`receiveTimeoutMs` 未指定時のみ `sendTimeoutMs > 0` を武装・維持して送信詰まりの無期限ハングを防ぐ。
    - **ボディ受信**: `onResponseStarted` 到達後に `receiveTimeoutMs > 0` の無通信アイドル監視へ切り替える。
  - **`allowBadCertificates = true` 非サポート**: 共通事前検証の通過後に判定し、`unknown`＋英語非サポートメッセージ（Network Security Config 案内含む）を返す。
  - **リダイレクト制約**: 追従時は非 `http`/`https` スキームに加え authority 内の `@`（`userinfo`）も `connectionError` で遮断する。**`followRedirects = false`** では 3xx のステータス・ヘッダ（`Location` 含む）を空ボディ（0 バイト）の通常レスポンスとして返して追従を中断するため、3xx ボディ取得および `maxResponseBytes` 第 1 段（`Content-Length` 事前検証）は行わない。
  - **非空ボディ時の `Content-Type` 必須**: 暗黙補完せず、未指定時は `connectionError`＋英語メッセージを返す（空／未指定ボディはアップロード機構なしで送信）。
  - 透過解凍後も `info.allHeadersAsList` 由来の元 `content-encoding` / `content-length` ヘッダが残存する場合がある。

| ネイティブ例外 / 状態 | 共通エラーコード | 判定条件 |
| :--- | :--- | :--- |
| `maxResponseBytes` 上限超過 | `maxResponseBytesExceeded` | **最優先**: ヘッダまたは受信中の上限超過による即時中断 |
| フェーズ別タイマー発火済み | `connectionTimeout` / `sendTimeout` / `receiveTimeout` | 発火フェーズに応じた分類 |
| キャンセル要求・キャンセル完了（上記・非追従リダイレクト確定済み以外） | `cancel` | キャンセル / デタッチ一括キャンセル / シャットダウン済み要求（`onCanceled` 到達前の後続コールバック抑止含む） |
| `NetworkException.ERROR_CONNECTION_TIMED_OUT` | `connectionTimeout` | TCP / TLS 接続タイムアウト |
| `NetworkException.ERROR_TIMED_OUT` | `connectionTimeout` / `sendTimeout` / `receiveTimeout` | 発生フェーズに応じて分類 |
| `NetworkException`（証明書・TLS 検証エラー帯） | `badCertificate` | Chromium ネットワーク層の証明書・TLS エラー |
| `NetworkException`（名前解決・切断・拒否・リセット・到達不能・プロトコル異常等） | `connectionError` | ネットワーク接続不良・プロトコル異常 |
| 事前検証エラー・リクエスト構築エラー（`addHeader` 等の `IllegalArgumentException`・非空ボディ `Content-Type` 欠落等） | `connectionError` | パラメータ不正 |
| `allowBadCertificates = true` / エンジン生成失敗 / コールバック例外 / その他 `CronetException`・`Throwable` | `unknown` | 非サポート設定・プロバイダ未導入・ファクトリ例外・予期せぬ実行時例外 |
