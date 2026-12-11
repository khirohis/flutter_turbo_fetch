# Dart 層仕様（`TurboHttpAdapter` / `TurboTransformer` / `TurboOptions`）

> 解説・利用例は [`docs/turbo-transformer.md`](../../docs/turbo-transformer.md)、実装正本は [`turbo_http_adapter.dart`](../../lib/src/turbo_http_adapter.dart) / [`turbo_options.dart`](../../lib/src/turbo_options.dart) / [`turbo_transformer.dart`](../../lib/src/turbo_transformer.dart) を参照。

## 1. `TurboHttpAdapter`（Dio `HttpClientAdapter`）

- **対応プラットフォーム**: Android / iOS / macOS / Windows / Linux。非対応環境では `fetch()` 時に `UnsupportedError` をスローする（テスト用 `hostApi` 注入時を除く）。
- **リクエスト変換**: 複数値ヘッダ（`Iterable`）は `', '` 結合、リクエストボディストリームは単一 `Uint8List` へ集約。リダイレクトは `followRedirects` のみ反映（`maxRedirects` 制限は行わない）。
- **レスポンス変換**: `stream` を含む全 `ResponseType` をネイティブ一括受信で処理し（フォールバックなし）、単一チャンクの `ResponseBody` として返却。レスポンスヘッダキーは小文字へ正規化する。
- **設定・キャンセル・ライフサイクル**:
  - `allowBadCertificates`（`@Deprecated`）: ローカル検証用（デフォルト `false`、Android Cronet 非サポート）。全プラットフォームのネイティブクライアントファクトリ整備後に削除予定のため、ネイティブ側のファクトリまたは OS 標準設定（Android Network Security Config 等）への移行を案内する。
  - リクエストごとに一意な `requestId` を採番し、`cancelFuture` 発火時に `cancelRequest(requestId)` を呼び出す。
  - `close({bool force = false})`: クローズ後の新規 `fetch()` は `StateError`。`force: true` で実行中リクエストを即時キャンセルする。
- **エラーマッピング**: ネイティブ共通 `errorCode`（[`native-layer.md`](native-layer.md)）を `DioExceptionType` へ変換。HTTP 4xx / 5xx は例外とせず Dio の `validateStatus` に委ねる。Pigeon 自体の例外は `unknown`（キャンセル済みなら `cancel`）。

## 2. `TurboOptions<T>`

- `responseType`（既定 `ResponseType.json`）で一次デコード形式を決め、`mapper`（`T Function(dynamic)`）で任意型 `T` へ後処理変換する。型安全ファクトリ `.json` / `.bytes` / `.plain` を提供する。
- `maxResponseBytes`（未指定時は無制限）を含む設定はリクエスト単位で独立伝達し、並列リクエスト間で干渉させない。
- 閾値以上のレスポンスでは `mapper` が Worker Isolate で実行されるため、Isolate 転送可能な関数・クロージャである必要がある。

## 3. `TurboTransformer`（Dio `BackgroundTransformer` 拡張）

単一チャンクの `ResponseBody` から不要なコピーを避けてバイト列を取得し、データ種別と `isolateThresholdBytes`（既定 24KiB）に応じて処理する。**空ボディ（0 byte）は閾値にかかわらず常に Main Isolate で解決する。**

| `ResponseType` | 一次デコード仕様 | 空ボディ（0 byte） | 閾値未満（Main Isolate） | 閾値以上（Worker Isolate） |
| :--- | :--- | :--- | :--- | :--- |
| **`stream`** | 消費なし（`ResponseBody` 維持） | そのまま（or `mapper`） | Main で `O(1)`（＋`mapper`） | オフロードしない（常に Main で `O(1)`） |
| **`bytes`** | 生バイト配列のゼロコピー取得 | `Uint8List(0)`（or `mapper`） | Main で `O(1)`（＋`mapper`） | `mapper` 未指定時は Main で `O(1)`。指定時のみ Worker で `mapper` 実行 |
| **`plain`** | UTF-8 デコード（不正バイト列許容） | `''`（or `mapper('')`） | Main でデコード＋`mapper` | Worker でデコード＋`mapper` を一貫実行 |
| **`json`** | 中間 `String` なしの直接 UTF-8 → JSON | `null`（or `mapper(null)`） | Main でデコード＋`mapper` | Worker でデコード＋`mapper` を一貫実行 |

- **ゼロコピー往復転送**: オフロード時は入力バイト列をゼロコピー転送し、一次デコードと `mapper` を同一 Worker 内で完結させて最終成果物のみをゼロコピー返却する。
- **並列数制限（`maxConcurrentIsolates`）**: セマフォで同時実行数を制限する。既定値は UI / Raster 用に 2 コアを残しつつ最小 `2` を保証し、`1` 未満は `RangeError` をスローする。

## 4. パフォーマンス計測（`dart:developer` Timeline）

- 非 Release ビルド（`dart.vm.product == false`）に限り、`TurboFetch.nativeFetch` / `transform` / `semaphoreWait` / `offload` / `isolateDecode` を `Timeline` へ記録する（URL・ヘッダ・ボディ等の機密情報は出力せず、全終了経路で確実に終了）。
