# ネイティブ層共通仕様および通信ブリッジ仕様

> 通信方式の比較背景は [`docs/design-rationale.md`](../../docs/design-rationale.md)、各 OS 固有仕様は [`android`](android-native-layer.md) / [`darwin`](darwin-native-layer.md) / [`windows`](windows-native-layer.md) / [`linux`](linux-native-layer.md) を参照。

## 1. 通信ブリッジ契約（Pigeon）

- スキーマ定義・生成設定の正本は [`pigeons/messages.dart`](../../pigeons/messages.dart)。非同期 Host API により、結合済み生バイト配列（`Uint8List`）を 1 リクエスト 1 往復で返却する。
- レスポンスヘッダは複数値リストで返却し（単一文字列も許容）、Dart 側で小文字キーへ正規化する。
- `allowBadCertificates` はローカル検証用（既定 `false`、Android Cronet 非サポート）。
- `cancelRequest(requestId)` は指定リクエストを即座に中断する（全リクエスト一括破棄は Engine デタッチ時のシャットダウン、または Dart 側 `close(force: true)` による個別キャンセルで実行）。

## 2. 全プラットフォーム共通の不変条件

1. **3 層責務分離**:
   - `FlutterTurboFetchPlugin`: Flutter Engine / Pigeon ブリッジとメインスレッド返却のみ（HTTP ライブラリ非依存）。
   - `TurboHttpExecutor`: 実行中リクエスト管理、非同期一括受信、共通エラーコード分類。
   - `TurboClientManager` / `TurboSessionManager`: HTTP/2 共有クライアント/セッション保持とシャットダウン後の自動再生成。
2. **事前検証・リダイレクト安全性・競合防止・1 回限り完了**:
   - 通信開始前に HTTP メソッド、URL（`http` / `https`・ホスト必須・制御文字禁止）、ヘッダ（RFC 準拠・制御文字禁止）を検証し、不正時はアクティブ登録せず即座に `connectionError` を返却する。
   - リダイレクト追従時もリダイレクト先を `http` / `https` のみに制限する（フェイルクローズ）。
   - 非同期タスク開始前に必ず同期的に `requestId` を登録し、正常・エラー・キャンセルいずれの経路でも資源解放後にコールバックを **1 回のみ** 呼び出す。
3. **`maxResponseBytes` の 2 段階フェイルセーフ検証**:
   - 負値は `0` に正規化し、(1) `Content-Length`（リダイレクト中間応答等を除く）と (2) 実データ量の 2 段階で検証する。超過時は切り詰めず `maxResponseBytesExceeded` を返却する（ストリーム読み出し OS では検知時点で即時中断）。
4. **Engine デタッチ時の解放と自動復帰**:
   - デタッチ／破棄時は実行中の全リクエストを一括キャンセルし、共有セッション・接続プール・ワーカースレッドを解放する。
   - 自動再生成復帰は `TurboClientManager` / `TurboSessionManager`（および再アタッチ時に新規生成されるプラグイン）が担う（C++ 層のシャットダウン済み `TurboHttpExecutor` 自体は不可逆で、以降の要求は `cancel` を返す）。

## 3. 共通エラーコード体系

複合状態が重なった場合は原則 **`maxResponseBytesExceeded` → フェーズ別タイムアウト → `cancel` → 通信・証明書・その他エラー** の順で判定する。

| 共通エラーコード | 対応する `DioExceptionType` | 発生契機 |
| :--- | :--- | :--- |
| `cancel` | `DioExceptionType.cancel` | `cancelRequest`、シャットダウン、通信中断 |
| `connectionTimeout` | `DioExceptionType.connectionTimeout` | TCP 接続確立 / TLS ハンドシェイクのタイムアウト |
| `sendTimeout` | `DioExceptionType.sendTimeout` | リクエストボディ送信中のタイムアウト |
| `receiveTimeout` | `DioExceptionType.receiveTimeout` | レスポンス待機・ボディ受信中のタイムアウト |
| `badCertificate` | `DioExceptionType.badCertificate` | SSL/TLS 証明書検証エラー |
| `maxResponseBytesExceeded` | `DioExceptionType.unknown` | `maxResponseBytes` 上限超過（上限値をメッセージに明記） |
| `connectionError` | `DioExceptionType.connectionError` | DNS・接続拒否・到達不能・リダイレクト異常・不正 URL / ヘッダ等 |
| `unknown` | `DioExceptionType.unknown` | 非サポート設定・エンジン初期化失敗・その他予期せぬ例外 |
