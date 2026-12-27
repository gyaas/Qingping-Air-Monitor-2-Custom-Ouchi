# Muse音声バンドルの再現手順

> **最初に読んでください。** 私はAIにインストールさせたので、この章は動作実績がありません。インストール時の記録から再構成した手順であり、私がこの手順を最初から最後までたどって確認したものではありません。**[再構成]** と付けた手順は記録からの推測で、**[記録]** と付けた手順は私の機器で実際に起きたことです。細部は読み替える必要があるはずです。各手順はMuse Gadget SDKの文書と照らして確認してください。

English version: [VOICE-SETUP.md](VOICE-SETUP.md)

## このリポジトリに入っていないものと、その理由

カスタムホーム画面そのもの、センサー、動画、機器制御は、この章のものが無くても動きます。Museとの音声通話と「Hey Muse」ウェイクワードは動きません。次の部品に依存していて、どれもこのリポジトリには入っていないためです。

- **[記録]** aarch64向けの持ち込みCPython 3.12.16。展開すると約84MBで、`cryptography` 51.0.1、`websockets` 17.4、`cffi` 2.1.1、`musegadget` 0.1.0（Muse Gadget SDK）が入っています。純正システムにはPython自体が無く、glibcは2.29です。そのためバンドルはaarch64向けで、それより新しいglibcを要求しない形で用意する必要があります。
- **[記録]** SDKのペアリング状態です。ガジェットを私のMuseアカウントとペアリングしたときに作られた、識別情報とペアリングのファイル、それにSDKトークンが入っています。トークンを含むため、共有もコミットも決してしません。
- **[記録]** aarch64向けの`libopus`、約208KBです。純正システムにはありません。私の配置では`musegadget-bundle/musegadget-voice/lib/`の下にあり、`muse-button.py`が`LD_LIBRARY_PATH`に入れています。
- **[記録]** ウェイクワード検出用の`libmuse_wakeword.so`、約1.8MBです。トリガーの「Hey Muse」はモデルに固定されていて変更できません。このライブラリを再配布してよいかどうかはここでは確定していないため、同梱していません。
- **[記録]** 別置きのCAバンドル`qingping-ca-certificates.crt`です。音声機能に必要な接続を純正の信頼ストアが拒否したため、`SSL_CERT_FILE`で渡しています（`SSL_CERT_DIR=/nonexistent`も併せて指定します）。純正の信頼ストア自体は変更していません。

容量には注意が要ります。`/userdata`は合計約146MBです。私の機器では改造前に137MB空いていて、持ち込みPythonを入れた後は約47MBが空きでした。大きなものをコピーする前に、残り容量を確認してください。

## 機器上の配置

**[記録]** このリポジトリのコードは次のパスを前提にしています。

> /userdata/musegadget-bundle/
>     python/bin/python3.12        持ち込みCPython
>     qingping_live.py             音声通話の入口（このリポジトリ内）
>     libmuse_wakeword.so          ウェイクワード用ライブラリ
>     qingping-ca-certificates.crt SSL_CERT_FILE用のCAバンドル
>     musegadget-voice/lib/        libopus（LD_LIBRARY_PATH上）
> /userdata/musegadget-state/      SDKのペアリング状態（トークンを含む）

`muse-button.py`は、`MUSEGADGET_STATE_DIR=/userdata/musegadget-state`、ウェイクワード用ライブラリを指す`MUSE_WAKEWORD_LIBRARY`、CAバンドルを指す`SSL_CERT_FILE`を付けて、音声通話とSDKデーモンを起動します。再起動後のデーモン起動は`run-home.sh`が同じ形で行います。配置を変える場合は、これらのパスを変更する必要があります。

## 私の環境では実際にどうしたか

**[記録]** Qingping Air Monitor 2は、Bluetoothのソフトウェアはあるのに、LinuxシステムからはBluetoothアダプタが見えません。MuseガジェットとMuseアプリのペアリングにはBluetoothが要るため、機器単体ではペアリングできませんでした。

**[記録]** 代わりに、まずBluetoothのある別のLinuxコンピュータにSDKを入れて、Museアプリを入れたスマートフォンでペアリングしました。ペアリングはそこで完了し、`musegadget info`はバージョン0.1.0と`paired: yes`を表示しました。その後、持ち込みPython一式とペアリング状態を、Qingpingの機器の`/userdata/`へコピーしました。それ以降は機器単体でSDKが動き、機器上で`musegadget info`を実行すると`paired: yes`が返り、機器単体からの直接のテキスト送信とリアルタイム音声通話が動きました。ペアリング状態は機器の再起動後も残りました。

**[記録]** CAバンドルは、機器上での最初の実行が証明書の検証で止まったあとに追加しました。`SSL_CERT_FILE`で別置きのバンドルを指定し、`SSL_CERT_DIR=/nonexistent`も付けると、セッションが開始しました。`libopus`とウェイクワード用ライブラリは音声とウェイクワードのために追加し、音声はリアルタイム通話の前にWAVの往復で確認しました。

## 読む人向けの手順

以下は再構成した順序です。SDKの入手とPythonバンドルの作成の正確なコマンドは私の記録に無いため、形だけを書きます。現在のコマンドはMuse Gadget SDKの文書に従ってください。

1. **[再構成]** Muse Gadget SDK（`musegadget`、私の環境では0.1.0）を入手し、ペアリングの説明を読んでください。
2. **[再構成]** glibc 2.29で動くaarch64向けPythonバンドルを用意してください。CPython 3.12に`cryptography`、`websockets`、`cffi`を入れ、SDKもその中に入れます。私のバンドルは展開後約84MBです。コピーする前に`/userdata`に空きがあるか確認してください。
3. **[記録のある範囲]** BluetoothのあるLinuxコンピュータでSDKを動かし、スマートフォンのMuseアプリで自分のMuseアカウントとペアリングしてください。`musegadget info`で`paired: yes`と表示されることを確認します。
4. **[記録のある範囲]** バンドルをQingping Air Monitor 2の`/userdata/musegadget-bundle/`へ、ペアリング状態を`/userdata/musegadget-state/`へコピーしてください（たとえば、このプロジェクトのほかの部分と同じくadb経由です）。ペアリング状態はトークンを含むため、非公開のままにしてください。
5. **[再構成]** aarch64向けの`libopus`を`musegadget-bundle/musegadget-voice/lib/`の下に、ウェイクワード用ライブラリを`musegadget-bundle/libmuse_wakeword.so`として、CAバンドルを`musegadget-bundle/qingping-ca-certificates.crt`として追加してください。ウェイクワード用ライブラリの入手方法は私の記録にありません。これが無くても音声通話は動く可能性がありますが、ウェイクワードは動きません。
6. **[記録]** 機器上で持ち込みPythonを使って、次の形で確認してください（正確なフラグはSDKのバージョンによります）。

   > `MUSEGADGET_STATE_DIR=/userdata/musegadget-state /userdata/musegadget-bundle/python/bin/python3.12 -m musegadget info`

   `paired: yes`と表示されるはずです。証明書の検証で失敗する場合は、`run-home.sh`と同じく、`SSL_CERT_FILE`にCAバンドルを指定し、`SSL_CERT_DIR=/nonexistent`を付けてください。
7. **[再構成]** 段階を分けて試してください。まずテキスト送信、次に天気枠からの音声通話、最後にウェイクワードです。デーモンは`run-home.sh`と`muse-button.py`が起動します。ログは`/tmp/musegadget.log`にあり、再起動で消えます。

## 安全上の注意

- ペアリング状態にはあなたのMuseアカウントに結び付いたトークンが入っています。共有したり、コミットしたり、リポジトリに入れたりしないでください。持っている人はあなたのペアリング済みガジェットとして振る舞えます。
- 機器制御用の`credentials.json`は[INSTALL.md](INSTALL.md)に書いたとおり、機器上にだけ置きます。この章でその扱いは変わりません。
- 秘密情報はこのリポジトリに入れません。バンドルとペアリング状態は、機器の`/userdata/`の下にだけ置きます。

## 元に戻す

機器上の`/userdata/musegadget-bundle/`と`/userdata/musegadget-state/`を削除してください。持ち込みPython、SDK、ペアリング状態、音声用ライブラリが消えて、機器は以前の状態に戻ります。この手順ではファームウェアも純正ファイルも変更しません。カスタムホーム画面は、Muse音声が無くても動き続けます。
