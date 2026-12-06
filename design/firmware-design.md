# ファームウェア設計 — PARATAP_LowResCam4x4

作成: 2026-12-06。一次情報調査（ESPAsyncWebServerフォーク、Arduino-ESP32 core 3.x API）に基づく設計。実装前の設計書であり、コードは未作成。

## 1. 構成

- ボード: ESP32-S3 SuperMini（Flash 4MB／PSRAM 2MB）
- フレームワーク: Arduino-ESP32 core 3.x
  - PlatformIO: `platform = espressif32 @ 8.0.0`（core 3.3.12同梱）で完全固定。無指定ではcore 4系へ進む恐れがあるため固定必須
- Web配信: ESP32Async/ESPAsyncWebServer @ 3.12.1 ＋ ESP32Async/AsyncTCP（版は組み合わせコンパイル確認後に固定。候補は3.6.1、実績の多い3.5.0へフォールバック可）
  - 原作者me-no-dev版は保守終了。ESP32Asyncフォークが現行保守ラインで、core 2.x／3.x対応が明記されている
  - 代替（標準WebServer＋Links2004 arduinoWebSockets 2.7.2）はフォールバックとして保持。同期処理でloop()依存が強く、走査との両立では非同期が有利
- mDNS: ESPmDNS、ホスト名 `cam4`（`cam4.local`）。名前解決はクライアントOS依存のためIP表示を併設
- Wi-Fi認証情報: 初版は `secrets.h` 分離＋.gitignore。公開・配布段階でNVS保存＋APフォールバックへ移行検討
  - WiFiManagerは2024-03-02のv2.0.17以降更新がなく、core 3.x動作未確認のため初版では採用しない

## 2. ピンマップ

| 信号 | GPIO | 備考 |
|---|---|---|
| SIG（マルチプレクサ共通端子） | GPIO4 | ADC1。220pF（0〜220pF選択、開始値220pF）＋1MΩプルダウン |
| S0〜S3 | GPIO5〜8 | S0がLSB |
| EN（E端子） | GPIO9 | 10kΩプルアップ（起動時全チャンネルOFF）。起動後にLow駆動 |

- ストラッピングピンGPIO0/3/45/46は使わない
- マルチプレクサ給電は3.3Vのみ（5V給電不可）

## 3. 走査と信号処理

- フレーム周期50ms（20fps）。照明フリッカー100Hz／120Hz両対応のため、50ms積分を基本とする
  - 実装: 30サブスキャンを1.667ms間隔で実行し、画素ごとに平均
  - PWM調光対策として100ms積分モード（10fps）を設定で切替可能にする
- 1サブスキャン: 16チャンネルを順次選択し、各チャンネルでアドレス設定→ダミーリード→15µs整定→`analogReadMilliVolts()` で読む
  - チャンネル予算は1.667ms÷16＝約104µs。`analogReadMilliVolts()` は第三者実測（ESP32無印）で約44µsで、ダミーリード分（約44µs）と整定15µsを加えると約103µsとなり予算ほぼ上限。ダミーリードは `analogRead()`（約43.5µs）でも同程度のため、サブスキャン数を減らす（積分時間は維持し平均回数を下げる）余地を残す。S3実機値は未確認で、診断ログに `micros()` 実測を入れて検証する
  - 起動時にダミー読みで校正ハンドル生成を温める
- ADC設定: `analogSetPinAttenuation(GPIO4, ADC_11db)`（ESP-IDF表記12dBに対応）、`analogReadResolution(12)` を明示
  - 実効上限約2.9V。2.9V以上を飽和フラグとする
- 較正:
  1. ダーク（遮光）16値
  2. フラット（均一光、目標2.2〜2.5V）16値
  3. 背景キャプチャ（セッション内保持）
  - ダーク／フラットはPreferences（NVS）へ保存。名前空間 `cam4cal`、キー `dark`／`flat`（float[16]＝64バイト）、バージョンキー `ver` を併記。読み込み時は `getBytesLength` で長さ検証
  - 補正値 = (生値 − ダーク) ÷ (フラット − ダーク) × フラット平均。フラット取得時はプレートごとに再較正する
- 出力モード: 生値／背景差分。重心・移動方向は背景差分の重心速度符号で判定

## 4. Web配信

- HTTP `GET /`: UIページ（Canvas描画、補間なし4×4ブロック表示を必須併設、補間表示は任意切替）
- WebSocket `/ws`: 20fpsでJSON配信
  - ペイロード案: `{"t":<ms>,"v":[16値],"sat":[飽和フラグ16],"mode":"raw|diff"}`
  - 送信は `ws.textAll()`。`ws.cleanupClients()` をloop()で1秒に1回実行
  - コールバックはasync_tcpタスク上で実行されるため、較正・設定変更はフラグ経由でloop側へ渡す
- 受信コマンド（WebSocketテキスト、単一フレーム完結を確認して処理）:
  - `dark` / `flat` / `bg`: 較正キャプチャ
  - `mode raw|diff`: 出力モード切替
  - `integ 50|100`: 積分時間切替
  - `atten`: 減衰切替（飽和対策の実測用）
- セキュリティ: LAN内限定、ポート開放なし。トークン付与は配布段階で検討（現行APIは `AsyncAuthenticationMiddleware`）

## 5. 診断ログ（初版から組み込む）

シリアルへ周期出力する:

- 起動バナー: ファームウェア版数、ビルド日時、個体識別
- フレーム実測周期、サブスキャン所要時間、ADC読み取り所要時間
- 画素ごとの生値レンジ、飽和画素数
- Wi-Fi接続状態、IPアドレス、mDNS成否
- 較正値の読み込み成否（NVS長さ検証結果）

## 6. 未確認事項（実装・実機で解消）

- ESPAsyncWebServer 3.12.1＋AsyncTCP 3.6.1の組み合わせコンパイル可否（不可ならAsyncTCP 3.5.0）
- 公式platform 8.0.0経由での組み合わせ実績
- `analogReadMilliVolts()` のS3実機所要時間、戻り値型（core版による差異）
- ESP32-S3のADCデフォルト解像度（12bit明示で回避）
- `MDNS.addService` の引数形式（コア付属例に合わせる）
- textAll送信キュー満杯時の挙動
- 参照スケッチ（調査レポート§5）のコンパイル可否は、本設計で置き換えるため対象外とする

## 7. 実装順序（提案）

1. PlatformIOプロジェクト雛形（版固定、secrets.h分離、診断ログ、起動バナー）
2. 走査のみ（シリアルへ16値出力、タイミング実測）
3. 較正（ダーク／フラット／背景、NVS保存）
4. Web配信（HTTP UI＋WebSocket）
5. 実機確認を様式A／Bで実施（ゴースト残留1%未満、フリッカー、飽和、角度応答）
