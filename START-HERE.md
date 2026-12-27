# Qingpingホーム画面カスタム 完成版 v296

これが完成版です。古い zip は使わないでください。

## 使い方

1. zip を展開し、`adb.exe` と DLL 2つを同じフォルダに置く
2. `try-home.ps1` を実行する
   （PowerShell の実行ポリシーで止まる場合は
   `powershell -ExecutionPolicy Bypass -File .\try-home.ps1`）
3. 機器画面がカスタム画面に切り替わることを確認する
4. 純正に戻す場合は `restore-home.ps1`、または機器を再起動する

## 設定ファイル

- `settings.json` … 表示・動画設定（転送で機器側を上書き。
  チャンネル別音量だけ機器側の記録を引き継ぐ）
- `credentials.json` … 認証情報。機器側
  `/userdata/qingping-home/credentials.json` を本人が直接編集する。
  このパックには実物を含まない。`try-home.ps1` は機器側の
  `credentials.json` を上書きしない。形式は
  `credentials.example.json` を参照

## 中身

- `Home.qml` / `VideoLayer.qml` / `ClockHHMMSS.qml` / `theme.js`
  … 端末側表示部
- `muse-button.py` / `qingping_live.py` / `ai_voice.py` /
  `appliances.py` / `ir_remote.py` … 通話と機器制御
- `run-home.sh` / `state-updater.sh` / `restore-home.sh` … 起動と復旧
- `gst-plugins/` … 自作 GStreamer プラグイン
- `themes/` … テーマ5種
- `Analysis/` … 検証プログラムと動画レポート
- `README.md` … 仕様と構成

## 注意

- ファームウェアと純正ファイルは変更しない
- 自動起動はしない。再起動で純正画面に戻る
- 画面調整は `Home.qml` / `themes/` を直接編集する
