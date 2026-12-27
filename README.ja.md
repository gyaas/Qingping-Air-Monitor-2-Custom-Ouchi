# Qingping Air Monitor 2 Custom-Ouchi

Qingping Air Monitor 2（CGS2）のホーム画面を、ファームウェアを
書き換えずに自作画面へ差し替える一式です。純正アプリは画面なし
（`-platform offscreen`）で裏稼働を続けるため、センサー、天気、
アラーム、公式アプリはそのまま使えます。カスタム画面は手動で
起動し、再起動すれば純正画面に戻ります。

English documentation: [README.md](README.md)

> **自己責任で使ってください。** 個人の独立したプロジェクトで、
> 機器メーカーとは無関係です。AIの支援を受けて開発しました。
> 何をしてもらっても構いませんが、作者は一切責任を負いません。

<p align="center">
  <img src="screenshots/main.png" width="360" alt="メイン画面">
</p>

<p align="center">
  <img src="screenshots/video.png" width="170" alt="動画ページ">
  <img src="screenshots/tv.png" width="170" alt="テレビページ">
  <img src="screenshots/devices.png" width="170" alt="機器ページ">
  <img src="screenshots/settings.png" width="170" alt="設定画面">
  <img src="screenshots/experiment.png" width="170" alt="実験画面">
</p>

動画ページとテレビページの映像部分はカラーバーで上書きし、
機器ラベルは一般名に置き換えています。

## できること

ページはテレビ／動画／メイン／機器の4ページで、左右スワイプで
切り替えます。設定画面はメイン画面の日付枠タップ、実験画面は
カレンダーの長押しで開きます。

- **メイン**：天気、都市名、外気温、AQI、UV、祝日名付きの日付、
  全桁同じ大きさのHH:MM:SS時計、公式の評価色に合わせた
  しきい値バー付きセンサー7項目。天気枠タップで選択中のAI
  （MuseまたはGemini）と音声通話を開始・終了し、天気アイコンの
  長押しでAIを切り替えます。
- **動画**：RTSP、MJPEG、Direct H.264、WebRTC、WHEP、HLS、DASH、
  SRT、RTMPの再生とチャンネル別音量。チャンネルは
  `settings.json` の `url1` から `url12` で設定します。
- **テレビ**：設定した映像1件と、レコーダーのリモコン、
  音量スライダー。
- **機器**：エアコン（赤外線リモコン経由）、スマート照明
  ブリッジと照明同期ボックス、テレビ・レコーダー、
  ビデオスイッチャー、スマートプラグ、サウンドバーを、機器側
  `credentials.json` の機器一覧から自動生成します。
- **実験**：音を鳴らすボタン、Museのデーモンとウェイクワード
  待機を機器で動かすかどうかの切り替え、Museが機器を自由に
  操作してよいかどうかの切り替え。
- ウェイクワード（「Hey Muse」）、Museから送る画像の表示、
  カスタム画面からのアラーム停止、しきい値超過時の枠点滅、
  テーマ、音量バーとシステム状態のある設定画面。

## 仕組み

純正ファームウェアには触れません。ファイルはUSB（adb）で
`/userdata/qingping-home/` へだけ転送します。純正アプリを画面なしで
再起動してセンサー値と天気の配信、アラームを維持し、
`qmlscene -platform eglfs` で自作QML画面を表示します。小さな
ローカルHTTPサーバー（`muse-button.py`）が通話、機器制御、
動画URLの解決、設定の読み書きを受け持ちます。動画は純正
GStreamerに、Rockchip MPPハードウェアデコーダを使う自作
プラグインを足して再生します。純正GStreamerにはH.264デコーダ
要素もWebRTC対応も無いためです。

詳しくは [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)、
改造前の機器仕様とハードウェアデコーダは
[docs/DEVICE.ja.md](docs/DEVICE.ja.md)、必要になった
ライブラリは [docs/LIBRARIES.ja.md](docs/LIBRARIES.ja.md)、
実験と改造で苦労した処理は
[docs/RESEARCH.ja.md](docs/RESEARCH.ja.md) にまとめました。

## 入れ方と戻し方

[docs/INSTALL.md](docs/INSTALL.md) を見てください。概要は機器でadbデバッグを有効にし、`settings.example.json` を
`settings.json` にコピーして編集し、`credentials.example.json` を
もとに機器側へ `credentials.json` を作り、転送スクリプトを
実行する形です（`try-home.ps1` は機器側の `credentials.json`
を上書きしません）。戻すときは復旧スクリプトを実行するか再起動
します。自動起動は意図的にしません。起動スクリプト置き場が
読み取り専用で、書き込み可能な純正スクリプトに触れると
文鎮化の危険があるためです。

設定は [docs/CONFIGURATION.md](docs/CONFIGURATION.md)、
実機確認済みと未確認の切り分けは
[docs/STATUS.md](docs/STATUS.md)、困ったときは
[docs/TROUBLESHOOTING.md](docs/TROUBLESHOOTING.md) です。

## 注意と制限

- Muse音声用のバンドル（持ち込みPython、SDK、ペアリング状態）と
  ウェイクワード用ライブラリは機器側の前提で、このリポジトリには
  入っていません。無くても画面、センサー、動画、機器制御は
  動きますが、Muse音声とウェイクワードは動きません。再現手順は
  [docs/VOICE-SETUP.ja.md](docs/VOICE-SETUP.ja.md) にあります。
  そこに書いたとおり、その手順をたどって確認した実績はありません。
- `themes/device-default/weather/` の天気アイコンは簡易な
  プレースホルダ画像です。純正の見た目にしたい場合は自分の
  画像に差し替えてください。純正から取り出した画像は
  再配布していません。
- キャラクターとMuseのテーマ画像は入っていません。各テーマ
  フォルダに、自分の画像を置く場所を書きました。
- エアコン赤外線の実測キャプチャデータとクライアント証明書
  ファイルは入っていません。未記録の組み合わせの赤外線コードは
  可能な範囲でコード側で生成します。
- ログと通話データはRAM上（`/tmp`）だけに置き、再起動で
  消えます。
- これまでの指摘から得た作成ルールは、要求仕様として
  [docs/AI_WORKING_REQUIREMENTS.md](docs/AI_WORKING_REQUIREMENTS.md)
  にまとめました。

## リポジトリ構成

- `Home.qml`、`VideoLayer.qml`、`ClockHHMMSS.qml`、`theme.js`：
  端末側表示部。
- `muse-button.py`：ローカルHTTPサーバー。`qingping_live.py`：
  Muse音声通話。`ai_voice.py`：Gemini音声通話。
  `appliances.py`、`ir_remote.py`：機器制御。
- `run-home.sh`、`state-updater.sh`、`restore-home.sh`：起動、
  センサー状態、復旧。`try-home.ps1`、`restore-home.ps1`：
  Windowsからの転送と復旧。
- `gst-plugins/`：ビルド済み自作GStreamerプラグイン（aarch64）。
  ソースとビルドスクリプトは `Analysis/` にあります。
- `themes/`：テーマ5種。`docs/`：文書。`screenshots/`：
  全画面のスクリーンショット。

## 謝辞

同じ機器向けのカスタムダッシュボード
[callumj/Qingping-Air-Monitor-2-Custom-Dash](https://github.com/callumj/Qingping-Air-Monitor-2-Custom-Dash)
に感謝します。純正アプリを裏で動かしたまま画面を差し替えられる
ことを示してくれた先行例です。

## ライセンス

MITライセンスです。[LICENSE](LICENSE) を見てください。
第三者の部品はそれぞれのライセンスのままです。
[NOTICES.md](NOTICES.md) にまとめました。
