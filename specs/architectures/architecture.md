# 全体アーキテクチャ仕様

> 設計背景・ボトルネック分析・既存パッケージ比較は [`docs/design-rationale.md`](../../docs/design-rationale.md) を参照。

## 1. 対象プラットフォーム & 技術スタック

| プラットフォーム | 最小動作要件 | ネイティブ技術スタック |
| :--- | :--- | :--- |
| **Android** | `minSdk = 24`（Android 7.0+） | Kotlin, `OkHttp3`（既定） / `Cronet`（ビルド時切替） |
| **iOS / macOS** | iOS `13.0+` / macOS `10.15+`（`sharedDarwinSource: true`、CocoaPods / SPM） | Swift, `URLSession` |
| **Windows** | Windows 10 1809（Build 17763）以降（64-bit: x64 / ARM64） | C++17, `WinHTTP` |
| **Linux** | Ubuntu 20.04+ / Debian 11+ / glibc 2.31+（64-bit: x64 / ARM64） | C++17, `libcurl` |
| **Web** | 非サポート（`UnsupportedError`） | — |

- **Dart / Flutter**: Flutter `>=3.24.0`, Dart `^3.5.0`, `dio: ^5.4.0`（正本: [`pubspec.yaml`](../../pubspec.yaml)）
- **通信ブリッジ**: `pigeon`（正本: [`pigeons/messages.dart`](../../pigeons/messages.dart)）

## 2. 一気通貫パイプラインと責務境界

```text
[ネイティブ層: FlutterTurboFetchPlugin / TurboHttpExecutor / TurboClientManager or TurboSessionManager]
  ├─ OS バックグラウンドで HTTP/2 多重化（交渉時・HTTP/1.1 自動フォールバック）・TLS 復号・チャンク結合を完結
  ├─ maxResponseBytes 超過時は切り詰めずエラー返却（ストリーム読み出し時は即時中断；Darwin は一括受領後に事後検証）
  └─ 完成した単一の生バイト配列 (Uint8List) を 1 リクエスト 1 往復で Dart へ返却
        │ (Pigeon: 1 リクエスト 1 回の単一コピー)
        ▼
[Dart Adapter 層: TurboHttpAdapter] → 単一チャンクストリームの ResponseBody へラップ
        │
        ▼
[Dart Transform 層: TurboTransformer + TurboOptions]
  ├─ stream（mapper 併用時は ResponseBody を Main で同期適用） / mapper なし bytes: Main Isolate で O(1) 解決（空ボディは常に Main で解決）
  ├─ 閾値未満（plain / json / mapper あり bytes）、および plain / json で responseDecoder 指定時: Main Isolate で一次デコード＋mapper 実行
  └─ 閾値以上: セマフォ制御下の単発 Worker Isolate へゼロコピー転送
       → 一次デコード（plain / 中間文字列なし JSON）+ mapper 後処理 → ゼロコピー返却
```

> **ゼロコピーの適用範囲**: Native → Dart 間は Pigeon による 1 リクエスト 1 回の単一コピーが発生し、`O(1)` ゼロコピーは Dart Main ⇄ Worker Isolate 往復（`TransferableTypedData` / `Isolate.exit`）を指す。

## 3. 設計上の絶対原則（アンチパターン防止）

1. **ネイティブ層でのデータパース禁止**: ネイティブは生バイト配列（`Uint8List`）の一括結合・返却に徹し、JSON パース等の加工を行わない。
2. **チャンク毎の Dart 転送禁止**: 途中チャンクを細切れに送らず、OS 側で受信完了まで結合して 1 リクエストにつき 1 回のみ返却する。
3. **常駐ワーカープールの禁止**: コピー転送を伴う常駐ワーカープールを避け、単発 Worker Isolate によるゼロコピー往復転送を採用する。
