# Qingping Air Monitor 2 ビデオ再生 仕様・分析調査・動作NG仕様レポート（v240）

作成日: 2026-12-27
対象バージョン: v240（qingping-home-all-in-one-v240.zip 相当）
対象範囲: 動画ページのストリーミング再生のみ。ホーム画面、Muse/Gemini通話、エアコン、lightingの仕様は別文書の範囲とする。
credentials.json の中身は含めていない。settings.json の実物値も公開デモ配信URLと方式判定に必要な範囲を除いて含めていない。

## 0. 結論

2026-12-27 15:28 JST、ユーザー実機で「これで全部動くことを確認できました」と確認済みである。確認済みは11チャンネル、9方式である。

| チャンネル | 結果 | 確認内容 |
|---|---|---|
| HLS demo (Mux) | OK | 再生確認 |
| DASH demo (BBB) | OK | 大きなフレーム飛び解消をユーザーが確認 |
| SRT | OK | smartphone側SRTサーバー（srt://<lan-ip>:9000）から1280x720、30fps、音声ありで再生確認 |
| video switcher（RTSP ch4） | OK | 音声・滑らかさとも確認 |
| KVM-over-IP device MJPEG | OK | 再生確認 |
| KVM-over-IP direct H.264 | OK | 再生確認 |
| KVM-over-IP WebRTC | OK | 再生確認 |
| WHEP demo | OK | 0.5秒流れ止まる→高速再生の繰り返し解消 |
| RTMP demo | OK | 再生確認 |
| DASH Tears of Steel | OK | ロケット噴射時も止まらなくなったことをユーザーが確認 |
| DASH Envivio | OK | 0.2秒流れ止まる→高速再生の繰り返し解消 |

本体性能の限界が原因だった不具合は無い。解決した不具合はクロック同期、queue既定値、MPPのエラー誤判定、DPBのバースト出力、Bフレーム表示順、プリロール待ち、ログI/O、騒音測定の周期負荷、認証方式の誤判定など、すべて仕様・実装側の原因だった。ユーザーの指定どおり「本体性能の限界」は問題一覧から外す。

OKになった経路は変更しないこと（2026-12-27ユーザー指定）。変更する場合は対象方式だけに絞り、他方式のパイプライン文字列が不変であることを差分で示すこと。

## 1. 機器と実行環境（実測）

| 項目 | 実測内容 |
|---|---|
| 機器 | Qingping Air Monitor 2（CGS2）、720x720 DSI表示、タッチ入力 |
| SoC | Rockchip PX30、Cortex-A35 x4、最大1.512GHz、aarch64、Mali系GPU |
| RAM | 465MB |
| ストレージ | 基板実装フラッシュ約475MB。/userdata は ext2 rw 146MB、空き約44〜46MB（2026-12-26〜27時点）。rootfs は squashfs 読み取り専用 |
| OS | Linux 4.19.232、Buildroot 2018.02-rc3、glibc 2.29、BusyBox 1.27.2 |
| 画面 | Qt 5.14.2 / QML / EGLFS。WebEngine、WebKit、QtQuick3Dは無い |
| 動画基盤 | GStreamer 1.18.5 標準搭載。ただし標準要素だけでは再生できない（第3章） |
| ハードウェア支援 | Rockchip MPP（/usr/lib/librockchip_mpp.so、/dev/mpp_service）とRGA（librga.so、旧API rga_api 1.3.1）が使える |
| 音声 | RK817コーデック、ALSAのみ。再生は排他。マスターボリュームのハードウェア制御は無い |
| 通信 | Wi-Fi（SDIO、skw_sdio）のみ。有線LANなし。Bluetoothアダプタは列挙なし |
| カメラ | 撮像素子は無い。画面上部の丸は照度センサー OPT3004 で、/dev/video0〜5 はPX30内蔵ISPノードのみ |

ファームウェアは書き換えていない。カスタム画面は /userdata/qingping-home/ のQMLを qmlscene -platform eglfs で表示し、純正アプリは -platform offscreen で裏稼働する。再起動で純正画面に戻る。

動画の分担は「デコードはMPP、縮小と色変換はRGA」である。どちらか一方ではない。

## 2. 現在の仕様

### 2.1 画面と操作

5ページ構成（左から実験 / 動画 / メイン / エアコン / smart lighting bridge）。動画ページは左から2番目。

動画ページを開いてから再生開始まで2秒遅延する。通過だけでは開始せず、離れたら開始しない。ページ内のチャンネル切替は即時。

ドロップダウンでチャンネル選択。幅360、中央配置。11件まで入り、スクロールする。

時計（左上）とバッテリー%（右上）は文字のみ表示。バッテリータップで設定画面が開く。

時計タップで診断ログ保存の開始/停止を切り替える（v239）。保存中はドロップダウンの下に黄色で「ログ保存中」と表示。初期状態は保存しない。

音量バーは音声のある方式でのみ表示。ドラッグ中も即時反映し、離した時点でチャンネル別音量を記録する。

アスペクト比はチャンネルごとに 16:9（720x405）/ 4:3（720x540）/ default（ソース比維持、PreserveAspectFit）を設定可能。16:9と4:3はStretch。

動画再生中はセンサーpoll（2秒）と警告点滅タイマーを停止する。

動画ページを開くと騒音測定 analyze_noise.sh を一時停止し、閉じると再開する（v231）。通話中は再開しないガード付き。騒音センサー値は動画中だけ止まる。

SRT接続失敗時は画面に理由を表示する（v238）。無応答サーバーでは次の文面が出る。

>     SRT connect failed: no response from server (timeout). Check the server is listening on this UDP port and the firewall allows it. Retrying...

再生開始までの流れは次のとおりである。通過だけでは開始せず、ページ内のチャンネル切替は即時である。

>     動画ページを開く
>       |
>       v
>     2秒待つ ---- 離れた ----> 開始しない
>       |
>       v
>     既定チャンネル（または選択中チャンネル）を再生
>       |
>       +-- ドロップダウンで切替 --> 即時に切替
>       +-- 時計タップ --> ログ保存の開始/停止
>       +-- バッテリータップ --> 設定画面

画面フリーズ対策として、muse-button.py にheartbeat watchdogがある（v237）。Home.qmlは500msごとに /status を呼ぶので、12秒途絶えたらGUIフリーズと判断して qmlscene をSIGKILLし、wrapperが約2秒で画面を再起動する。起動直後・純正復帰時・kill後20秒は誤判定防止の猶予付き。

### 2.2 settings.json の動画設定

表示設定と動画設定は settings.json にある。形式は settings.example.json に示す。

>     "video": {
>       "default-channel": "url4",
>       "default-volume": 30,
>       "url2": {
>         "url": "https://dash.akamaized.net/akamai/bbb_30fps/bbb_30fps.mpd",
>         "stream-type": "DASH",
>         "label": "DASH demo (BBB)",
>         "aspect": "16:9",
>         "max-bitrate-kbps": 1000
>       }
>     }

url1〜url11 の各項目に、下表の項目をネストする。空urlの項目はドロップダウンから除外される。

| 項目 | 意味 |
|---|---|
| url | 配信URL。空の項目は表示されない |
| stream-type | RTSP / MJPEG / Direct H.264 / WebRTC / WHEP / HLS / DASH / SRT / RTMP。明示値が優先され、空ならURL形状から推定する（.m3u8→HLS、.mpd→DASH、srt://→SRT、rtmp(s)://→RTMP、/janus/ws→WebRTC、whep含むhttp(s)→WHEP等）。判定は muse-button.py の norm_codec() と VideoLayer.qml の両方にある |
| label | ドロップダウン表示名。空なら自動 |
| aspect | 4:3 / 16:9 / default。省略・不正値は16:9扱い |
| max-bitrate-kbps | 任意項目。書かなくても動く。意味は方式で違う（第2.4章） |
| volume | 音量バー変更時に記録されるチャンネル別音量（0〜100）。空欄・未設定時は default-volume を参照。try-home.ps1 は機器側で記録済みの volume を新しい settings.json へ引き継いでからpushする |
| auth | credentials.json の欄名への参照（例: "auth": "pikvm"）。auth指定がある配信だけ認証が付与され、無ければURL形状によらず認証なし |

video 直下の default-channel は "url1"〜"url11" で、現在の既定は url4（channel 4 RTSP）である。default-volume は初期音量%（0〜100）である。

現在のチャンネル割当は次のとおりである。

| 項目 | チャンネル | 備考 |
|---|---|---|
| url1 | HLS demo (Mux) | max-bitrate-kbps 1000 |
| url2 | DASH demo (BBB) | max-bitrate-kbps 1000 |
| url3 | SRT | 現在は smartphone側サーバー srt://<lan-ip>:9000（streamidなし） |
| url4 | Channel 4 RTSP | 既定チャンネル |
| url5 | KVM-over-IP device MJPEG | auth pikvm |
| url6 | KVM-over-IP direct H.264 | auth pikvm |
| url7 | KVM-over-IP WebRTC | auth pikvm |
| url8 | WHEP demo | max-bitrate-kbps 1500 |
| url9 | RTMP demo |  |
| url10 | DASH Tears of Steel | aspect default、max-bitrate-kbps 1000 |
| url11 | DASH Envivio | max-bitrate-kbps 1000 |

### 2.3 認証

認証情報は機器側 credentials.json にだけ置き、AIは中身を取得・閲覧しない。存在・サイズ・日付の確認のみ可である。home control app の credentials.json を無改変流用できる形式で、Qingping用追加は pikvm の user/pass と gemini の api_key のみである。

WHEPのBearerトークンは https://:token@host/path、Basicは user:pass@ で指定可能である。SRTの streamid / passphrase / latency はURLクエリで指定可能である。

KVM-over-IP device認証の流れは次のとおりである。

>     muse-button が credentials の pikvm 欄で POST /api/auth/login
>       |
>       v
>     Set-Cookie: auth_token をRAM上のみにキャッシュ
>       |
>       v
>     利用前に GET /api/auth/check で検証
>       |
>       +-- 有効 --> /video-url 応答URLのフラグメント（#auth_token=...）で要素へ渡す
>       |              |
>       |              v
>       |            要素が剥がして Cookie ヘッダーにする
>       |
>       +-- 期限切れ（約1日） --> 再ログイン
>       |
>       +-- ログイン失敗 --> userinfo注入（Basic / X-KVMD-*）へフォールバック
>
>     URLにuserinfoが既にある場合はそちら優先。localhostは認証対象外。

### 2.4 max-bitrate-kbps の意味

上限は「入ってくるデータを捨てる」ものではない。方式ごとに意味が違う。

| 方式 | 上限の意味 |
|---|---|
| HLS / DASH | variant選択上限。クライアントがマニフェストを読んで、上限以下の最大ビットレートの Representation を開始時に1つ選ぶ。再生中のABR切替はしない。サーバーへ解像度固定のオプション信号は送っていない |
| WebRTC / WHEP | SDP b=AS とRTCP REMBで帯域上限を申告する。未設定なら申告しない。KVM-over-IP deviceは申告を無視する実測があるため、KVM-over-IP device経路は既定で未設定 |
| RTSP / MJPEG / Direct H.264 / SRT / RTMP | この項目は使わない |

HLS/DASHの選択例は次のとおりである。BBBは上限1000で 480x270 / 759,798bps が選ばれる。次の 640x360 は1,013,310bpsで上限超過のため選ばれない。開始から480x270固定で、途中の解像度変更は起きない。Tears of Steelは上限1000で 448x200 / 751kbps / 24fps、Envivioは上限1000で 640x360 / 750kbps / 約25fpsである。

### 2.5 パイプライン共通仕様

全方式とも GStreamer パイプラインで、VideoLayer.qml が stream-type に応じて gst-pipeline 文字列を組み立て、QtMultimedia の Video 要素（qtvideosink）へ渡す。不足部品は自作プラグインで補う（第3章）。

映像の共通形は次のとおり。ただしRTSPだけは例外で、第4.1章の形を使う。

>     自作ソース要素 ! queue leaky=2 ! mppvideodec out-width=640 out-height=360 out-format=RGBx ! queue leaky=2 ! qtvideosink sync=false async=false

mppvideodec の out-width / out-height は上限キャップである（v225）。入力が上限以下なら native サイズのまま出力し、拡大しない。例: DASH BBB 480x270入力は480x270 RGBx出力。640x360へ拡大していた頃は921,600バイト/枚、27.65MB/sで、nativeなら518,400バイト/枚、15.55MB/sと約44%少ない。

out-format=RGBx 指定時はRGAで縮小＋NV12→RGBx色変換を1回のblitで行う。フルサイズのCPUコピー・色変換を避ける。

sync=false async=false が原則。理由は第6.1章のクロック同期フリーズ。表示速度はバッファ到着速度に支配されるため、ソース側ペーシング（第5章）が要る。

音声経路は qpvolume → capsfilter（audio/x-raw,format=S16LE,rate=48000,channels=1または2）→ alsasink。qpvolume は /tmp/qingping-video-volume を毎秒5回読んでゲイン適用するため、音量バーをドラッグ中も即時反映し、ストリーム再起動は要らない。capsfilterが無いと alsasink が caps 未交渉で「The stream is in the wrong format」になる。

queueの条件は方式ごとに違う（第4章）。queue既定値の問題は第6.3章。

### 2.6 診断ログ

ログはRAM上の /tmp にだけ書く。再起動で消える。機器ストレージへは書かない。初期状態はログ保存しない。動画ページで時計をタップすると開始/停止を切り替え、保存中は「ログ保存中」と表示する（v239）。フラグファイルは /tmp/qingping-log-enabled である。SRTの画面ステータス表示はログではないため、ログ保存offでも常時有効である。

| ログファイル | 対象 |
|---|---|
| /tmp/qpabr.log | HLS/DASH |
| /tmp/qpdiag.log | DASHのデコーダ前後カウンタ |
| /tmp/qpdec.log | デコーダ診断 |
| /tmp/qpjanus.log | WebRTC/WHEP |
| /tmp/qprtmp.log | RTMP |
| /tmp/qpsrt.log | SRT |
| /tmp/qingping-home-qml.log | 画面（QML） |
| /tmp/muse-button.log | muse-button |

ログ保存中はI/Oで映像が止まる可能性があるため、通常再生ではoffのまま使う。切り分け時だけonにする。

## 3. 自作GStreamerプラグイン

機器標準のGStreamer 1.18.5にはH.264デコーダ、webrtcbin、multipartdemux、AACデコーダ、HLS/DASH/SRT/RTMP要素が無い。そのため不足部品を自作プラグインで補っている。バイナリは gst-plugins/ に置き、try-home.ps1 が /userdata/qingping-home/gst-plugins/ へpushする。ソースとビルドスクリプトは Analysis/ にある。

| プラグイン | 要素 | 役割 | サイズ |
|---|---|---|---|
| libgstmppdec.so | mppvideodec、qpdiag | MPP H.264デコード、RGA縮小・色変換、パススルー診断 | 118,128バイト |
| libgstqpaacdec.so | qpaacdec | faad2内蔵AACデコード | 237,968バイト |
| libgstqpmpdemux.so | qpmpdemux | multipart MJPEGからJPEGフレーム抽出 | 40,576バイト |
| libgstqpvolume.so | qpvolume | 音量ファイルを読んでゲイン適用 | 44,200バイト |
| libgstqpkvmdsrc.so | qpkvmdsrc、qphttpsrc | KVM-over-IP direct H.264、Cookie等を送れるHTTPソース | 115,704バイト |
| libgstqpjanussrc.so | qpjanussrc | Janus WebRTC / WHEPクライアント | 253,320バイト |
| libgstqpabrsrc.so | qphlssrc、qpdashsrc | HLS/DASHクライアント | 64,552バイト |
| libgstqprtmpsrc.so | qprtmpsrc | RTMPクライアント | 34,144バイト |
| libgstqpsrtsrc.so | qpsrtsrc | SRTクライアント（libsrt静的リンク） | 948,736バイト |

各プラグインの詳細は次のとおりである。

#### libgstmppdec.so（mppvideodec、118,128バイト、gstmppdec.c 約1,375行）

Rockchip MPP H.264ハードウェアデコーダ。あわせて qpdiag（パススルー診断要素）も登録する。

sink caps は video/x-h264, stream-format={byte-stream,avc}, alignment=au のみ。width/height/framerate範囲を入れると rtph264depay のcapsと交差できず not-negotiated になる。

out-width / out-height / out-format プロパティでRGA縮小・色変換。上限キャップ方式（拡大しない）

disable-error プロパティ（既定false）: MPPがエラーの印を付ける処理を無効化する。DASHとWHEPでのみ有効（第6.5章）

immediate-out プロパティ（既定false）: DPBのリオーダ待ちなしで即時出力する。DASHとWHEPでのみ有効（第6.6章）

PTS順序バッファ＋放出スレッド: immediate-outのまま250ms遅らせてPTS順・壁時計ペーシングで放出する。Bフレームの表示順を守る（第6.7章）

RGA blit は sync_mode=1（完了待ち）。非同期だとデコーダのバッファ再利用と競合して緑フレームが出る。

通常はMPPの errinfo/discard フレームを破棄し、最初のIDRが来るまでAUを破棄する。RGA失敗時はCPUフォールバック。

診断カウンタ（in/out/err/put_fail/errinfo/discard/err-run/pts-gap/RGA最大時間/push最大時間）を /tmp/qpdec.log へ5秒ごとに書く。ただしログ保存onのときだけ。

#### libgstqpaacdec.so（qpaacdec、237,968バイト）

faad2をaarch64クロスビルドして内蔵したAACデコーダ。sink caps は audio/mpeg, mpegversion=4 のみ。

#### libgstqpmpdemux.so（qpmpdemux、40,576バイト）

multipart MJPEGからJPEGフレーム（FFD8〜FFD9）を抽出する。

#### libgstqpvolume.so（qpvolume、44,200バイト）

/tmp/qingping-video-volume を読んでゲイン適用。capsイベント明示転送と両padのquery proxyが必須。無いと下流 alsasink が未交渉になる。

#### libgstqpkvmdsrc.so（qpkvmdsrc＋qphttpsrc、115,704バイト）

qpkvmdsrc: KVM-over-IP direct H.264 WebSocketソース。TLS（自己署名可）＋WebSocketクライアントを自前実装（マスキング、ping/pong、フラグメント再組立、AVCC→Annex-B変換、切断時1秒後再接続、401/403はエラー停止）

qphttpsrc: Cookie / X-KVMD-* / Basic ヘッダーを送れるHTTPソース。souphttpsrcはCookieの extra-headers を落とし、cookiesプロパティも文字列設定不可のため自作した。

#### libgstqpjanussrc.so（qpjanussrc、253,320バイト、gstqpjanussrc.c 約3,939行）

Janus WebRTC / WHEP クライアント。Janusシグナリング、ICE（host候補、STUN binding、role conflict 487、consent check）、DTLS-SRTP（EC自己署名証明書、fingerprint検証、SRTP_AES128_CM_SHA1_80/32）、SRTP/SRTCP復号（ROC）、H.264デパケタイズ（単一NAL/STAP-A/FU-A）、Opusデコード（機器バンドルの libopus を dlopen）を自前実装。

診断ログ /tmp/qpjanus.log。

#### libgstqpabrsrc.so（qphlssrc＋qpdashsrc、64,552バイト、gstqpabrsrc.c 約4,343行）

HLS/DASHクライアント。H.264 AU映像＋AAC ADTS音声の2pad。診断ログ /tmp/qpabr.log。

#### libgstqprtmpsrc.so（qprtmpsrc、34,144バイト、gstqprtmpsrc.c 約2,186行）

RTMPクライアント。H.264 AU＋AAC raw（codec_data付き）。診断ログ /tmp/qprtmp.log。

#### libgstqpsrtsrc.so（qpsrtsrc、948,736バイト、gstqpsrtsrc.c 約1,261行）

SRTクライアント。libsrt静的リンク、暗号化対応、C++ランタイムはzigのlibc++。MPEG-TSペイロード、caller接続。診断ログ /tmp/qpsrt.log、画面ステータスは /tmp/qpsrt-status.txt。

ビルドは zig cc（python -m ziglang cc -target aarch64-linux-gnu.2.29）。機器の libgstreamer は _gst_debug_min をexportしていないため GST_DISABLE_GST_DEBUG が必須。SONAMEスタブでNEEDEDを機器ライブラリに合わせる。

## 4. 各方式の仕様

方式ごとの要点を先に示す。詳細は各節に書く。syncの形がRTSPだけ逆である点が重要である。

| 方式 | ソース要素 | 映像sink | 音声 | qppace | disable-error / immediate-out |
|---|---|---|---|---|---|
| RTSP | rtspsrc（TCP） | 既定 sync=true async=true | AACあり | なし | なし |
| MJPEG | qphttpsrc＋qpmpdemux | sync=false async=false | なし | なし | なし |
| Direct H.264 | qpkvmdsrc | sync=false async=false | なし | なし | なし |
| WebRTC（KVM-over-IP device） | qpjanussrc | sync=false async=false | Opusあり | なし | なし |
| WHEP | qpjanussrc | sync=false async=false | Opusあり | 映像のみ | 両方あり |
| HLS | qphlssrc | sync=false async=false | AACあり | あり | なし |
| DASH | qpdashsrc | sync=false async=false | AACあり | あり | 両方あり |
| SRT | qpsrtsrc | sync=false async=false | AACあり | あり | なし |
| RTMP | qprtmpsrc | sync=false async=false | AACあり | あり | なし |

### 4.1 RTSP

経路: rtspsrc protocols=tcp latency=200 → caps分岐（media=video/audio）→ 映像は rtph264depay → mppvideodec out 640x360 RGBx → 非leaky queue → qtvideosink（既定 sync=true async=true）。音声は rtpmp4gdepay → aacparse → qpaacdec → audioconvert/audioresample → qpvolume → capsfilter（S16LE,48000,channels=1）→ alsasink（既定 sync=true async=true）

RTSPだけが sync=true async=true のプリロール形である。他方式の sync=false 形にするとカクカクする（第6.8章）。逆に他方式を sync=true にすると固まる。

UDPは transport setup が失敗するためTCP必須（実測）

decodebin は音声ストリームを露出しないため、capsで明示分岐する。

音声depayloaderは rtpmp4gdepay（MPEG4-GENERIC）。rtpmp4adepay（MP4A-LATM用）では NOFORMAT になる。

対象は Channel 4。実測解像度は ch1=320x240、ch2=1920x1080、ch3=640x480、ch4=320x240。音声は48kHzモノラルAAC。ch4は約25fpsで、約1秒分のフレームをバースト送信して約300ms止まる配信である。

ch1〜ch3は HLS/DASH/SRT/RTMP の枠を作るため settings から削除済み。必要なら url を足して戻せる。

### 4.2 MJPEG（KVM-over-IP device）

経路: qphttpsrc → qpmpdemux → jpegdec → videoscale で640x360へ縮小 → videoconvert → queue leaky=2 max-size-buffers=3 → qtvideosink sync=false async=false。音声なし。

KVM-over-IP device の /streamer/stream は401で WWW-Authenticate を返さないため、souphttpsrc はURL内userinfoでも user-id/user-pw でも認証を再送しない（モックで実証）。そのため muse-button がログインしてセッショントークンを取得し、Cookieで渡す（第2.3章）

### 4.3 Direct H.264（KVM-over-IP device）

経路: qpkvmdsrc → mppvideodec out 640x360 RGBx → queue leaky=2 max-size-buffers=3 → qtvideosink sync=false async=false。音声なし。

プロトコル: wss://host/api/media/ws?video=h264 は純粋モード（ヘッダーなし生H.264 AU）。クエリ無しは通常モード（サーバーJSON media イベント → クライアントJSON start 応答 → バイナリ [1, key, data...]、[255] pong、クライアントは1秒ごとに [0] ping）。認証は X-KVMD-User / X-KVMD-Passwd ヘッダーまたはログインCookie。

PTSは接続からの経過時間のため、再起点は不要。

RGA RGBx＋sync=false統一で、実KVM-over-IP deviceで2.6fps→29.6fps（実測、160x90キャプチャ、25秒で66枚→740枚）

KVM-over-IP device側の解像度・ビットレート変更は独自APIのため、配布アピール目的では深追いしない方針。

### 4.4 WebRTC（KVM-over-IP device Janus）

経路: qpjanussrc（video pad → queue leaky=2 max-size-buffers=30 → mppvideodec out 640x360 RGBx → queue leaky=2 max-size-buffers=3 → qtvideosink sync=false async=false。audio pad は S16LE 48kHzステレオPCM → queue 20 → audioconvert/audioresample → qpvolume → capsfilter → alsasink sync=false async=false）

シグナリング: wss://host/janus/ws、サブプロトコル janus-protocol 必須。create → attach（janus.plugin.ustreamer）→ features → watch（orientation:0, audio:true, mic:false）→ サーバーSDP offer → start でanswer → trickle ICE → keepalive 25秒。接続後に key_required を送る（公式フロントエンドの作法）

メディア: H.264 PT96 Constrained Baseline packetization-mode=1、Opus PT111 48kHz、BUNDLE＋rtcp-mux、データチャネルなし。Full ICE（UDP 20000〜40000）、DTLS setup:actpass。

PTSはRTPタイムスタンプ基準、音声・映像共通epochを最初のメディアパケットに置く0起点。到着時刻PTSは廃止。

KVM-over-IP deviceは REMB / SDP b=AS を無視する（受信約4Mbpsのまま、実測）。max-bitrate-kbps を書いた場合のみ申告する。

qppaceペーサーはこの経路には適用していない。disable-error / immediate-out も適用していない。OKな経路として不変。

### 4.5 WHEP（汎用WebRTC egress）

qpjanussrc のWHEPモード。SDP offer（recvonly H.264+Opus、host＋STUN srflx候補）をPOSTし、201 answer を解析、Location/ETag保持、終了時DELETE。ICE/DTLS-SRTP/デパケ/OpusはJanus経路と共用。

DTLS両ロール対応（answer が setup:active ならこちらがサーバー側、SRTP鍵の向きも切替）。ICE controlling側のnominationあり。

queueはデコーダ前90＋max-size-bytes=0、デコーダ後10＋max-size-bytes=0。

WHEPのみ mppvideodec に disable-error=true immediate-out=true を付ける（v238、KVM-over-IP WebRTCは不変）。理由は第6.6章。

qppaceペーサー適用（映像のみ）。待ち上限2秒・stop確認付き。

VP8のみのサーバーは非対応。H.264必須。

### 4.6 HLS

自作 qphlssrc。H.264 AU映像＋AAC ADTS音声の2pad。

queueはデコーダ前30、デコーダ後3。max-size-bytes=0 は付けていない（症状が出ていないため不変）

max-bitrate-kbps は variant選択上限（現在1000）

qppaceペーサー適用。MPEG-TS側のキーフレーム判定は従来どおり。

公開配信で機器実測済み（Mux / Apple fMP4 / live）。HLS demo (Mux) は実機OK。

### 4.7 DASH

自作 qpdashsrc。H.264 AU映像＋AAC ADTS音声の2pad。HLSと同一プラグイン、同一の isDash 分岐を全DASHチャンネルで共通に通る。BBB、Tears of Steel、Envivioで処理は共通である。

queueはデコーダ前90＋max-size-bytes=0＋max-size-time=0、デコーダ後4＋max-size-bytes=0。

デコーダ前後に qpdiag label=pre / label=post を挿入し、段ごとの枚数・gap・push時間を /tmp/qpdiag.log へ書く（ログ保存onのときだけ）

mppvideodec に disable-error=true immediate-out=true を付ける（v230/v236）

max-bitrate-kbps は variant選択上限（現在1000）。再生中のABR切替はしない。

producer queueは12バッチ（BBBは4秒セグメントで48秒分、RAM約4.8MB）。セグメント取得は実測13〜190ms。

batch_normalize() は映像トラック基準でバッチ間の連続性を判定する（v225）。音声と映像を混ぜて判定しない。

キーフレーム判定はH.264 NAL type 5（IDR）のみ。flagsに頼らない（v225）

qppaceペーサー適用。120msキャッチアップ付き（第5章）

### 4.8 SRT

自作 qpsrtsrc。MPEG-TSペイロード、caller接続。H.264 AU映像＋AAC音声。

queueはデコーダ前30、デコーダ後3。HLSと同じ共有分岐で、max-size-bytes=0 は付けていない。

URLクエリで streamid / passphrase / latency 指定可能。streamid無しの素のURLでも接続できる（現在のsmartphoneサーバーはstreamid無しでOK）

qppaceペーサー適用。待ち上限2秒・stop確認付き。

接続失敗時は無限リトライしつつ、状態をRAMファイルに書いて画面に理由を表示する（v238）

公開再生配信は知られていない。Ant Media の publish ingest（srt://try.antmedia.io:4200）はハンドシェイクは繋がるが再生は返らない。映らないのが正常。

実配信確認は smartphone側サーバー srt://<lan-ip>:9000 で完了。1280x720→640x360、30.0fps、err=0、pts_missing=0、音声1000フレーム到達、受信約2.39Mbps、RTT約7.8ms（機器実測25秒）

### 4.9 RTMP

自作 qprtmpsrc。H.264 AU＋AAC raw（codec_data付き）

queueはデコーダ前90＋max-size-bytes=0、デコーダ後10＋max-size-bytes=0。

qppaceペーサー適用。音声はペーサーを駆動しない。待ち上限2秒・stop確認・開始時リセット付き。

公開配信 rtmp://ns8.indexforce.com/home/mystream 1080pで実証済み。

## 5. qppace ペーサー

sync=false の画面はバッファ到着速度で進むため、到着がバーストだと高速再生→停止の繰り返しになる。これをソース側で均すのが qppace である。Analysis/qppace.c（約190行）/ qppace.h、テスト qppace_test.c、シミュレーション sim_dash_pacer.py がある。

ペーサーの判定は次の流れである。

>     バッファが来る
>       |
>       v
>     メディア時刻と壁時計の差（ドリフト）を見る
>       |
>       +-- 少し遅れただけ --> 捨てずにその場でpush（参照フレームを切らない）
>       |
>       +-- 120msまでの遅れ --> スケジュールをずらさずキャッチアップ
>       |
>       +-- それを超える遅れ --> 吸収する。停滞分のドリフトはキャッチアップ後に許す
>       |
>       +-- ドリフト2秒超 かつ backlogあり --> 次キーフレームまで落として再アンカー
>       |
>       +-- ドリフト2秒超 だが backlogなし（source自体が遅い） --> 何も落とさない
>       |
>       +-- ペーシング待ち2秒超 --> 不連続とみなして再アンカーし即push
>       |
>       +-- stopフラグ --> 待ちループを即抜ける

依存ゼロの小さなCモジュール（標準Cのみ、GStreamer非依存、動的確保なし）

時計を2種類に分ける。ペーシング時計は直前pushのメディア時刻と壁時計から次push時刻をメディア速度で決める。ドリフト時計はpush済みメディアと壁時計の差で、基準点は明示的resyncでのみ動くため、ゆっくり増えるドリフトが隠れない。

少し遅れたら捨てずにその場でpushしてメディア速度を維持する。参照フレームが切れない。

120msまでの遅れはスケジュールをずらさずキャッチアップする（v223）。それを超える遅れは吸収し、停滞分のドリフトはキャッチアップ後に許す。常時遅い場合は2秒でスキップ判定になる。

ドリフトが2秒（PACE_HARD_LAG_US = 2000000）を超え、かつ取り除けるbacklogがある場合だけ、次キーフレームまで落として再アンカーする。backlogが無い（source自体が遅い）場合は何も落とさない。早送りのジャンプは高々1GOPなので、閾値はGOP以上でないと実時間より前へ跳ぶ。

ペーシング待ちが2秒を超えたら不連続とみなして再アンカーし即pushする。待ちループは stop フラグで即抜ける（ページ離脱時のスレッドjoin固まり防止）

適用先: HLS/DASH consumer、RTMP push直前、WHEPの au_flush push直前、SRT push直前。KVM-over-IP WebRTC経路には適用していない。

RTMPでは音声がペーサーを駆動しない。キャッチアップ中だけ音声を破棄する。

ローカル検証済み: qppace_test全チェックOK（バースト入力の瞬間連続push 3740回→0回、0.2秒遅れ吸収でskip 0、backlog無しslow sourceで何も落とさない等）、DASH producer/consumerシミュレーション（落ちたフレーム120→0、高速再生6→0）、4プラグインの構文チェック警告ゼロ、aarch64ビルド成功（GLIBC最大2.29）。

## 6. 分析調査レポート（解決した問題と証拠）

以下は症状・原因・証拠・対策・再発防止の順にまとめた調査記録である。fakesink計数だけでは見えない不具合が複数あったため、実画面・実sinkでの確認を基準とする。

DASHのフレーム飛びを切り分けたときの判定の流れは次のとおりである。実画面再生中に3つのログを同時に見る。

>     qpabr（ソース出力）を見る
>       |
>       +-- skips/resyncsあり --> qpdashsrc（qppace）が原因
>       |
>       +-- 30fpsで正常
>             |
>             v
>           qpdiag pre（queue1出力）を見る
>             |
>             +-- 欠けている --> queue1溢れが原因
>             |
>             +-- 30fpsで正常
>                   |
>                   v
>                 qpdec（in/out/err）を見る
>                   |
>                   +-- err増加でout減少 --> mppvideodec内部かdemux_fmp4が原因
>                   |
>                   +-- err=0でin=out
>                         |
>                         v
>                       qpdiag post（sink到着）を見る
>                         |
>                         +-- post欠け、push長時間 --> queue2溢れ、原因はqtvideosink/Qt側
>                         |
>                         +-- postも30fps --> Qt/EGLFS描画側が原因

### 6.1 クロック同期フリーズ（WebRTC/Direct）

症状: AUは30fps届いているのに画面は1枚で静止。カクカク、高速再生→フリーズ。

原因: パイプライン時計は play() 時点で進み始めるが、Janus接続＋キーフレームまで数秒かかるため、全フレームが running time に対して遅延扱いとなり、GstBaseSink の max-lateness で大半が破棄されていた。

証拠: 受信・復号は30fps、表示だけが止まる。モックの fakesink 計数では再現しなかった（計数方法では同期破棄が起きない）

対策: PTS 0起点＋両sink sync=false async=false。表示・再生は到着基準にする。

再発防止: ライブ系（到着基準PTS）に sync=true を付けない。RTSPだけは例外で、理由は第6.8章。

### 6.2 表示変換の速度制限と緑フレーム

症状: 1080pが約2.4〜2.8fps。緑画面が混ざる。

原因1: フルサイズのCPU色変換→縮小が処理速度を制限していた。RGA縮小のみ（NV12→CPU色変換）で約18.5fps、RGAで縮小＋RGBx変換まで行うと約25〜28fps。

原因2: RGA blit 非同期（sync_mode=0）で、元フレームバッファ再利用にblit完了が間に合わず緑フレームが出た。

原因3: 720x405のような奇数高さはNV12クロマ2行単位に合わず緑画面になる。

対策: mppvideodec内でRGA縮小＋RGBx変換、sync_mode=1（完了待ち）、errinfo/discard破棄、初回IDR前AU破棄、偶数寸法（640x360）を使う。

証拠: HLS緑63枚→0枚、重複121→13、1435→1477枚/25秒（v211実測）

### 6.3 queue既定値の問題

症状: queueを大きくしたのにフレームが飛ぶ。対策の効果が出ない。

原因: GStreamer queue には max-size-buffers のほかに max-size-bytes（既定200KiB）と max-size-time（既定1秒）がある。デコード後640x360 RGBx 1枚は921,600バイトなので、バイト制限が先に働いて後段queueは実質1枚しか保持できず、毎フレーム先頭を破棄していた。前段queueも1080p AU約12枚が上限だった。

証拠: v214のqueue拡大が無効だったこと、監査で max-size-time 既定1秒がDASHの90バッファ（3秒分）を約30枚に制限していたこと（v229で修正）。なお機器の gst-inspect では max-size-bytes 既定は10MiBと表示される場合もあり、バージョン・要素で既定値が違う。明示指定が安全である。

対策: 症状の出た方式（DASH/RTMP/WHEP）に max-size-bytes=0 を付け、DASH前段には max-size-time=0 も付けた。症状の無い方式は不変。

再発防止: queueの大きさを指定するときは、buffers / bytes / time の3制限すべてを明示すること。

### 6.4 ペーシング待ちの上限なし（RTMP/WHEP/SRTフリーズ）

症状: 改善したと思ったらフリーズする。

原因: ペーシング待ちに上限が無く、メディア時刻が前方へ跳ぶとその分だけ画面が止まる。待ちループが stop フラグも見ていなかった。

対策: 待ち2秒超で再アンカーして即push、stopで即抜ける、再生開始時にペーサーリセット（v221 RTMP、v222 SRT/WHEP）

### 6.5 DASH BBB 大きなフレーム飛び（MPP errinfo誤判定）

症状: フレーム番号が126→182、481→547のように飛ぶ。音声は途切れない。急な画面変化で止まるように見える。セグメント境界（120/480）の直後で崩れ、次IDR（180/540）の直後で復帰する。

切り分け: 実画面再生中の3ログ（qpabr / qpdiag / qpdec）で、ソース出力30.0fps・resyncs=0・skips=0、queue1出力30.0fps・gap最大約160ms、デコーダ err が決定的に増加（累計 in=1955 / out=1324 / err=573、修正前後・fakesink実画面とも完全一致）、postのpush最大約80msでsink側の長時間ブロックなし。原因は mppvideodec 内部か demux_fmp4 の段にあると確定した。

さらに切り分け: decode_put_packet は put_fail=0（全AU受理）。errは全てerrinfo、discard=0。errランは決定的に再現（例: frame131〜179 len46、484〜539 len56、次IDRで復帰）。AUサイズはソースsampleと完全一致、ffmpeg参照デコードは正常。RGAなし（NV12）でも同一errラン。320x180はほぼ全滅、640x360はerr少なめ。BBBビットストリーム自体は単純（I/Pのみ、Bフレームなし、単一スライス、480x270固定、High、pic_order_cnt_type=2、frame_num 4bit、max_ref=2）

A/Bで効果が無かった対策: AUバッファ64保持、split mode init前設定、DISABLE_DPB_CHECK（ret=-1）、DIS_ERR_CLR_MARK（ret=-1）、IMMEDIATE_OUT単体、PRESENT_TIME_ORDER、PARSER_FAST_MODE、ENABLE_FAST_PLAY、直列化（停滞＋err残存）

原因: MPPが無傷のGOP末尾フレームにerrinfoを誤って付け、デコーダが破棄していた。demux_fmp4側に問題は無かった。本体性能の問題ではない。

対策: DASHのみ MPP_DEC_SET_DISABLE_ERROR を有効化（disable-error=true、v230）。BBB 480x270 70秒で err 573→0、out約29〜30fps、出力gap最大約2秒→0.33秒。出力フレームは参照デコードとY/U/V平均一致。320x180もerr=0。

残る小さい欠落: 同じ箇所で数フレームが欠ける（70秒で pts_missing=57、最大gap 8フレーム）。大きな飛びは消えたが、小さい飛びは残る。完全解消にはソフトウェアデコーダ同梱等が要るが、機器にSW H.264デコーダは無く、容量・範囲の都合で入れていない。

適用範囲: DASHとWHEPのみ。HLS/SRT/RTMPとライブ系は、パケットロス時に緑画面よりフリーズ優先を維持するため errinfo破棄のまま。

### 6.6 DPBバースト出力（Tears of Steel / WHEP）

症状: Tears of Steelが約0.7秒止まって飛ぶ。WHEPが0.5秒流れ止まる→高速再生の繰り返し。BBBは直っているのにTearsは直っていない、という形で現れた。

原因: Tears（448x200、Constrained Baseline、I/Pのみ、GOP96）はSPSの max_num_ref_frames=16（BBBは2）。MPPがDPBに約17フレーム溜めてバースト出力するため、出力gapが毎5秒窓で707〜711msに固定され、後段leaky queueで約0.8fps分を落としていた。err=0、pts_missing=0で、BBBのerr誤判定とは別原因。共通処理（isDash分岐、disable-error）自体は全DASH共通で正しく入っていた。

WHEPも同型で、出力gap 250〜314ms、解像度切替時にerrinfo破棄があった。

対策: DASH共通とWHEPのみ immediate-out=true（MPP_DEC_SET_IMMEDIATE_OUT、DPBリオーダ待ちなしで即時出力）。WHEPは disable-error も併用。

証拠: Tears出力gap最大 707ms→122〜176ms、queue2破棄なし、24.0fps、err=0。WHEP gap最大 64〜83ms（解像度切替の窓だけ148ms）、err=0、24fps。BBB回帰なし（err=0、30fps）

### 6.7 Bフレーム表示順（Envivio）

症状: Envivioが0.2秒流れ止まる→高速再生の繰り返し。

原因: EnvivioはBフレームあり（I P B B B P…）。immediate-out が表示順でなくデコード順に出していたため、絵が前後して止まる／飛ぶ見え方になっていた。immediate-outを切ると今度はDPBバースト（出力gap約290ms）になる。

対策: mppvideodec にPTS順序バッファ＋放出スレッドを追加。immediate-outのまま250ms遅らせてPTS順・壁時計ペーシングで放出する。

証拠: Envivio gap最大45〜53ms、gaps50ほぼ0、pts_missing=0、25fps、err=0。BBB gap最大36〜37ms・err=0、Tears gap最大44〜46ms・err=0・pts_missing=0で回帰なし。

### 6.8 RTSP 1秒毎フレーム欠け・音なし・フリーズ（回帰の連鎖）

RTSPは方式固有の配信形（約1秒バースト＋約300ms停止、約25fps）のため、他方式の形を流用すると壊れる。バージョンごとの経緯は次のとおりである。

| バージョン | 形と結果 |
|---|---|
| v210 | 症状なし。非leaky queue、両sink既定（sync=true async=true、プリロールで基準時刻を合わせる）。ただし映像はフルサイズCPU変換 |
| v211 | RGA縮小・RGBx化とあわせて、leaky queue 3枚＋sync=false に統一した。ここで回帰が入った。バーストがqueueを溢れさせて毎秒フレームを捨てる。機器実測で v211形は480枚/22秒、修正形は568枚（25.1fps）。約15%のフレームが落ちていた。これが「1秒毎にちょっと止まる」原因である |
| v212 | 実験画面（他AIボタン）と ai_voice.py 追加のみで、RTSP経路は無変更。回帰はv212ではなくv211である |
| v234 | 非leaky queue＋sync=true に戻したが、async=false が残っていた。プリロール前に再生開始扱いになり、映像・音声とも遅延バッファとして捨てられた。症状は映像カクカク＋音なし。「A lot of buffers are being dropped」警告が約5分で41回 |
| v235 | 両sinkをv210と同じ既定（sync=true async=true）に戻し、ユーザーが「RTSPは直った」と確認 |
| v237 | async=true のプリロール待ちで、音声側の最初のバッファが来ないと映像も出ず、切替時の破棄でGUIスレッドが止まる経路への対策として、sync=true async=false max-lateness=-1＋leaky 30バッファにした。フリーズは解消したがRTSPから音が出なくなった。あわせて画面heartbeat watchdogと、run-home.sh のSIGKILL残留対策を入れた |
| v238 | alsasink sync=false で音を出そうとしたが、音声クロックで映像sinkのペーシングが働かなくなり、カクカクが復活した。音声自体は健全（14秒キャプチャ RMS約2170、max 14011、sink到達47fps）で、sinkがタイムスタンプ待ちになっていたのが音なしの形である |
| v239 | ユーザーが「直った」と確認したv235の形に正確に戻した（非leaky queue、両sink sync=true async=true）。フリーズ対策の画面watchdogは残した。結果、RTSPは音・滑らかさともOK |

教訓は次のとおりである。RTSPでは「非leaky queue＋sync=true async=true」の形で動作する。片方だけ変えると、音なし・カクカク・フリーズのどれかになる。他方式は逆で、sync=true にすると固まる。

### 6.9 ログI/Oと騒音測定の周期負荷

症状: RTSPが1秒毎にちょっと止まる。診断ログを追加したバージョンで悪化した疑い。

原因1: v230で mppvideodec 共通部に入った診断がRTSPでも動いていた。RTSPはcapsにframerateが無くfps既定30扱いなのに、channel 4は約25fpsでPTSが50ms刻みになるため、pts-gap判定が約10回/秒発火し、デコーダスレッド内で毎回 fopen/fprintf/fclose していた。/tmp/qpdec.log にpts-gap行が937行溜まっていたのが証拠（err=0、put_fail=0でデコード自体は正常）

原因2: 純正 analyze_noise.sh が1秒録音＋soxを約1.1秒周期でforkし続けていた。通話中は停止済みだったが、動画再生中は止まっていなかった。

対策: pts-gapはカウントのみにして毎回のログ書き込みを廃止（5秒サマリは維持）、AU指紋スキャンを先頭256バイトに制限、動画ページで騒音測定を一時停止（v231）、診断ログ自体を初期offにして時計タップで切り替える形にした（v239）

証拠: ログoffでRTSPを25秒再生しても /tmp/qpdec.log が1バイトも増えないこと、ログonでは記録されRTSPは25fps・err=0で再生できることを機器確認済み。

### 6.10 qpdiag の caps 交渉失敗（音だけ出て映像が出ない）

症状: try-home直後にDASHの音だけ流れ、映像が出ない。

原因: v225で足した qpdiag が caps query にANYテンプレートで答え、capsイベントを中継しなかったため、qtvideosink の交渉が失敗し映像分岐が無効化された（flow=-5）。音声だけ続いた。

証拠: fakesink実測では交渉が不要なため再現しなかった。実パイプライン形状（qpdiag x2＋capsfilter＋videoconvert）で初めて出た。

対策: qpdiag にイベント中継と query proxy を入れた（qpvolume v182と同じ形、v227）。DASH実パイプライン12秒でエラーなし、post 30.4fps、out 30.4fps。

教訓: パススルー要素はイベント中継とquery proxyの両方が要る。fakesink確認だけでは caps 交渉失敗を見逃す。

### 6.11 認証と方式判定の誤り

KVM-over-IP device MJPEG: 401で WWW-Authenticate が返らないため、souphttpsrc は認証を再送しない。ログイン＋Cookie方式で解決（第4.2章）

souphttpsrc は Cookie の extra-headers を落とし、cookiesプロパティも文字列設定不可。qphttpsrc 自作で解決。

auth判定をパス形状で行っていたため、WHEPデモにKVM-over-IP device認証が誤付与された。auth参照指定がある配信だけ認証付与に変更（v208）

旧プロセス残留: try-homeが転送だけで画面と muse-button を再起動しないと、旧プロセスが旧コードのまま方式を誤判定し、HLS/DASHが映らない（v210で再起動必須化）。qmlscene重複起動も同型で、run-home.sh は /proc スキャンで旧プロセスを全部止める（v213）。pidfile方式は setsid ラッパーとずれ重複起動したため廃止。

プラグイン未認識: adb pushでmtimeが古いままの新規プラグインをGStreamerレジストリが見落とす。起動時に /tmp/gst-registry.bin を削除する（v210）

### 6.12 SRT無応答の切り分け

症状: SRTが表示されず、メッセージも出ない。

切り分け: 機器からサーバーへSRT handshakeを送っても10秒タイムアウトを繰り返し、素のUDPでも応答なし。pingは通る（約3〜5ms、ロス0%）。streamid有無でも同じ。つまり streamid の書き方ではなく、UDPポートがサーバーアプリに届いていなかった。

PC内テスト（ffplay srt://<lan-ip>:9000、streamid無し）では640x360 30fps＋AAC 48kHzモノラルが再生できたが、スマホ・Qingpingからは繋がらなかった。内部テストOK・外部NGの形で、WindowsファイアウォールのUDP許可か、サーバーが127.0.0.1だけにbindしている可能性が高い。

画面に何も出なかったのは、qpsrtsrc が無限リトライしてエラー投稿しないため。状態をRAMファイルに書き、画面に理由を表示するようにした（v238）

解決: smartphoneでSRTサーバーを建て、Windowsで見えることを確認したうえで、QingpingのURLを srt://<lan-ip>:9000（streamid無し）に変更し、全方式OKを確認した（v240）

### 6.13 その他の調査結果

DASH A/Vセグメント長ずれ: BBBは映像4.000秒/区間、音声4.010667秒/区間で毎区間10.67msずれる。batch_normalize() が映像と音声を混ぜて判定していたため、約12.5分時点で誤リベースする問題があった。映像トラック基準化で解消（v225）。A/Vずれの根本対策は長時間再生の課題として残る（第8章）

producer並列化は不要。セグメント取得13〜190ms、batch queue 12で48秒先読みがある。直列取得が速度を制限しているわけではない。

拡大廃止: 480x270→640x360拡大は帯域の無駄だった。上限キャップ化で転送量約44%削減（v225）

queue2縮小: DASH後段queue 10枚は約9.2MBを固定し、デコーダ出力プールを枯渇させる可能性がある。ペーサーのバースト上限120ms（約4枚）に合わせて4枚にした（v225）

並行セッション競合: ブラウザでKVM-over-IP deviceを見ながらQingpingでも受けると帯域とエンコーダを共有して競合し、5fpsまで落ちる。測定は単一セッションで行い、条件を明記すること。

生1080pフレームをRAM上の /tmp へキャプチャすると機器が再起動したことがある。計数は80x45や160x90等の小キャプチャのみ。

PowerShellの変数展開: adb shell の二重引用符内で $(...) や $d がPowerShell側で展開される。単一引用符で囲むこと。

測定競合: 並行作業でload 3.4〜4.0の状態ではデコーダerrやpost欠けが競合由来か判別できない。単独再生で測ること。

## 7. このデバイスで動作NGになる仕様

以下は「この機器・この実装では動かない、または動かすと壊れる」仕様の一覧である。理由が機器固有のものと、実装範囲のものと、運用上のものを分けて書く。

### 7.1 機器固有でNG

カメラ映像の取得はできない。撮像素子が無く、/dev/video0〜5 はISPノードのみ。丸い部分は照度センサー OPT3004 である。

ブラウザ前提の再生はできない。WebEngine/WebKitが無く、Three.js、dash.js、HLS.js等はそのまま動かない。

Kodiは重すぎて不可、mpv/ffmpeg同梱は容量（空き約44〜46MB）に対して大きすぎる。現行GStreamer＋自作プラグイン方式が前提。

ソフトウェアH.264デコーダは機器に無い。MPPのerr誤判定で欠ける数フレーム（BBBで70秒に57フレーム）の完全解消は、SWデコーダ同梱なしではできない。

有線LANは無い。Wi-Fiのみ。Bluetoothアダプタも列挙なし。

音声再生は排他。動画・通話・アラームが同じスピーカーを使う。動画再生中にアラームが鳴るかは未確認（第8章）

マスターボリュームやマイクゲインのハードウェア制御は無い。音量はソフトウェアゲインで作る。

頻繁なストレージ書き込みはNG。基板実装フラッシュのため、状態・ログ・音声データはRAM上の /tmp に置く。再起動で消える前提。

自動起動は未実装。起動スクリプト置き場が読み取り専用で、文鎮化リスクがあるため手動起動のまま。ファームウェア書き換えはしない。

生1080pフレームのRAMキャプチャは機器再起動の実績がある。計数は小キャプチャのみ。

### 7.2 コーデック・プロトコルでNG

映像コーデックはH.264のみ。H.265/HEVC、VP8、VP9、AV1は再生できない。WHEP/WebRTCでVP8のみのサーバーは非対応。

音声コーデックはAAC（HLS/DASH/SRT/RTMP/RTSP）とOpus（WebRTC/WHEP）のみ。その他の音声コーデックは再生できない。

MJPEGとDirect H.264に音声は無い。音量バーも出ない。

RTSPのUDP transportは失敗する。TCP必須。

RTSPの音声depayloaderに rtpmp4adepay を使うと NOFORMAT になる。rtpmp4gdepay が必須。

decodebin任せではRTSP音声が出ない。caps明示分岐が必須。

KVM-over-IP WebRTCはJanus uStreamer前提。汎用WebRTCはWHEP経路で受ける。WHIP（送信）は未実装。

SRTはcaller接続のみ。listener/rendezvousは未実装。ペイロードはMPEG-TS前提。

RTMPは再生のみ。配信（publish）は未実装。RTMPSの実配信確認は未了。

HLS/DASHの再生中ABR切替はしない。開始時にvariantを1つ選んで固定する。回線変動への追従はしない。

DASH/HLSのDRM（Widevine等）は非対応。

字幕・副音声・多重音声の切替は未実装。

シーク・一時停止・倍速は未実装。ライブ再生専用で、loopsは無限再生指定。

公開SRT再生配信は知られていない。publish ingest URLを入れても映らないのが正常。

### 7.3 パイプライン形でNG（動作が壊れる条件）

| 条件 | 結果 |
|---|---|
| ライブ系（WebRTC/WHEP/Direct/MJPEG/HLS/DASH/SRT/RTMP）に sync=true を付ける | クロック同期で大半のフレームが遅延破棄され固まる。DASHでは60枚/20秒まで悪化した実測がある |
| RTSPに sync=false＋leaky小queueを付ける | 1秒バーストが溢れて毎秒フレームが落ちる。RTSPは非leaky queue＋sync=true async=true の形で動作する |
| RTSPで async=false を残す | プリロール前に再生開始扱いになり映像カクカク＋音なしになる |
| RTSPで alsasink sync=false にする | 音声クロックが映像のペーシングをしなくなりカクカクが復活する |
| queueの大きさを max-size-buffers だけで指定する | max-size-bytes / max-size-time の既定値が先に働いて意図どおりにならない。3制限を明示すること |
| qpjanussrc直結（queueなし） | 0フレームになる。workerスレッド分離にleaky queueが必須。破棄はデコード済みフレーム側（後段queue）で行い、AU破棄による参照切れを避けるのが原則 |
| パススルー要素（qpdiag/qpvolume等）でイベント中継とquery proxyを省く | caps交渉が失敗して映像分岐が無効化される。音だけ出て映像が出ない形になる |
| mppvideodec の sink caps に width/height/framerate範囲を入れる | rtph264depay と交差できず not-negotiated になる |
| qpvolume後段のcapsfilterを省く | alsasinkが未交渉で「The stream is in the wrong format」になる |
| RGA blit を非同期（sync_mode=0）にする | 緑フレームが出る。sync_mode=1必須 |
| 奇数寸法（720x405等）のNV12を使う | クロマを壊して緑画面になる。偶数寸法を使う |
| 拡大出力（入力より大きいout-width/out-height） | 帯域の無駄で、後段queueのメモリ固定も増える。上限キャップとして使う |
| disable-error / immediate-out を全方式に広げる | ライブ系でパケットロス時に緑画面が出る可能性がある。現在はDASHとWHEPのみ。広げる場合は方式ごとに実測してからにする |
| ペーシング待ちに上限を付けない | メディア時刻ジャンプで画面が止まる。待ちは2秒で打ち切り、stopフラグで即抜けること |
| 診断ログを常時onにする | デコーダスレッドのI/Oで映像が止まる可能性がある。通常はoff、切り分け時だけon |
| 騒音測定を動画中に止めない | 約1.1秒周期のforkがジッタの原因になる |

### 7.4 認証・設定でNG

credentials.json の中身をAIが取得・閲覧することは禁止。存在・サイズ・日付の確認のみ。

auth指定なしの配信に認証は付かない。KVM-over-IP device系は auth: "pikvm" が必須。逆に、auth指定があるとURL形状によらずその欄の認証が付く。

KVM-over-IP device MJPEGで souphttpsrc のuserinfo認証は効かない。ログイン＋Cookie方式が必須。

stream-type の明示値がURL推定より優先される。URLと違う stream-type を書くと、その方式として再生を試みて失敗する。

max-bitrate-kbps は入ってくるデータを捨てる上限ではない。HLS/DASHはvariant選択、WebRTC/WHEPは申告のみ。KVM-over-IP deviceは申告を無視する。

settings.json の url が空の項目は表示されない。url12以降は読み取らない（url1〜url11まで）

SRTサーバーが外部から届かない形（ファイアウォールでUDP未許可、127.0.0.1 bindのみ）では、機器・スマホから繋がらない。PC内テストOKでも外部OKとは限らない。

### 7.5 運用・測定でNG

try-home後に画面と muse-button を再起動しないと、旧プロセスが旧コードのまま動き新機能が反映されない。

qmlsceneの重複起動は画面を壊す。run-home.sh の /proc スキャン停止を省かないこと。

プラグイン追加時に /tmp/gst-registry.bin を消さないと、新規プラグインが認識されない場合がある。

fakesink計数だけの確認は不十分。クロック同期破棄とcaps交渉失敗が起きないため、実sink・実画面でも確認すること。

並行セッション（ブラウザKVM-over-IP device＋Qingping等）での測定は帯域とエンコーダを共有して競合し、数値が崩れる。単一セッションで測ること。

並行作業でloadが高い状態の測定は、競合由来か不具合か判別できない。

モックをユーザーのWindowsや機器に常駐させない。Mock/ フォルダは配布zipに含めない。

OKな経路は変更しない。変更は対象方式に絞り、他方式のパイプライン文字列不変を差分で示すこと。

自作スクリプト・ソースコードはASCIIのみ。日本語UI文字列はUnicodeエスケープで保持する。

UIアニメーションは原則禁止。例外はページスライド遷移とセンサー警告点滅のみ。スクリーンショット方式の遷移は不可。

## 8. 既知の残課題・未確認事項

全方式OK確認済みのうえで残るものは次のとおり。いずれも通常再生を妨げるものではない。

- BBBで数フレームの小さい飛びが残る（70秒で pts_missing=57、最大gap 8フレーム）。完全解消にはSWデコーダ等が要る
- DASH A/Vタイムラインずれの根本対策。BBBは毎区間10.67msずれ、10分で約1.7秒になる計算。長時間再生での実影響は未測定
- WHEPは映像だけペーシングし音声は未ペーシング。GST_BUFFER_DURATION 未設定
- 動画再生中にアラームが鳴るか未確認。動画がスピーカーを排他保持するため無音の可能性がある。アラーム自体は鳴ること・カスタム画面から止められることを確認済み
- RTMPS、SRT listener、WHIP、DRM、字幕、シーク等は未実装（第7.2章）
- Gemini/Museドロップダウン、Gemini第一声、切替の滑らかさ等、動画以外の確認事項は別途残る。Gemini側から切断信号は来ない形で、現状のままでよいとユーザーが判断済み
- 家電系全部（recorderレコーダー、video switcher、lighting sync、smart plugプラグミニ、soundbar）の追加意向があるが着手順未決定・未実装
- 自動起動は未実装。安全な戻し方が設計できるまで手動起動のまま

## 9. ビルドと反映

### 9.1 プラグインのビルド

ツールチェーン: zig cc（python -m ziglang cc -target aarch64-linux-gnu.2.29）

前提: GStreamer 1.18.5 / glib 2.64 の公式ヘッダ、Rockchip MPP公式ヘッダ。機器ライブラリ用のSONAMEスタブをスクリプト内で生成する。

GST_DISABLE_GST_DEBUG 必須。

SRTプラグインのみ libsrt を静的リンクし、C++ランタイムはzigのlibc++を使う。

AACプラグインは faad2 ソースを内蔵する。

代表的なビルド手順は次のとおり。

>     cd Analysis
>     sh build-qpabrsrc.sh
>     sh build-qprtmpsrc.sh
>     sh build-qpjanussrc.sh
>     sh build-qpsrtsrc.sh
>     sh build-mppdec.sh

生成された .so を gst-plugins/ へ置き、try-home.ps1 で機器へpushする。プラグイン単体の確認は機器上で次の形で行う。

>     GST_PLUGIN_PATH=/userdata/qingping-home/gst-plugins GST_REGISTRY=/tmp/gst-registry.bin gst-inspect-1.0 mppvideodec

### 9.2 パック作成と実機反映

前のバージョンのzipを展開し、変更ファイルを qingping-home-all-in-one/ へコピーして再zipする運用。バージョン番号は1つだけを現行とし、古いzipは捨てるよう明示する。

Analysis/ フォルダには調査・分析用ファイル（プラグインソース、ビルドスクリプト、テスト、本文書）を残す。配布zipにも含める。Mock/ は含めない。

Windows側の反映コマンド一式（zip名は読み替え）は次のとおり。adb.exe と AdbWinApi.dll / AdbWinUsbApi.dll はDesktopに置く前提。ダウンロードした .ps1 は Mark of the Web でブロックされるため ExecutionPolicy Bypass が必要。

>     cd C:\Users\windows\Desktop\qingping-home-all-in-one
>     .\adb.exe kill-server
>     cd..
>     Remove-Item -Recurse -Force .\qingping-home-all-in-one
>     Expand-Archive C:\Users\windows\Downloads\<zipname>.zip -DestinationPath C:\Users\windows\Desktop
>     cp adb.exe,AdbWinApi.dll,AdbWinUsbApi.dll .\qingping-home-all-in-one\
>     powershell -ExecutionPolicy Bypass -File .\qingping-home-all-in-one\try-home.ps1

try-home.ps1 は転送後に run-home.sh を実行して画面と muse-button を再起動し、機器側で記録済みのチャンネル別音量を引き継ぐ。credentials.json はpushも上書きもしない。

### 9.3 ローカル検証

Python: py_compile。QML: 括弧対応チェックと、機器上 offscreen での最小ロード確認。

プラグイン: 機器の /tmp へ転送して gst-inspect と最小パイプラインで実測し、テストファイルは削除する。fakesink計数だけでなく実sink経路でも確認すること。

ペーサー: Analysis/qppace_test.c（gccのみで実行可）、Analysis/sim_dash_pacer.py、Analysis/syntax-check-plugins.sh。

実機提出前にローカル検証し、検証済み範囲と実機でしか分からない範囲を分けて伝えること。

## 10. ファイル構成（動画関係）

| ファイル | 内容 |
|---|---|
| VideoLayer.qml（約499行） | 動画パイプライン組み立て。方式判定、queue条件、disable-error / immediate-out の適用範囲、SRTステータス表示 |
| Home.qml | 動画ページUI。ドロップダウン、音量バー、時計タップのログ保存トグル、2秒遅延開始、騒音測定停止通知 |
| muse-button.py | /video-list、/video-url、/video-volume、/video-state、/log-state、KVM-over-IP device認証、画面heartbeat watchdog |
| settings.example.json | 動画設定の形式を示すファイル。settings.json 実物は機器側とプロジェクト側にあり、本文書には含めていない |
| gst-plugins/ | 自作プラグイン9点のバイナリ |
| Analysis/ | プラグインソース（gst*.c）、qppace.c/h、qppace_test.c、sim_dash_pacer.py、syntax_check.c、syntax-check-plugins.sh、build-*.sh、FIX-NOTES-v218.md、RTMP-SRT.md、本文書 VIDEO-REPORT-v240.md |
| Mock/ | モックJanus等。配布zipに含めない |

## 11. バージョンの経緯（動画関係の要点）

| バージョン | 内容 |
|---|---|
| v198〜v206 | RGA縮小・RGBx化、クロック同期フリーズ解消、Direct H.264 2.6fps→29.6fps、WebRTCフリーズ解消 |
| v208 | auth参照方式に変更。WHEPデモへのKVM-over-IP device認証誤付与を解消 |
| v209〜v213 | HLS/DASH/SRT/RTMP対応、max-bitrate-kbps、動画開始2秒遅延、try-home再起動必須化、緑フレーム解消、qmlscene重複起動解消 |
| v214 | チャンネル別音量記録。queue拡大（後に無効と判明） |
| v218〜v222 | qppaceペーサー統合、queue max-size-bytes=0、ペーシング待ち上限・stop確認 |
| v223 | qppace 120msキャッチアップ。機器実測は安定したが実画面症状は不変で、段ごとの計測が必要と判明 |
| v225 | qpdiag/qpdec計測、拡大廃止、DASH queue2 10→4、batch_normalize映像基準化、IDR判定厳格化 |
| v227 | qpdiag caps交渉修正。音だけ出て映像が出ない不具合を解消 |
| v228 | 別DASH 2件（Tears of Steel、Envivio）追加。url11まで拡張 |
| v229 | DASH queue1 max-size-time=0。実画面3ログで原因をデコーダ段に確定 |
| v230 | DASH disable-error。BBB大きな飛び解消をユーザー確認 |
| v231 | pts-gapログ廃止、動画中騒音測定停止 |
| v232〜v233 | SRT URL設定（サーバー無応答で未確認） |
| v234〜v235 | RTSP形の試行錯誤。v235でユーザー確認「RTSPは直った」 |
| v236 | DASH immediate-out。Tears of SteelのDPBバースト解消 |
| v237 | RTSPフリーズ対策、画面heartbeat watchdog、run-home SIGKILL残留対策 |
| v238 | Envivio Bフレーム順序バッファ、WHEP disable-error/immediate-out、SRT失敗理由の画面表示。RTSP音なし対策でカクカク復活 |
| v239 | RTSPをv235形に戻す。診断ログ初期off＋時計タップトグル＋「ログ保存中」表示。SRT以外全部OKをユーザー確認 |
| v240 | SRT宛先をsmartphone側サーバーに変更。全11チャンネル・9方式OKをユーザー確認 |
