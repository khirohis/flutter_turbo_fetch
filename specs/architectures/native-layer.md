# ネイティブ層共通仕様および通信ブリッジ仕様

> 通信方式の比較背景は [`docs/design-rationale.md`](../../docs/design-rationale.md)、各 OS 固有仕様は [`android`](android-native-layer.md) / [`darwin`](darwin-native-layer.md) / [`windows`](windows-native-layer.md) / [`linux`](linux-native-layer.md) を参照。

## 1. 通信ブリッジ契約（Pigeon）

- スキーマ定義・生成設定の正本は [`pigeons/messages.dart`](../../pigeons/messages.dart)。非同期 Host API により、結合済み生バイト配列（`Uint8List`）を 1 リクエスト 1 往復で返却する。
- レスポンスヘッダは複数値リストで返却し（単一文字列も許容）、Dart 側で小文字キーへ正規化する。
- `allowBadCertificates` はローカル検証用（既定 `false`、Android Cronet 非サポート）。ネイティブ側クライアント設定への移行に伴い非推奨（`@Deprecated`・廃止予定）。
- `cancelRequest(requestId)` は指定リクエストを即座に中断する（全リクエスト一括破棄は Engine デタッチ時のシャットダウン、または Dart 側 `close(force: true)` による個別キャンセルで実行）。

## 2. 全プラットフォーム共通の不変条件

1. **3 層責務分離**:
   - `FlutterTurboFetchPlugin`: Flutter Engine / Pigeon ブリッジとメインスレッド返却のみ（HTTP ライブラリ非依存）。
   - `TurboHttpExecutor`: 実行中リクエスト管理、非同期一括受信、共通エラーコード分類。
   - `TurboClientManager` / `TurboSessionManager`: HTTP/2 共有クライアント/セッションの遅延生成と寿命管理。
2. **事前検証・リダイレクト安全性・競合防止・1 回限り完了**:
   - 通信開始前に HTTP メソッド（非空・RFC 9110 トークン文字のみ）、URL（`http` / `https`・ホスト必須・制御文字禁止・不正ポート拒否）、ヘッダ（RFC 準拠・CR/LF/NUL 等の制御文字禁止）を検証し、不正時はアクティブ登録せず即座に `connectionError` を返却する（Dio 標準の `DioExceptionType` に不正リクエスト専用型がないため、通信確立前の失敗として一貫分類）。
   - リダイレクト追従時もリダイレクト先を `http` / `https` のみに制限する（フェイルクローズ。追従時のメソッド／ボディ書換・最大回数・機密ヘッダ等の細目は各 OS 標準クライアントの既定挙動に委ねる）。
   - 非同期タスク開始前に必ず同期的に `requestId` を登録し、正常・エラー・キャンセルいずれの経路でも資源解放後にコールバックを **1 回のみ** 呼び出す。
3. **`maxResponseBytes` の 2 段階フェイルセーフ検証**:
   - 未指定（`null`）は無制限、負値は `0` に正規化する（`0` は上限 0 バイト＝空ボディのみ許容、1 バイトでも超過すればエラー）。
   - (1) `Content-Length`（リダイレクト中間応答および `HEAD` 等のボディなし応答を除く）と (2) 実データ量（透過解凍後のアプリ受領バイト数ベース）の 2 段階で検証し、超過時は切り詰めず `maxResponseBytesExceeded` を返却する（ストリーム読み出し OS では検知時点で即時中断、Darwin は一括完了型タスクのため受領後に事後検証）。
4. **Engine デタッチ時の解放とクライアント寿命**:
   - デタッチ／破棄時は、全プラットフォーム共通で Host API 登録を解除し、その Engine が発行した実行中リクエストを一括キャンセルする。
   - 通信クライアント本体の寿命（プロセス寿命の単一保持か、破棄時解放・自動復帰か）は各 OS の流儀に従い、詳細は各プラットフォーム仕様を参照する（なお C++ 層のシャットダウン済み `TurboHttpExecutor` 自体は不可逆で、以降の要求は `cancel` を返す）。

## 3. 共通エラーコード体系

複合状態が重なった場合は原則 **`maxResponseBytesExceeded` → 独自フェーズタイマー発火済み（採用 OS のみ） → `cancel` → OS／ライブラリ標準タイムアウト → 通信・証明書・その他エラー** の順で判定する（独自タイマーを持たない OkHttp3 / WinHTTP では `cancel` が標準タイムアウトより優先、Darwin は正常応答受領後のみ `maxResponseBytesExceeded` を検証する。詳細は各プラットフォーム仕様の表を参照）。

| 共通エラーコード | 対応する `DioExceptionType` | 発生契機 |
| :--- | :--- | :--- |
| `cancel` | `DioExceptionType.cancel` | `cancelRequest`、シャットダウン、通信中断 |
| `connectionTimeout` | `DioExceptionType.connectionTimeout` | TCP 接続確立 / TLS ハンドシェイクのタイムアウト |
| `sendTimeout` | `DioExceptionType.sendTimeout` | リクエストボディ送信中のタイムアウト |
| `receiveTimeout` | `DioExceptionType.receiveTimeout` | レスポンス待機・ボディ受信中のタイムアウト |
| `badCertificate` | `DioExceptionType.badCertificate` | SSL/TLS 証明書検証エラー |
| `maxResponseBytesExceeded` | `DioExceptionType.unknown` | `maxResponseBytes` 上限超過（上限値をメッセージに明記） |
| `connectionError` | `DioExceptionType.connectionError` | DNS・接続拒否・到達不能・リダイレクト異常・不正 URL / ヘッダ等 |
| `unknown` | `DioExceptionType.unknown` | 非サポート設定・クライアント／エンジン初期化失敗・その他予期せぬ例外 |

## 4. プラットフォーム差分サマリー

OS 固有の制約・既定挙動の差分一覧（詳細は各プラットフォーム仕様を参照）。

| プラットフォーム | リダイレクト（非追従時） | タイムアウト意味論（0/負値） | 公開 API・カスタマイズ境界・責任範囲 | 状態既定（Cookie / キャッシュ / プロキシ / 認証） | クライアント寿命 / 上限検証 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Android (OkHttp3)** | `http`/`https` 制限。非追従は 3xx 本文あり | 接続＝確立、送受信＝ソケット I/O アイドル（`<=0` は `0`=無制限） | `FlutterTurboFetchOkHttp.setClientFactory`。`Builder`／既存共有返却可。派生でリダイレクト・明示タイムアウト・非推奨 TLS を上書き（共有設定はホスト責務） | Cookie/キャッシュ/認証ストアなし、システムプロキシ | プロセス寿命 / ストリーム即時中断 |
| **Android (Cronet)** | `http`/`https` 制限。**非追従は 3xx 空ボディ** | 独自タイマー（接続/送信＝経過、受信＝無通信アイドル、`<=0` 無効） | `FlutterTurboFetchCronet.setEngineFactory`。`Builder`／既存共有エンジン返却可（プロトコル等はホスト責務） | Cookie/キャッシュ/認証ストアなし、システムプロキシ | プロセス寿命 / ストリーム即時中断 |
| **iOS / macOS (`URLSession`)** | `http`/`https` 制限。非追従は 3xx 本文あり | 独自フェーズ経過タイマー（正値のみ有効）＋ OS 60s（>60s 時延長） | `FlutterTurboFetchPlugin.setSessionFactory`。`ephemeral` インプレース構成＋認証委譲のみ（Session/デリゲート/スキーム制限は保護；構成変更はホスト責務） | キャッシュ・暗黙 Cookie 永続化・認証ストア明示無効（OS プロキシ・メモリ内 TLS 維持） | プロセス寿命 / 完了後に事後 2 段階検証 |
| **Windows (`WinHTTP`)** | `http`/`https` 制限。非追従は 3xx 本文あり | WinHTTP 標準（既定 60s/30s、明示フェーズのみ上書き、`<=0` は `0`=無制限） | `FlutterTurboFetchWinHttpSetSessionConfigurator` / `SetRequestConfigurator`。インプレース構成後、明示タイムアウト・非追従・非推奨 TLS をプラグイン上書き | Cookie 永続化/キャッシュなし、OS 自動プロキシ（既定フォールバック） | Plugin 破棄時解放 / ストリーム即時中断 |
| **Linux (`libcurl`)** | `http`/`https` 強制・中間応答破棄。非追従は 3xx 本文あり | 接続＝経過、送受信＝独自無通信アイドル（正値のみ有効） | `flutter_turbo_fetch_curl_set_request_configurator`。easy handle 構成後、スキーム制限・`FOLLOWLOCATION`・`NOSIGNAL`・内部コールバック等をプラグイン上書き（`CURLM*` 非露出） | Cookie/キャッシュ無効、環境変数プロキシ（libcurl 既定） | Plugin 破棄時解放 / ストリーム即時中断 |
