# ネイティブ層共通仕様および通信ブリッジ仕様

> 通信方式の比較背景は [`docs/design-rationale.md`](../../docs/design-rationale.md)、各 OS 固有仕様は [`android`](android-native-layer.md) / [`darwin`](darwin-native-layer.md) / [`windows`](windows-native-layer.md) / [`linux`](linux-native-layer.md) を参照。

> [!NOTE]
> **共通契約の実装適合状況（移行中）**: 本仕様の共通契約硬化分（§1〜§5）は **Android（`OkHttp3` / `Cronet`）・Windows（`WinHTTP`）・Linux（`libcurl`）へ適用済み**、**iOS / macOS（Darwin `URLSession`）のみ未適用（適用残件；詳細は [`darwin-native-layer.md`](darwin-native-layer.md) 冒頭注記を参照）** である。Darwin の適用完了をもって本注記を削除する。

## 1. 通信ブリッジ契約（Pigeon）

- スキーマ定義・生成設定の正本は [`pigeons/messages.dart`](../../pigeons/messages.dart)。非同期 Host API により、結合済み生バイト配列（`Uint8List`）を 1 リクエスト 1 往復で返却する。
- レスポンスヘッダは小文字キーの複数値リストで返却し（単一文字列も許容）、トレーラは通常ヘッダへ混入させない。チャネル返却前にキー・値および `statusMessage` が有効な UTF-8 かつ埋め込み NUL を含まないことを保証する（不正バイト／孤立サロゲート・埋め込み NUL は除去または `U+FFFD` へ置換）。`statusMessage` は HTTP 応答の reason phrase、英語固定テキスト、または空文字 `""` とし、OS ロケール依存の翻訳フォールバックを用いない。
- `allowBadCertificates` はローカル検証用（既定 `false`、Android Cronet 非サポート）。ネイティブ側クライアント設定への移行に伴い非推奨（`@Deprecated`・廃止予定）。
- `cancelRequest(requestId)` は指定 `requestId` に一致する実行中リクエストを即座に中断する（未知・完了済み・空文字の `requestId` は no-op。全リクエスト一括破棄は Engine デタッチ時のシャットダウン、または Dart 側 `close(force: true)` による個別キャンセルで実行）。

## 2. 全プラットフォーム共通の不変条件

### 2.1 3 層責務分離

- `FlutterTurboFetchPlugin`: Flutter Engine / Pigeon ブリッジとプラットフォーム要件に応じたスレッド安全な結果返却のみ（HTTP ライブラリ非依存）。
- `TurboHttpExecutor`: 実行中リクエスト管理、事前検証、非同期一括受信、共通エラーコード分類。
- `TurboClientManager` / `TurboSessionManager`: HTTP/2 共有クライアント／セッションの遅延生成と寿命管理。

### 2.2 ライフサイクル・シャットダウン・キャンセル・1 回限り完了

- **不可逆ステートマシン**: 全 OS で `TurboHttpExecutor` は `Active → ShuttingDown → Shutdown` の不可逆遷移とする（同一プラグインインスタンスの再アタッチが発生し得るプラットフォームでは、Plugin 層で新 `TurboHttpExecutor` へ切り替えて共有クライアントを引き継ぐ）。
- **1 回限り完了保証（全経路）**: 非同期タスク開始前に同期的に管理表へ登録し、正常・エラー・キャンセル・シャットダウン・例外経路（未開始・キュー滞留中・スレッド起動／確保失敗含む）のすべてにおいて資源解放後にコールバックを **ちょうど 1 回** 呼び出す（シャットダウン中断は `cancel`、起動・確保失敗は `unknown`）。
- **並行 `Shutdown()` 完了待機と再入安全性**: 外部スレッドから並行呼び出しされたすべての `Shutdown()` は、進行中リクエストおよび内部ワーカー／イベントループの停止完了を待機してから復帰する（UAF 防止；GC 管理ランタイムの Android Cronet のみ、進行中完了通知の待機後に native 終端完了を待って内部 Executor を非同期解放する）。完了コールバックおよび構成フックは内部ロック外で呼び出し、コールバック・フック・内部イベントループ／非同期コールバックスレッド自身からの直接再入 `Shutdown()` でもデッドロックや自スレッド `join` を起こさない。
  - **直接再入時の完了待機例外**: 全 OS とも、完了コールバックおよび構成フック（C++ 系では内部イベントループ／非同期コールバックスレッドを含む）からの直接再入 `Shutdown()` 時に限り、自スレッドでの完了待機をスキップして停止要求のみ立てて復帰する（デッドロック・自スレッド `join` 回避）。手動資源管理の C++ 系 OS（Windows / Linux）では、最終 teardown と資源解放を外部スレッドからの `Shutdown()` または Plugin / Executor 破棄時に完了させる前提とし、破棄はコールバック／ワーカースレッド外で行う。
  - **非サポート再入境界（ホスト責務）**: ホストが組み込んだネットワーク内部コールバック（OkHttp `Interceptor` / `EventListener`、Darwin `URLProtocol` / `handleAuthenticationChallenge` 等）からの同期デタッチ／`Shutdown()` 呼び出し、およびコールバック・フック内から別スレッドを生成して同期 `join` しながら `Shutdown()` を呼ぶ間接再入は非サポートとする。
- **`requestId` 重複時の意味論**: 実行中に同一 `requestId` が重複投入された場合も全エントリを単一の管理構造で追跡し、`cancelRequest(requestId)` および `Shutdown()` の双方で一致する **全件** をキャンセルする（完了時は参照一致で自身のみ除去し、後続エントリを誤削除しない）。
- **Engine デタッチ／Plugin 破棄時の解放**: 全 OS 共通で Host API 登録を解除（`null` / `nullptr` 設定）し、その Engine が発行した実行中リクエストを一括キャンセルする。通信クライアント本体の寿命（プロセス寿命の単一保持か、破棄時解放・自動復帰か）は各 OS の流儀に従う。

### 2.3 開始前評価順と事前検証の統一基準

実行開始前は必ず **シャットダウン進行中・完了済み判定（`cancel`） → 事前検証（`connectionError`） → エンジン非サポート設定判定（`unknown`） → アクティブ登録 → 実行開始前キャンセル確認（`cancel`） → 構成フック／セッション生成** の順に評価する。アクティブ登録前段階で終了した場合は登録せず、登録後でもフック・セッション生成前にキャンセルされた場合は登録解除のうえ構成フック実行・不可逆ロック・セッション生成を行わず `cancel` を返却する。

- **`requestId`**: 非空文字列のみ許容（空文字 `""` は `connectionError`）。
- **HTTP メソッド**: 非空、前後空白トリムなし、RFC 9110 `tchar`（英数字および `!#$%&'*+-.^_`|~`）のみ許容。比較・送信時は ASCII 大文字へ正規化する。
- **URL**:
  - 非空、制御文字および空白（`<= 0x20` / `0x7F`）を禁止。
  - スキームは `http` / `https`（大小無視）のみ許容（`ws://` / `wss://` 等の暗黙変換も禁止）。
  - ホスト必須（ASCII のみ許容；IDN は Punycode 変換済みとする）。不正ホスト文字・不正 IPv4（例: `999.999.999.999`、および省略形 `127.1`・単一整数・先行ゼロ `0177.0.0.1`・16 進 `0x7f.0.0.1` 等の代替表記含む）・不正 IPv6 リテラル・空ポート（`http://host:/`）・範囲外ポート（`0` または `> 65535`）を拒否。
  - **`userinfo`（authority 部の `@`）は初期リクエスト URL の事前検証で全 OS 拒否（`connectionError`）**（認証は `Authorization` ヘッダを使用；リダイレクト先 `Location` の `userinfo` は §2.5 / §6 に従い OS 既定に委譲）。エラーメッセージへ `userinfo` を含む生 URL を出力しない。
  - **`#fragment` は全 OS で除去して送信**する。
- **リクエストヘッダ**:
  - `null` キーまたは `null` 値のエントリはスキップ。
  - ヘッダ名: 非空、RFC 9110 `tchar` のみ許容（`:` や区切り文字禁止）。
  - ヘッダ値: **印字可能 ASCII（`0x20..0x7E`）および HTAB（`0x09`）のみ許容**（その他 C0 制御文字・DEL `0x7F`・非 ASCII `>= 0x80` は拒否；RFC 9110 `obs-text` より厳格なため Darwin 適用時の公開 `docs/` 横断反映で明記する）。
  - 大小違い重複キーは統合せず各エントリを OS へ渡す。空値ヘッダ（`""`）は削除扱いせず空値として送信する。特殊ヘッダ（`Host` / `Content-Length` / `Transfer-Encoding` / `Connection` 等）の独自禁止リストは持たず OS 標準クライアントへ委譲する。
- **`GET` / `HEAD` ボディ**: 空ボディ（`null` または 0 バイト）は許容し、**1 バイト以上の非空ボディは全 OS で事前検証により `connectionError` 拒否**する（Dart `IOHttpClientAdapter` との差分は公開 `docs/` へ明記）。

### 2.4 `maxResponseBytes` の 2 段階フェイルセーフ検証と事前確保上限

- **レスポンスボディのみを対象**とし（レスポンスヘッダ総量は対象外）、未指定（`null`）は無制限、負値は `0` に正規化する（`0` は上限 0 バイト＝空ボディのみ許容、1 バイトでも超過すればエラー）。
- **第 1 段（`Content-Length` 事前検証）**:
  - 除外対象（ボディなし／中間応答）：**`HEAD` リクエスト、`1xx`、`204`、`304`、リダイレクト中間応答、認証中間応答（`401` / `407`）**（加えて Android Cronet の非追従 3xx は空ボディ返却のため第 1 段非評価；§6 参照）。
  - リダイレクト追従有効時の `Location` なし最終 `3xx` は、最終応答確定時点で第 1 段を必ず評価する（延期したまま終了させない）。
  - HTTP/1.1・HTTP/2 のトレーラはヘッダ収集および第 1 段検証の対象外とする。
  - 不正値（非数値・負値・カンマ区切り・オーバーフロー）および値が不一致の重複 `Content-Length` は事前検証の宣言長として採用せず、第 2 段の実データ量検証で確実に上限を強制する。
  - 透過解凍後も元の `Content-Encoding` / `Content-Length` が残存する OS では、`Content-Encoding` の有無にかかわらず残存する `Content-Length` 宣言値（圧縮後サイズ）で第 1 段を判定する。
- **第 2 段（実データ量検証）**: 透過解凍後のアプリ受領バイト数ベースで検証し、超過時は切り詰めず `maxResponseBytesExceeded` を返却する（ストリーム読み出し OS は検知時点で即時中断、Darwin は一括完了型タスクのため受領後に事後検証）。エラーメッセージには **上限値と観測値（宣言長または実読み出し量）** を必ず含める。
- **事前確保上限（OOM 防御）**: 未信頼の `Content-Length` 申告値のみを根拠に大容量バッファを事前確保しない（動的成長、または単一読み出しチャンク相当の小上限以下に抑制する）。

### 2.5 リダイレクト安全性・既定状態・構成フック境界

- **リダイレクト共通保証と OS 委譲**: 追従時は非 `http` / `https` スキームへ追従しないこと（フェイルクローズ）、**`307` / `308` でのリクエストボディ再送**、および **非追従時の `3xx` 返却** を全 OS で保証する。非 `http` / `https` 追従停止時の返却形式（`connectionError` か元 `3xx` 返却か）・リダイレクト先 `userinfo` の扱い・最大回数・HTTPS→HTTP ダウングレード・クロスオリジン `Authorization` 転送・`301`/`302`/`303` のメソッド書換細目は OS 標準既定に委ね、§6 差分表に明記する。
- **既定状態（ステートレス統一）**: 全 OS 既定で HTTP キャッシュ無効・**自動 Cookie 保存／送信無効**・暗黙認証ストア無効とし、プロキシのみ OS／環境既定に従う。
- **構成フック境界と登録不可逆性**:
  - 登録 API は初回クライアント／セッション生成成功でプロセス寿命の不可逆ロックへ遷移し、以後の再登録は失敗させる（生成失敗時は未ロックのまま再試行可能とし、同一初期化試行へ同時到達した並行リクエストにはその試行の失敗を共有返却して後続の新規リクエストから再試行可能とする；途中入れ替え非サポート）。フック実行中からの再入登録もデッドロックせず不可逆エラーで拒否し、フック内からの再入生成もデッドロックさせない。
  - プラグインがフック後に必ず再強制する不変条件（スキーム制限、非追従指定、明示タイムアウト、内部コールバック等）とホスト責務の境界を各 OS 仕様および公開 API に明記する。

## 3. 共通テストケース表

全 5 実装の単体テストで、以下の共通ケース表を満たすこと（Darwin については冒頭注記の適用完了をもって全件適合とする）。

### 3.1 事前検証テストベクタ

| カテゴリ | テスト入力例 | 期待結果 | 備考 |
| :--- | :--- | :--- | :--- |
| **`requestId`** | `""`（空文字） | `connectionError` | 全件衝突防止（`cancelRequest("")` は no-op） |
| **HTTP メソッド** | `""`, `" GET"`, `"GET "`, `"G T"`, `"GET\r\n"`, `"G:T"`, `"G(T)"`, `"GÉ"` | `connectionError` | 前後空白トリムなし・厳密 `tchar` |
| **HTTP メソッド（正常）** | `"get"`, `"CUSTOM-METHOD_1"` | 正常（大文字化） | 有効 `tchar` トークン |
| **URL スキーム** | `""`, `"ftp://example.com"`, `"file:///etc/passwd"`, `"ws://example.com"`, `"wss://example.com"` | `connectionError` | `http`/`https` 以外の暗黙変換禁止含む |
| **URL 構造・ホスト・ポート** | `"https://"`, `"https:///path"`, `"https://example.com:/"`, `"https://example.com:0/"`, `"https://example.com:65536/"`, `"https://999.999.999.999/"`, `"https://127.1/"`, `"https://0177.0.0.1/"`, `"https://0x7f.0.0.1/"`, `"https://[not-ipv6]/"`, `"https://ex ample.com/"`, `"https://example.com/\r\n"` | `connectionError` | ホスト必須・不正/代替 IPv4・不正 IPv6・制御文字/SP 禁止・ポート `1..65535` |
| **URL `userinfo`** | `"https://user:pass@example.com/"`, `"https://user@example.com/"` | `connectionError` | 全 OS 拒否・エラー文への認証情報出力禁止 |
| **URL `#fragment`（正常）** | `"https://example.com/a?b=1#sec"` | 正常（`#sec` 除去送信） | リクエストターゲットへ `#` 以降を含めない |
| **ヘッダ名** | `""`, `"X Foo"`, `"X:Foo"`, `":path"`, `"X(Foo)"`, `"X\r\n"`, `"X-日本語"` | `connectionError` | 厳密 `tchar` のみ |
| **ヘッダ値** | `"a\r\nb"`, `"a\nb"`, `"a\0b"`, `"a\x01b"`, `"a\x7fb"`, `"日本語"` | `connectionError` | 印字可能 ASCII + HTAB のみ |
| **ヘッダ値（正常）** | `""`（空値）, `"a\tb"`（HTAB 含む） | 正常（空値も送信） | 削除扱いせず空値ヘッダとして送信 |
| **`GET` / `HEAD` ボディ** | `GET` + `[1]`, `HEAD` + `[1]` | `connectionError` | 非空ボディは事前拒否 |
| **`GET` / `HEAD` 空ボディ（正常）** | `GET` + `null`, `GET` + `[]`, `HEAD` + `[]` | 正常 | 空ボディはボディなしと同義 |

### 3.2 `maxResponseBytes` 共通境界ケース

| ケース | 条件 | 期待結果 |
| :--- | :--- | :--- |
| **負値・`0` 境界** | `maxResponseBytes = -1` または `0`＋空ボディ / 1 バイトボディ | 空ボディは成功、1 バイトで `maxResponseBytesExceeded` |
| **除外応答（`HEAD` / `204` / `304` / `1xx`）** | `Content-Length > maxResponseBytes` かつ実ボディ 0 バイト | 第 1 段を除外し正常完了 |
| **中間応答（リダイレクト / `401` / `407`）** | 中間応答の `Content-Length > maxResponseBytes`、最終応答は上限内 | 第 1 段を除外し最終応答で正常完了 |
| **`Location` なし最終 `3xx`** | `followRedirects = true`、最終 `3xx` の `Content-Length > maxResponseBytes` | 最終応答確定時に第 1 段で `maxResponseBytesExceeded` |
| **重複不一致 / 不正 `Content-Length`** | `"10"` と `"20"` の重複、または `"abc"` / `"-5"` / `"10, 10"` | 事前検証スキップし、第 2 段実データ量で判定 |
| **トレーラ `Content-Length`** | チャンク／HTTP/2 トレーラに `Content-Length > maxResponseBytes` | 無視（ヘッダ混入・超過誤検知しない） |
| **過大宣言長＋未指定上限** | `maxResponseBytes = null`、`Content-Length: 64MiB`・実ボディ数バイト | 大容量事前確保せず正常完了 |

### 3.3 ライフサイクル・優先順位・構成フック確認項目

| カテゴリ | 確認シナリオ | 期待結果 |
| :--- | :--- | :--- |
| **シャットダウン最優先** | `Shutdown()` 実行中／完了後に不正パラメータまたは通常リクエストを投入 | 事前検証・フック・セッション生成を行わず `cancel` を 1 回返却 |
| **重複 `requestId`** | 同一 `requestId` で複数リクエストを並行実行中に `cancelRequest(id)` または `Shutdown()` | 一致する全件をキャンセル（完了時は参照一致で自身のみ除去） |
| **開始前キャンセル** | アクティブ登録後・構成フック／セッション生成前にキャンセル到達 | 構成フック実行・不可逆ロック・セッション生成を行わず `cancel` を返却 |
| **構成フック／初期化失敗** | 初回初期化が失敗した後に再登録・後続リクエストを実行 | 初期化中・フック実行中の並行／再入登録は不可逆エラー、失敗後は未ロックへ戻り再登録・再試行可能 |
| **並行・再入 `Shutdown()`** | 外部スレッド並行 `Shutdown()`、およびコールバック／フックからの直接再入 `Shutdown()` | 外部呼び出しは停止完了を待機、直接再入はデッドロック・自スレッド `join` せず復帰 |
| **複合状態の優先順位** | `maxResponseBytesExceeded`・独自タイマー発火（採用 OS のみ）・`cancel`・標準タイムアウトが競合 | §5.1 の単一優先順位に従い経路非依存で確定 |

## 4. フェーズタイマー意味論

3 フェーズ（`connectTimeoutMs` / `sendTimeoutMs` / `receiveTimeoutMs`）は、以下を共通契約とする。

- **`0` / 負値の意味論**: 全 OS・全フェーズで **アプリ側独自タイマーおよび明示設定可能な OS／ライブラリ既定タイマーを無効化** する（OS 仕様上無制限化できない制約や、フック設定温存のため意図的に据え置く OS 既定タイマーは §6 差分表へ明記）。
- **`null`（未指定）の意味論**: リクエスト単位の上書きを行わず、各 OS／セッション既定（フック設定含む）を継承する。
- **フェーズ分類と武装原則**:
  - `connectionTimeout`: DNS 解決・TCP 接続確立・TLS ハンドシェイク。接続未確立かつ `connectTimeoutMs` 有効時は後段タイマーの誤発火を抑止しつつ、`receiveTimeoutMs < connectTimeoutMs` でも回収遅延を起こさない。
  - `sendTimeout`: リクエストボディ送信中（小ボディを含む非空ボディ送信時に武装）。
  - `receiveTimeout`: レスポンスヘッダ待機（TTFB）およびボディ受信中（ボディなしリクエストでもヘッダ待機が無期限ハングせず `receiveTimeoutMs` で中断・分類されること）。
  - リダイレクト追従時（次ホップ接続・`307`/`308` ボディ再送）にもフェーズとタイマーを再武装する（OS 標準 API の構造制約により分類が合流する点は §6 差分表へ明記）。独自タイマー採用 OS では OS 標準タイマーを上限保証の妨げにならないよう延長または補助扱いとする。

## 5. 共通エラーコード体系と優先順位

### 5.1 経路非依存の評価優先順位

実行開始前は §2.3 の評価順に従う。実行中・完了時に複合状態が重なった場合は、経路非依存に以下の単一順位で評価する：

**`maxResponseBytesExceeded` → 独自フェーズタイマー発火済み（採用 OS のみ） → `cancel` → OS／ライブラリ標準タイムアウト → 通信・証明書エラー → `unknown`（構成フック失敗・コールバック例外含む）**

- キャンセル要求（`cancelRequest` / `Shutdown`）後は、OS／ライブラリ側のキャンセル完了通知到達前に届いた後続コールバック・リダイレクト追従・応答処理を進行させず、すでに確定済みの上位優先状態（`maxResponseBytesExceeded`・発火済み独自タイマー・確定済み非追従応答）を除き即座に `cancel` を優先確定する。

> ※独自タイマー非採用 OS（OkHttp3 / WinHTTP）では `cancel` が標準タイムアウトより優先する。Darwin は一括完了型タスクのため、未タイムアウト・未キャンセルでエラーなしの正常応答を受領した後に `maxResponseBytesExceeded` を評価する。

### 5.2 共通コード写像原則

各 OS 固有エラー表は以下の原則に従って写像する。

| 共通エラーコード | 対応する `DioExceptionType` | 写像原則・発生契機 |
| :--- | :--- | :--- |
| `cancel` | `DioExceptionType.cancel` | `cancelRequest`、シャットダウン（進行中・完了後要求含む）、通信中断 |
| `connectionTimeout` | `DioExceptionType.connectionTimeout` | DNS / TCP 接続確立 / TLS ハンドシェイクのタイムアウト |
| `sendTimeout` | `DioExceptionType.sendTimeout` | リクエストボディ送信中のタイムアウト |
| `receiveTimeout` | `DioExceptionType.receiveTimeout` | レスポンスヘッダ待機（TTFB）・ボディ受信中のタイムアウト |
| `badCertificate` | `DioExceptionType.badCertificate` | SSL/TLS 証明書検証失敗・証明書ピンニング不一致・OCSP / mTLS 証明書エラー |
| `maxResponseBytesExceeded` | `DioExceptionType.unknown` | `maxResponseBytes` 上限超過（上限値と観測値をメッセージに明記） |
| `connectionError` | `DioExceptionType.connectionError` | 名前解決・接続拒否・到達不能・途中切断（EOF/RST/HTTP/2 リセット等）・プロキシ接続失敗・プロトコル異常・リダイレクト異常・事前検証失敗 |
| `unknown` | `DioExceptionType.unknown` | 非サポート設定・構成フック失敗・クライアント／エンジン初期化失敗・コールバック例外・その他未分類エラー |

## 6. プラットフォーム差分サマリー

OS 固有の制約・既定挙動の差分一覧（全 OS 共通のステートレス既定＝キャッシュ・Cookie・認証ストア無効、および `307`/`308` ボディ再送保証は §2.5 参照。リダイレクト先 `userinfo` の扱いは OS 既定委譲とし、Android Cronet のみ `connectionError` で遮断）。

> **正本優先関係**: OS 固有仕様の詳細な正本は各 `<platform>-native-layer.md` とし、本表は横断比較用サマリーとして扱う（記述が食い違った場合は各 OS 仕様を優先する。OS 横断の既定比較項目のみ本表に集約する）。

| プラットフォーム | リダイレクト差分（最大回数 / HTTPS→HTTP / `Authorization` / 非 HTTP/S 追従停止時 / 非追従・メソッド） | タイムアウト既定・構造制約 | 公開 API・再強制境界 | プロキシ既定 | クライアント寿命 / 上限検証 / ヘッダ制約 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Android (OkHttp3)** | 20 回 / 許可 / クロスオリジン除去 / 元 3xx 返却 / 非追従は 3xx 本文あり | `null` はベース既定（10s）継承。ソケット I/O アイドル（`<=0` は `0`=無制限） | `FlutterTurboFetchOkHttp.setClientFactory`。派生でリダイレクト・明示タイムアウト・`EventListener.Factory` 透過ラップ・非推奨 TLS を再上書き | OS プロキシ | プロセス寿命 / ストリーム即時中断 / 透過展開時 `content-encoding` 除去 |
| **Android (Cronet)** | 20 回 / 許可 / Chromium 既定 / `connectionError`（リダイレクト先 `userinfo` も `connectionError` 遮断） / **非追従は 3xx 空ボディ（第 1 段非評価）** | 独自タイマー（接続/送信＝経過、受信＝無通信アイドル、`null`/`<=0` 無効）。ボディなし `connect` 未指定時は `receive` 事前武装、ボディあり `connect` 未指定時は `send`（未指定なら `receive`）事前武装、小ボディ供給完了後は `receive` 優先（`receive` 未指定時のみ `send` 維持） | `FlutterTurboFetchCronet.setEngineFactory`。生成後エンジンへの後付け上書きなし（ホスト責務） | OS プロキシ | プロセス寿命 / ストリーム即時中断 / 非空ボディ時 `Content-Type` 必須・透過展開時元ヘッダ残存あり |
| **iOS / macOS (`URLSession`)** | 20 回 / 許可 / CFNetwork 既定 / 元 3xx 返却 / 非追従は 3xx 本文あり | 独自経過タイマー（正値のみ有効、リダイレクト追従時はホップ単位で再武装）＋ **セッション既定（既定 60s、フック設定継承、無制限化不可・指定最大値が既定超の場合のみ延長）**。ボディなし時は `connectTimeoutMs` 指定で接続保護優先（TTFB 待ちは `countOfBytesSent == 0` 制約により `connectionTimeout` 合流、未指定時は `receiveTimeoutMs` で中断） | `FlutterTurboFetchPlugin.setSessionFactory`。`ephemeral` インプレース構成＋認証委譲（Session/デリゲート/スキーム制限を保護） | OS プロキシ | プロセス寿命 / 完了後に事後 2 段階検証（第 1 段は `Content-Length` 厳密パース、透過展開時元ヘッダ残存あり） / **複数 `Set-Cookie` カンマ結合（CFNetwork 制約）** |
| **Windows (`WinHTTP`)** | 10 回 / **ダウングレード禁止** / クロスオリジン未除去 / `connectionError` / 非追従は 3xx 本文あり | WinHTTP 標準（`null` は 60s/30s 継承、`<=0` は `0`=無制限）。`connect` は Resolve+Connect 双方、`receive` はソケット受信アイドルである `WINHTTP_OPTION_RECEIVE_TIMEOUT` のみ適用（ヘッダ総期限 `RECEIVE_RESPONSE_TIMEOUT` 既定 90s はフック設定温存のため意図的に上書きせず OS 既定／フック委譲とするため、`receiveTimeoutMs <= 0` または `> 90s` でもヘッダ総期限 90s は残る）。自動リダイレクト次ホップは `receiveTimeout` 合流（`307`/`308` 再送ループ内の再接続・送信は各フェーズ分類） | `FlutterTurboFetchWinHttpSetSessionConfigurator` / `SetRequestConfigurator`。非同期セッション（`WINHTTP_FLAG_ASYNC`）。フック前に既定で `WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH` を適用し、フック後に `WINHTTP_OPTION_DISABLE_FEATURE`（`WINHTTP_DISABLE_COOKIES`＋非追従時 `WINHTTP_DISABLE_REDIRECTS` を占有上書き）・明示タイムアウト・非推奨 TLS・内部ステータスコールバック／コンテキストを上書き | OS 自動プロキシ（`WinHttpOpen` 失敗時のみ既定フォールバック） | Plugin 破棄時解放 / ストリーム即時中断 / 接続キャッシュ有界管理 |
| **Linux (`libcurl`)** | 20 回 / 許可 / libcurl 既定（7.58+ 除去） / `connectionError` / 非追従は 3xx 本文あり（`PUT`/`PATCH`/`DELETE` の 303 は `CUSTOMREQUEST` 維持） | 接続＝経過（`null` は 300s 既定／フック継承、`<=0` は独自タイマー無効＋`CURLOPT_CONNECTTIMEOUT_MS=0L` でフック値リセット；libcurl 仕様上 300s 既定制約は残る）、送受信＝独自無通信アイドル（正値のみ有効） | `flutter_turbo_fetch_curl_set_request_configurator`。フック後にスキーム制限・`FOLLOWLOCATION`・`NOSIGNAL`・接続タイムアウト・内部コールバックを上書き（`CURLM*` 非露出） | 環境変数プロキシ | Plugin 破棄時解放（接続キャッシュ有界管理） / ストリーム即時中断 / `HEADERFUNCTION` ステートでトレーラ分離・透過展開時元ヘッダ残存あり |
