# Android ネイティブ層仕様（OkHttp3 / Cronet）

> 共通仕様・不変条件・共通エラーコードは [`native-layer.md`](native-layer.md) を参照。

## 1. ビルド時エンジン切替（Gradle）

- プロパティ `flutter_turbo_fetch.androidEngine` で `okhttp`（既定）または `cronet` を選択する。未選択側の依存・ソースはコンパイル対象から完全除外し（警告抑止回避は禁止）、不正値は暗黙フォールバックせずビルドを即失敗させる。
- `FlutterTurboFetchPlugin` はエンジン非依存の共通実行インターフェースのみに依存する。

## 2. OkHttp3 固有仕様（既定）

- **共有クライアントと派生再利用（`OkHttpClientManager`）**: 単一ベースクライアントと接続プールをロック競合なく共有し、HTTP/2 多重化が標準ホスト上限で頭打ちにならないよう同時実行上限を引き上げる。リクエスト固有設定（タイムアウト・リダイレクト・`allowBadCertificates`）は共有プールを維持する派生クライアントで適用し、設定組み合わせごとに有界キャッシュで再利用する（シャットダウン・再生成時に破棄）。
- **実行・読み出し（`OkHttpTurboHttpExecutor`）**: ボディ送信中フェーズを追跡して `sendTimeout` / `receiveTimeout` を識別し、中間バッファリングを避けてレスポンスボディを読み出す。

| ネイティブ例外 / 状態 | 共通エラーコード | 判定条件 |
| :--- | :--- | :--- |
| `maxResponseBytes` 上限超過 | `maxResponseBytesExceeded` | **最優先**: `Content-Length` または実読み出し量が上限超過 |
| キャンセル状態 | `cancel` | リクエストキャンセル |
| `SocketTimeoutException` | `connectionTimeout` | 接続確立時のタイムアウト |
| `SocketTimeoutException` / `InterruptedIOException` | `sendTimeout` | リクエストボディ送信中のタイムアウト |
| `SocketTimeoutException` / `InterruptedIOException` | `receiveTimeout` | 上記以外のタイムアウト |
| `InterruptedIOException` | `cancel` | タイムアウト以外のスレッド中断 |
| `SSLException` / `CertificateException` | `badCertificate` | TLS / 証明書検証エラー |
| `UnknownHostException` / `ConnectException` / `NoRouteToHostException` / `SocketException` / `ProtocolException` / `UnknownServiceException` | `connectionError` | 接続不良・プロトコル違反・不正 URL / ヘッダ |
| その他 `IOException` / `Throwable` | `unknown` | 予期せぬ実行時例外 |

## 3. Cronet 固有仕様

- **エンジン管理（`CronetClientManager`）**:
  - プラグインは Cronet API のみに依存し、プロバイダ導入（Play Services 版の事前インストール含む）はアプリ側責務とする。
  - 共有 `CronetEngine` は内部管理（外部注入なし）・バックグラウンド非ブロッキング初期化・HTTP/2 有効／QUIC 無効を既定とする。初期化失敗時はクラッシュさせず `unknown`＋英語診断メッセージを返す。
  - **遅延シャットダウン**: Cronet の制約（アクティブ要求残存中およびネットワークスレッド上での破棄禁止）に従い、全要求キャンセル完了後に非ネットワークスレッドから安全に破棄する。
- **実行・固有制約（`CronetTurboHttpExecutor`）**:
  - 読み出しバッファの有界再利用と有界バックグラウンド実行基盤により、中間コピーを抑えつつシャットダウン解放・再アタッチ復帰を保証する。
  - 組み込みフェーズタイムアウトを持たないため、接続・送信・受信（無通信アイドル）の独自タイマーで中断・分類する。
  - **`allowBadCertificates = true` 非サポート**: 通信を開始せず `unknown`＋英語非サポートメッセージ（Network Security Config 案内含む）を返す。
  - **`followRedirects = false`**: 3xx のステータス・ヘッダ（`Location` 含む）を空ボディの通常レスポンスとして返し、追従を中断する（3xx ボディは取得しない）。
  - **非空ボディ時の `Content-Type` 必須**: 暗黙補完せず、未指定時は `connectionError`＋英語メッセージを返す（空／未指定ボディはアップロード機構なしで送信）。

| ネイティブ例外 / 状態 | 共通エラーコード | 判定条件 |
| :--- | :--- | :--- |
| `maxResponseBytes` 上限超過 | `maxResponseBytesExceeded` | **最優先**: ヘッダまたは受信中の上限超過による即時中断 |
| フェーズ別タイマー発火済み | `connectionTimeout` / `sendTimeout` / `receiveTimeout` | 発火フェーズに応じた分類 |
| キャンセル完了（上記・非追従リダイレクト以外） | `cancel` | リクエストキャンセル / シャットダウン |
| `NetworkException.ERROR_CONNECTION_TIMED_OUT` | `connectionTimeout` | TCP / TLS 接続タイムアウト |
| `NetworkException.ERROR_TIMED_OUT` | `connectionTimeout` / `sendTimeout` / `receiveTimeout` | 発生フェーズに応じて分類 |
| `NetworkException`（証明書・TLS 検証エラー帯） | `badCertificate` | Chromium ネットワーク層の証明書・TLS エラー |
| `NetworkException`（名前解決・切断・拒否・リセット・到達不能・プロトコル異常等） | `connectionError` | ネットワーク接続不良・プロトコル異常 |
| リクエスト構築エラー（不正 URL・ヘッダ、非空ボディ `Content-Type` 欠落等） | `connectionError` | パラメータ不正 |
| `allowBadCertificates = true` / エンジン初期化失敗 / その他 `CronetException`・`Throwable` | `unknown` | 非サポート設定・プロバイダ未導入・予期せぬ例外 |
