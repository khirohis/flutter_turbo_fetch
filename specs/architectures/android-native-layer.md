# Android ネイティブ層仕様（OkHttp3 / Cronet）

> 共通仕様・不変条件・共通エラーコードは [`native-layer.md`](native-layer.md) を参照。

## 1. Android 共通仕様（ビルド時切替・ファクトリ・寿命）

- **ビルド時エンジン切替（Gradle）**:
  - プロパティ `flutter_turbo_fetch.androidEngine` で `okhttp`（既定）または `cronet` を選択する。未選択側の依存・ソース（エンジン固有の公開 API を含む）はコンパイル対象から完全除外し（警告抑止回避は禁止）、不正値は暗黙フォールバックせずビルドを即失敗させる。
  - 公開 API に露出するエンジン依存はホストアプリへ推移的に公開する（Gradle `api`）。
  - `FlutterTurboFetchPlugin` はエンジン非依存の共通実行インターフェースのみに依存する。
- **ファクトリ公開 API の共通契約**:
  - 選択されたエンジンビルド限定で、Kotlin / Java 双方から利用可能な静的登録 API を提供する。
  - 既定設定を適用済みの `Builder` をファクトリへ渡し、ホスト側でカスタマイズして生成するか、アプリ既存の共有インスタンスを返却できる。
  - 登録は `Application.onCreate()` 等の初回通信前に行う前提とする。未生成時は `null`（既定復帰）を含む上書き登録を許容し、**一度生成・保持された後に再呼び出しされた場合はフェイルオープン防止のため `IllegalStateException` をスローする**（生成失敗時は未生成のまま、途中入れ替えは非サポート）。
- **遅延生成・プロセス寿命の単一保持・デタッチ時キャンセル**:
  - クライアント／エンジン本体は初回リクエスト時に遅延生成し、**プロセス寿命の単一インスタンスとして共有保持**する。Engine デタッチ時に本体は破棄しない（ホスト共有インスタンスとの所有権衝突防止）。
  - Engine デタッチ時のシャットダウンでは、その Engine が追跡中の進行中リクエストを一括キャンセルする。

## 2. OkHttp3 固有仕様（既定）

- **公開 API**: `FlutterTurboFetchOkHttp.setClientFactory` / `OkHttpClientFactory`。既定の HTTP/2・接続プール・同時実行設定を適用済みの `OkHttpClient.Builder` を渡す。
- **遅延生成と派生キャッシュ（`OkHttpClientManager`）**: 初回リクエスト時に同期的に遅延生成し、リクエスト固有設定（タイムアウト・リダイレクト・非推奨 `allowBadCertificates`）ごとの派生クライアントを有界キャッシュで共有再利用する（アイドル接続・スレッドは OkHttp 標準の自動回収に委ねる）。
- **実行・読み出し（`OkHttpTurboHttpExecutor`）**: ボディ送信中フェーズを追跡して `sendTimeout` / `receiveTimeout` を識別し、中間バッファリングを避けてレスポンスボディを読み出す。エラー判定は下表の上から順に評価する（OkHttp は独自フェーズタイマーを持たないため、例外時は `cancel` が `SocketTimeoutException` より優先）。

| ネイティブ例外 / 状態 | 共通エラーコード | 判定条件 |
| :--- | :--- | :--- |
| `maxResponseBytes` 上限超過 | `maxResponseBytesExceeded` | **最優先**: `Content-Length` または実読み出し量が上限超過 |
| キャンセル状態 | `cancel` | リクエストキャンセル / Engine デタッチ時の一括キャンセル |
| `SocketTimeoutException` | `connectionTimeout` | 接続確立時のタイムアウト |
| `SocketTimeoutException` / `InterruptedIOException` | `sendTimeout` | リクエストボディ送信中のタイムアウト |
| `SocketTimeoutException` / `InterruptedIOException` | `receiveTimeout` | 上記以外のタイムアウト |
| `InterruptedIOException` | `cancel` | タイムアウト以外のスレッド中断 |
| `SSLException` / `CertificateException` | `badCertificate` | TLS / 証明書検証エラー |
| `UnknownHostException` / `ConnectException` / `NoRouteToHostException` / `SocketException` / `ProtocolException` / `UnknownServiceException` | `connectionError` | 接続不良・プロトコル違反・不正 URL / ヘッダ（リクエスト構築エラー） |
| クライアント生成失敗・その他 `IOException` / `Throwable` | `unknown` | ファクトリ例外・予期せぬ実行時例外 |

## 3. Cronet 固有仕様

- **公開 API**: `FlutterTurboFetchCronet.setEngineFactory` / `CronetEngineFactory`。既定設定（HTTP/2 有効／QUIC 無効）を適用済みの `CronetEngine.Builder` を渡す。
- **プロバイダ責務と非ブロッキング遅延生成（`CronetClientManager`）**:
  - プラグインは Cronet API のみに依存し、プロバイダ導入（Play Services 版の事前インストール含む）はアプリ側責務とする。
  - 初回リクエスト時にバックグラウンド非ブロッキングで遅延生成する（ファクトリ実装は UI スレッド非依存とする）。未生成状態で複数リクエストが同時到達した場合は `synchronized` により生成を直列化し、プロバイダ未導入やファクトリ例外等で失敗した場合は未生成のまま当該リクエストへ `unknown` を返却する（後続リクエストでの再試行が可能）。
- **実行・固有制約（`CronetTurboHttpExecutor`）**:
  - Engine 固有リソース（タイマー・有界読み出しバッファ等）は中間コピーを抑えつつデタッチ時に解放し、再アタッチ復帰を保証する。
  - 組み込みフェーズタイムアウトを持たないため、接続・送信・受信（無通信アイドル）の独自タイマーで中断・分類する。
  - **`allowBadCertificates = true` 非サポート**: 通信を開始せず `unknown`＋英語非サポートメッセージ（Network Security Config 案内含む）を返す。
  - **`followRedirects = false`**: 3xx のステータス・ヘッダ（`Location` 含む）を空ボディの通常レスポンスとして返し、追従を中断する（3xx ボディは取得しない）。
  - **非空ボディ時の `Content-Type` 必須**: 暗黙補完せず、未指定時は `connectionError`＋英語メッセージを返す（空／未指定ボディはアップロード機構なしで送信）。

| ネイティブ例外 / 状態 | 共通エラーコード | 判定条件 |
| :--- | :--- | :--- |
| `maxResponseBytes` 上限超過 | `maxResponseBytesExceeded` | **最優先**: ヘッダまたは受信中の上限超過による即時中断 |
| フェーズ別タイマー発火済み | `connectionTimeout` / `sendTimeout` / `receiveTimeout` | 発火フェーズに応じた分類 |
| キャンセル完了（上記・非追従リダイレクト以外） | `cancel` | リクエストキャンセル / Engine デタッチ時の一括キャンセル |
| `NetworkException.ERROR_CONNECTION_TIMED_OUT` | `connectionTimeout` | TCP / TLS 接続タイムアウト |
| `NetworkException.ERROR_TIMED_OUT` | `connectionTimeout` / `sendTimeout` / `receiveTimeout` | 発生フェーズに応じて分類 |
| `NetworkException`（証明書・TLS 検証エラー帯） | `badCertificate` | Chromium ネットワーク層の証明書・TLS エラー |
| `NetworkException`（名前解決・切断・拒否・リセット・到達不能・プロトコル異常等） | `connectionError` | ネットワーク接続不良・プロトコル異常 |
| リクエスト構築エラー（不正 URL・ヘッダ、非空ボディ `Content-Type` 欠落等） | `connectionError` | パラメータ不正 |
| `allowBadCertificates = true` / エンジン生成失敗 / その他 `CronetException`・`Throwable` | `unknown` | 非サポート設定・プロバイダ未導入・ファクトリ例外・予期せぬ実行時例外 |
