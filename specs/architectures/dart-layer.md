# Dart 層仕様（`TurboHttpAdapter` / `TurboTransformer` / `TurboOptions`）

> 解説・利用例は [`docs/turbo-transformer.md`](../../docs/turbo-transformer.md)、実装正本は [`turbo_http_adapter.dart`](../../lib/src/turbo_http_adapter.dart) / [`turbo_options.dart`](../../lib/src/turbo_options.dart) / [`turbo_transformer.dart`](../../lib/src/turbo_transformer.dart) を参照。

## 1. `TurboHttpAdapter`（Dio `HttpClientAdapter`）

- **対応プラットフォーム**: Android / iOS / macOS / Windows / Linux。非対応環境では `fetch()` 時に `UnsupportedError` をスローする（テスト用 `hostApi` 注入時を除く）。
- **リクエスト変換**: 複数値ヘッダ（`Iterable`）は `', '` 結合、リクエストボディストリームは単一 `Uint8List` へ集約（呼び出し側生成データ前提のため意図的にサイズ上限を設けず、大容量アップロードは `IOHttpClientAdapter` との使い分けを前提とする）。リダイレクトは `followRedirects` のみ反映（`maxRedirects` 制限は行わない）。
- **レスポンス変換**: `stream` を含む全 `ResponseType` をネイティブ一括受信で処理し（フォールバックなし）、単一チャンクの `ResponseBody` として返却。レスポンスヘッダキーは小文字へ正規化する（ネイティブ層で小文字集約済みのため通常衝突しないが、大文字小文字違いの複数エントリが混在した場合はリスト結合する）。
- **設定・キャンセル・ライフサイクル**:
  - `allowBadCertificates`（`@Deprecated`）: ローカル検証用（デフォルト `false`、Android Cronet 非サポート）。全プラットフォームのネイティブクライアントファクトリ／構成フック整備済みにつき削除予定（[`roadmap.md`](../roadmap.md) 6-5）のため、ネイティブ側のファクトリまたは OS 標準設定（Android Network Security Config 等）への移行を案内する。
  - リクエストごとに Isolate 内一意な `requestId`（Isolate プレフィックス＋単調増加カウンタ）を採番し、`cancelFuture` 発火時（送信前・ボディ集約中の既完了含む）に `cancelRequest(requestId)` を呼び出して `DioExceptionType.cancel` を返す。未知・完了済み `requestId` へのキャンセルは no-op。
  - `close({bool force = false})`: 冪等。クローズ後の新規 `fetch()` は `StateError`。`force: false` は実行中リクエストを継続させ、`force: true` で実行中リクエストを即時キャンセルする。
- **エラーマッピング**: ネイティブ共通 `errorCode`（[`native-layer.md`](native-layer.md)）を `DioExceptionType` へ変換。HTTP 4xx / 5xx は例外とせず Dio の `validateStatus` に委ねる。Pigeon 自体の例外は `unknown`（キャンセル済みなら `cancel`）。`TurboTransformer` 内で発生した例外（JSON デコード失敗・`responseDecoder` 例外・`mapper` 例外・戻り値 `T` の Isolate 転送不可エラー等）はそのまま送出し、Dio 本体の標準処理（`DioExceptionType.unknown` ラップ）に委ねる。

## 2. `TurboOptions<T>`

- `responseType`（既定 `ResponseType.json`）で一次デコード形式を決め、`mapper`（`T Function(dynamic)`）で任意型 `T` へ後処理変換する。型安全コンストラクタは `.json` / `.bytes` / `.plain` の 3 種のみを提供する（`ResponseType.stream` で `mapper` を併用する場合は汎用 `TurboOptions<T>(responseType: ResponseType.stream, mapper: ...)` を使用し、引数には `ResponseBody` が渡される）。
- `maxResponseBytes`（未指定時は無制限）を含む設定はリクエスト単位で独立伝達し、並列リクエスト間で干渉させない。
- 閾値以上のレスポンスでは `mapper` が Worker Isolate で実行されるため、`mapper` 関数・クロージャおよび戻り値 `T` ともに Isolate 転送可能である必要がある（`ResponseType.stream`・空ボディ、および `plain` / `json` で `options.responseDecoder` を指定した場合は常に Main Isolate 実行）。

## 3. `TurboTransformer`（Dio `BackgroundTransformer` 拡張）

単一チャンクの `ResponseBody` から不要なコピーを避けてバイト列を取得し、データ種別と `isolateThresholdBytes`（既定 24KiB、`0` は空以外の全対象ペイロードをオフロード、負値は `RangeError`）に応じて処理する。**空ボディ（0 byte）は閾値にかかわらず常に Main Isolate で解決する**（`options.responseDecoder != null` の `plain` / `json` も Main Isolate で `responseDecoder` を呼び出す）。

| `ResponseType` | 一次デコード仕様（既定: `responseDecoder == null`） | 空ボディ（0 byte・既定） | 閾値未満（Main Isolate） | 閾値以上（Worker Isolate） |
| :--- | :--- | :--- | :--- | :--- |
| **`stream`** | 消費なし（`ResponseBody` 維持；`mapper` 指定時は `ResponseBody` を直接渡す） | そのまま（or `mapper(ResponseBody)`） | Main で `O(1)`（or `mapper(ResponseBody)`） | オフロードしない（常に Main で `O(1)`、or `mapper(ResponseBody)`） |
| **`bytes`** | 生バイト配列のゼロコピー取得 | `Uint8List(0)`（or `mapper`） | Main で `O(1)`（＋`mapper`） | `mapper` 未指定時は Main で `O(1)`。指定時のみ Worker で `mapper` 実行 |
| **`plain`** | UTF-8 固定デコード（`charset` 無視・不正バイト列許容） | `''`（or `mapper('')`） | Main でデコード＋`mapper` | Worker でデコード＋`mapper` を一貫実行 |
| **`json`**（JSON 系 MIME） | 中間 `String` なしの厳格 UTF-8 固定 → JSON（`charset` 無視） | `null`（or `mapper(null)`） | Main でデコード＋`mapper` | Worker でデコード＋`mapper` を一貫実行 |
| **`json`**（非 JSON MIME / `Content-Type` 欠落） | `plain` と同様に UTF-8 固定デコード（`charset` 無視・不正バイト列許容） | `''`（or `mapper('')`） | Main でデコード＋`mapper` | Worker でデコード＋`mapper` を一貫実行 |

- **`Content-Type` 判定（Dio 標準準拠）**: `ResponseType.json` では、レスポンスヘッダ `content-type` 先頭値が Dio 標準 `Transformer.isJsonMimeType`（`application/json`、`text/json`、`*/*+json`）を満たす場合のみ JSON デコードし、それ以外（HTML エラー応答や `Content-Type` 欠落等）は `plain` 扱い（文字列）とする（空ヘッダリストでも例外を送出せず非 JSON 扱い）。
- **カスタム `responseDecoder`（`options.responseDecoder != null`）**:
  - **適用範囲**: `ResponseType.plain` / `ResponseType.json` のみに適用する（`ResponseType.stream` / `ResponseType.bytes` では Dio 標準通り呼び出さない）。
  - **実行 Isolate（Dio `FusedTransformer` 準拠）**: `ResponseDecoder` は Isolate 転送不可な `RequestOptions` / `ResponseBody` を受け取るため、ペイロードサイズ（`isolateThresholdBytes`）にかかわらず、一次デコードから `jsonDecode`・`mapper` まで **すべて Main Isolate で完結**させる（Worker Isolate へオフロードしない）。
  - **呼び出し・戻り値規約**: 空ボディ（0 byte）であっても `await options.responseDecoder!(bytes, options, responseBody..stream = const Stream.empty())` を呼び出す（呼び出し規約は Dio 標準準拠、同期 `String?` / 非同期 `Future<String?>` 双方対応）。
    - **`plain`**（または `json` かつ非 JSON MIME）: `responseDecoder` の戻り値（`String?`）をそのまま一次デコード結果とする（Dio 標準準拠。`mapper` 指定時は `mapper(decoded)` を返す。`responseDecoder` が `null` を返す場合、`TurboOptions.plain` の非 null `mapper(String)` 併用時は `TypeError` となる）。
    - **`json`**（JSON 系 MIME）: 戻り値が `null` または空文字 `''` の場合は JSON デコードを行わず空 JSON 応答と揃えて `null` に正規化し（Dio 標準では `''` をそのまま返却）、非空文字列の場合のみ `jsonDecode(decoded)` を実行する（`mapper` 指定時はその結果へ `mapper` を適用）。
- **ゼロコピー往復転送**: オフロード時は Dart Main ⇄ Worker Isolate 間で入力バイト列を `TransferableTypedData` によりゼロコピー転送し、一次デコードと `mapper` を同一 Worker 内で完結させて最終成果物のみを `Isolate.exit` でゼロコピー返却する。
- **並列数制限（`maxConcurrentIsolates`）**: FIFO セマフォで同時実行数を制限する。既定値は `max(2, Platform.numberOfProcessors - 2)`（UI / Raster 用に 2 コアを残しつつ最小 `2` を保証）とし、`1` 未満は `RangeError` をスローする。Worker 異常終了時も `finally` で確実にパーミットを解放する（セマフォ待機中のキャンセルには非対応）。

## 4. パフォーマンス計測（`dart:developer` Timeline）

- 非 Release ビルド（`dart.vm.product == false`）に限り、`TurboFetch.nativeFetch` / `transform` / `semaphoreWait` / `offload` / `isolateDecode` を `Timeline` へ記録する（URL・ヘッダ・ボディ等の機密情報は出力せず、全終了経路で確実に終了）。
