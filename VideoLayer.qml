import QtQuick 2.12
import QtMultimedia 5.12

// Video layer. H.264 is decoded by the custom mppvideodec
// GStreamer plugin (Rockchip MPP hardware decoder) and AAC
// audio by the custom qpaacdec plugin (faad2), both in
// /userdata/qingping-home/gst-plugins. RTSP must use TCP on
// this device (UDP transport setup fails), so the pipeline
// is spelled out instead of passing the bare URL. Branches
// are selected by caps (media=video/audio): decodebin only
// exposed the video stream for this source, and the audio
// depayloader must be rtpmp4gdepay (MPEG4-GENERIC), not
// rtpmp4adepay (MP4A-LATM).
//
// Volume: Video.volume only drives Qt's own audio sink bin,
// which this explicit alsasink branch bypasses (verified on
// device). The custom qpvolume element reads the gain from
// /tmp/qingping-video-volume a few times per second, so the
// volume bar changes loudness live with no stream restart.
//
// Aspect: "16:9" / "4:3" stretch the picture into a box of
// that ratio fitted in this item's own area and centered
// (720x405 / 720x540 on the full-screen video page, whose
// loader is 720x720; the TV page loader is smaller, and
// hard-coding 720 here made the picture spill over the
// status line above and the remote rows below it);
// "default" keeps the source ratio (PreserveAspectFit,
// full area). Set per channel via urlN.aspect in
// settings.json.
Item {
    property string url: ""
    property string aspect: "16:9"
    // settings.json urlN.stream-type: "RTSP" / "MJPEG" /
    // "Direct H.264" / "WebRTC" / "WHEP" / "HLS" / "DASH" /
    // "SRT" / "RTMP". Explicit wins; empty falls back to
    // guessing from the URL shape below.
    property string codec: ""
    // settings.json urlN.max-bitrate-kbps; 0 = unset.
    // HLS/DASH: variant cap (passed as bits/s). WebRTC/WHEP:
    // SDP b=AS + RTCP REMB declaration (passed as kbit/s).
    property int maxBitrateKbps: 0
    anchors.fill: parent
    Video {
        id: vid
        property var ratio: {
            var m = /^(\d+):(\d+)$/.exec(aspect);
            return m ? [parseInt(m[1]), parseInt(m[2])] : null;
        }
        width: ratio ? Math.min(parent.width,
                                parent.height
                                * ratio[0] / ratio[1])
                     : parent.width
        height: ratio ? width * ratio[1] / ratio[0]
                      : parent.height
        anchors.centerIn: parent
        autoPlay: true
        muted: false
        loops: MediaPlayer.Infinite
        fillMode: ratio ? VideoOutput.Stretch
                        : VideoOutput.PreserveAspectFit
        // http/https: MJPEG (multipart/x-mixed-replace, e.g.
        // KVM-over-IP device /streamer/stream). The device has souphttpsrc
        // and jpegdec but no multipartdemux, so the custom
        // qpmpdemux plugin extracts JPEG frames. ssl-strict
        // off for self-signed certs. KVM-over-IP device answers 401 with
        // no WWW-Authenticate challenge, so souphttpsrc
        // never retries with credentials from the location
        // URL or user-id/user-pw (verified on device with
        // a mock server). muse-button therefore logs in to
        // KVM-over-IP device (POST /api/auth/login) and appends the
        // session token as a #auth_token= fragment; it is
        // passed to the custom qphttpsrc element, which
        // strips it and sends it as a Cookie header
        // (souphttpsrc drops Cookie extra-headers and its
        // cookies property is not string-settable, verified
        // on device). Fallback userinfo is sent by qphttpsrc
        // as Authorization plus X-KVMD-User/Passwd headers.
        // No audio branch
        // (MJPEG has none).
        // ws/wss: KVM-over-IP direct H.264 (kvmd media WebSocket,
        // e.g. wss://user:pass@host/api/media/ws?video=h264).
        // The custom qpkvmdsrc plugin speaks the protocol and
        // feeds H.264 access units to mppvideodec. No audio.
        // wss://host/janus/ws: KVM-over-IP WebRTC (Janus uStreamer).
        // The custom qpjanussrc plugin does Janus signaling,
        // ICE, DTLS-SRTP and H.264/Opus depacketization;
        // video pad -> mppvideodec, audio pad (S16LE 48kHz
        // stereo PCM) -> qpvolume -> alsasink, so the volume
        // bar works like RTSP.
        // http(s) WHEP: same qpjanussrc element in WHEP
        // mode (POST SDP offer, generic WebRTC egress);
        // same pipeline shape as Janus.
        // HLS/DASH: custom qphlssrc/qpdashsrc (one plugin,
        // libgstqpabrsrc.so), H.264 AU video + AAC ADTS
        // audio. SRT: custom qpsrtsrc (MPEG-TS payload,
        // same pads). RTMP: custom qprtmpsrc (H.264 AU +
        // AAC raw with codec_data). All four share the
        // pipeline shape below: leaky queues, RGA downscale
        // in mppvideodec, qpaacdec -> qpvolume -> alsasink,
        // sync=false async=false on both sinks (live source;
        // async=false so a missing audio/video pad cannot
        // stall preroll of the other branch).
        property string urlPath: url.toLowerCase()
                                    .split("?")[0].split("#")[0]
        property bool isHls: codec !== "" ? codec === "HLS"
                             : urlPath.slice(-5) === ".m3u8"
        property bool isDash: codec !== "" ? codec === "DASH"
                              : urlPath.slice(-4) === ".mpd"
        property bool isSrt: codec !== "" ? codec === "SRT"
                             : url.indexOf("srt://") === 0
        property bool isRtmp: codec !== "" ? codec === "RTMP"
                              : (url.indexOf("rtmp://") === 0
                                 || url.indexOf("rtmps://") === 0)
        property bool isAbrEtc: isHls || isDash || isSrt || isRtmp
        property string abrSrc: isHls ? "qphlssrc"
                                : isDash ? "qpdashsrc"
                                : isSrt ? "qpsrtsrc" : "qprtmpsrc"
        // Only HLS/DASH take a variant cap (bits/s); unset
        // keeps the element default (1000000).
        property string abrCap: (isHls || isDash)
                                && maxBitrateKbps > 0
                                ? " max-bitrate="
                                  + (maxBitrateKbps * 1000) : ""
        property bool isWhep: codec !== "" ? codec === "WHEP"
                              : ((url.indexOf("http://") === 0
                                  || url.indexOf("https://") === 0)
                                 && url.toLowerCase()
                                        .indexOf("whep") >= 0)
        property bool isHttp: codec !== "" ? codec === "MJPEG"
                              : ((url.indexOf("http://") === 0
                                  || url.indexOf("https://") === 0)
                                 && !isWhep && !isHls && !isDash)
        property bool isWs: codec !== ""
                            ? (codec === "Direct H.264"
                               || codec === "WebRTC")
                            : (url.indexOf("ws://") === 0
                               || url.indexOf("wss://") === 0)
        property bool isJanus: codec !== ""
                               ? (codec === "WebRTC"
                                  || codec === "WHEP")
                               : (isWs
                                  && url.indexOf("/janus/ws") >= 0)
        // Reserve, currently unused: extra-headers auth
        // builder for a souphttpsrc-style pipeline.
        // qphttpsrc/qpkvmdsrc handle auth themselves,
        // so nothing references httpAuth; uncomment
        // the block below if such a pipeline returns.
        // property string authToken: {
        // var m = /#auth_token=([^&#]*)/.exec(url);
        // return m ? m[1] : "";
        // }
        // property string cleanUrl: url.replace(/#.*$/, "")
        property string escUrl: url.replace(/\\/g, "\\\\")
                                   .replace(/"/g, "\\\"")
        // function dec(s) {
        // try { return decodeURIComponent(s); }
        // catch (e) { return s; }
        // }
        // // [cleanUrl, user, pass, hasAuth] for http/https.
        // // userinfo is percent-decoded for user-id/user-pw.
        // property var httpParts: {
        // var m = /^(https?):\/\/([^\/\?#]*)((?:[\/?#].*)?)$/
        // .exec(cleanUrl);
        // if (!m)
        // return [cleanUrl, "", "", false];
        // var auth = m[2];
        // var at = auth.lastIndexOf("@");
        // if (at < 0)
        // return [cleanUrl, "", "", false];
        // var info = auth.substring(0, at);
        // var host = auth.substring(at + 1);
        // var colon = info.indexOf(":");
        // var user = colon >= 0 ? info.substring(0, colon)
        // : info;
        // var pass = colon >= 0 ? info.substring(colon + 1)
        // : "";
        // return [m[1] + "://" + host + m[3],
        // dec(user), dec(pass), true];
        // }
        // function b64(s) {
        // var chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
        // + "abcdefghijklmnopqrstuvwxyz"
        // + "0123456789+/";
        // var bytes = unescape(encodeURIComponent(s));
        // var out = "";
        // for (var i = 0; i < bytes.length; i += 3) {
        // var a = bytes.charCodeAt(i);
        // var b = i + 1 < bytes.length
        // ? bytes.charCodeAt(i + 1) : 0;
        // var c = i + 2 < bytes.length
        // ? bytes.charCodeAt(i + 2) : 0;
        // out += chars.charAt(a >> 2);
        // out += chars.charAt(((a & 3) << 4) | (b >> 4));
        // out += i + 1 < bytes.length
        // ? chars.charAt(((b & 15) << 2)
        // | (c >> 6)) : "=";
        // out += i + 2 < bytes.length
        // ? chars.charAt(c & 63) : "=";
        // }
        // return out;
        // }
        // // extra-headers fragment; "=" in values must be
        // // escaped for the GstStructure parser (verified).
        // function hdrVal(v) {
        // return "(string)\\\"" + v.replace(/=/g, "\\=")
        // + "\\\"";
        // }
        // property string httpAuth: {
        // var fields = [];
        // if (authToken !== "")
        // fields.push("Cookie=" + hdrVal(
        // "auth_token=" + authToken));
        // if (httpParts[3]) {
        // fields.push("Authorization=" + hdrVal(
        // "Basic\\ " + b64(httpParts[1] + ":"
        // + httpParts[2])));
        // fields.push("X-KVMD-User=" + hdrVal(httpParts[1]));
        // fields.push("X-KVMD-Passwd="
        // + hdrVal(httpParts[2]));
        // }
        // return fields.length
        // ? " extra-headers=http-headers,"
        // + fields.join(",")
        // : "";
        // }
        source: url === "" ? ""
            : isAbrEtc
              ? "gst-pipeline: " + abrSrc + " location=\""
                + escUrl + "\"" + abrCap + " name=s"
                // Bigger jitter queues absorb bursts so
                // leaky drops (reference breaks) are rarer.
                // sync=false on the sinks: segment PTS jumps
                // make a sync=true sink wait (measured on
                // device: DASH 60 frames/20s with sync=true
                // vs 460 with sync=false).
                // max-size-buffers alone is not enough:
                // GStreamer's queue max-size-bytes defaults
                // to 200 KiB, which binds long before the
                // buffer count (one decoded 640x360 RGBx
                // frame is 921600 bytes), so the post
                // decoder queue would hold a single frame
                // and drop the head on every new frame.
                // max-size-bytes=0 (DASH/RTMP here, WHEP
                // below) makes the buffer count the real
                // limit.
                + " s.video ! queue leaky=2 max-size-buffers="
                + ((isDash || isRtmp) ? "90" : "30")
                + ((isDash || isRtmp) ? " max-size-bytes=0" : "")
                // Queue max-size-time defaults to 1 s,
                // which would cap the DASH 90-buffer (3 s)
                // queue at about 30 buffers; 0 disables it.
                // DASH only.
                + (isDash ? " max-size-time=0" : "")
                // DASH only: qpdiag counters before the
                // decoder (queue output) and before the sink
                // (sink arrival), logged to /tmp/qpdiag.log.
                // With qpabr.log and /tmp/qpdec.log this
                // shows which stage drops frames.
                + (isDash ? " ! qpdiag label=pre" : "")
                + " ! mppvideodec out-width=640 out-height=360"
                + " out-format=RGBx"
                // DASH only: MPP marks intact GOP tails
                // errinfo (deterministic, up to 56 frames
                // on BBB) and the decoder would drop them,
                // jumping the picture. disable-error turns
                // off MPP sw/hw error marking; output then
                // matches the reference decode. HLS/SRT/RTMP
                // and the live paths keep errinfo dropping.
                + (isDash ? " disable-error=true" : "")
                // DASH only: streams with many reference
                // frames (Tears of Steel: max_num_ref_frames
                // =16) make MPP hold decoded frames in the
                // DPB and release them in bursts (output gap
                // a steady 707 ms at 24 fps, err=0, no PTS
                // missing), freezing then jumping the
                // picture. immediate-out outputs each frame
                // as decoded. Other branches keep default
                // output timing.
                + (isDash ? " immediate-out=true" : "")
                + " ! queue leaky=2 max-size-buffers="
                // DASH post-decoder queue is 4: 10 decoded
                // RGBx frames pin about 9.2 MB and can starve
                // the decoder output pool; the pacer burst
                // cap is 120 ms (about 4 frames), so 4
                // absorbs it with less memory and less A/V
                // delay. RTMP uses 10.
                + (isDash ? "4" : isRtmp ? "10" : "3")
                + ((isDash || isRtmp) ? " max-size-bytes=0" : "")
                + (isDash ? " ! qpdiag label=post" : "")
                + " ! qtvideosink sync=false async=false"
                + " s.audio ! queue leaky=2 max-size-buffers=20"
                + " ! qpaacdec ! audioconvert ! audioresample"
                + " ! qpvolume"
                + " ! audio/x-raw,format=S16LE,rate=48000"
                + ",channels=2 ! alsasink sync=false async=false"
            : isJanus
              ? "gst-pipeline: qpjanussrc location=\""
                + escUrl + "\""
                // Only when max-bitrate-kbps is set: declare
                // the cap (SDP b=AS + RTCP REMB). Unset means
                // no declaration.
                + (maxBitrateKbps > 0
                   ? " max-bitrate-kbps=" + maxBitrateKbps : "")
                + " name=j"
                // Queue decouples the qpjanussrc worker
                // from decode/display; without it frames
                // stall (measured 0 frames in 20s). 30
                // buffers pre-decoder absorb jitter (fewer
                // AU drops breaking references), leaky 3
                // post-decoder; no videoscale (Qt scales
                // the texture).
                + " j.video ! queue leaky=2 max-size-buffers="
                + (isWhep ? "90" : "30")
                // WHEP max-size-bytes=0: see the queue note
                // at the HLS/DASH branch above.
                + (isWhep ? " max-size-bytes=0" : "")
                // RGA hardware downscale and NV12 -> RGBx
                // conversion inside mppvideodec (1080p ->
                // 640x360 RGBx), avoiding full-size CPU
                // copy/convert that limits playback to a
                // few fps. No videoconvert on this path.
                + " ! mppvideodec out-width=640 out-height=360"
                + " out-format=RGBx"
                // WHEP only (KVM-over-IP WebRTC unchanged): WHEP
                // streams can be held in the MPP DPB and
                // released in bursts (Millicast demo: output
                // gap 250-314 ms on device), showing 0.5 s
                // flow, stop, fast repeat, plus errinfo
                // drops on resolution switches.
                // disable-error + immediate-out measured
                // gap_max 46-49 ms, gaps50=0, pts_missing=0.
                + (isWhep ? " disable-error=true"
                            + " immediate-out=true" : "")
                // sync=false on both sinks: the pipeline
                // clock starts at play(), seconds before
                // Janus connect + keyframe, so frames arrive
                // "late" against running time and GstBaseSink
                // drops most of them (max-lateness), freezing
                // the picture. Live source: display and play
                // on arrival instead.
                + " ! queue leaky=2 max-size-buffers="
                + (isWhep ? "10" : "3")
                + (isWhep ? " max-size-bytes=0" : "")
                + " ! qtvideosink sync=false async=false"
                + " j.audio ! queue leaky=2 max-size-buffers=20"
                + " ! audioconvert"
                + " ! audioresample ! qpvolume"
                + " ! audio/x-raw,format=S16LE,rate=48000"
                + ",channels=2 ! alsasink sync=false async=false"
            : isWs
              ? "gst-pipeline: qpkvmdsrc location=\""
                + escUrl + "\""
                // Same shape as the Janus path. RGA
                // downscale + NV12 -> RGBx inside
                // mppvideodec (no full-size CPU videoconvert)
                // and qtvideosink sync=false (live source,
                // display on arrival; qpkvmdsrc PTS is
                // elapsed time since connect, so no PTS
                // re-origin is needed). Small leaky queue
                // after the decoder drops decoded frames
                // instead of access units, so the reference
                // chain stays intact (measured on device,
                // KVM-over-IP device Direct 160x90, 25s: 740 frames,
                // 29.6fps).
                + " ! mppvideodec out-width=640 out-height=360"
                + " out-format=RGBx"
                + " ! queue leaky=2 max-size-buffers=3"
                + " ! qtvideosink sync=false async=false"
            : isHttp
              ? "gst-pipeline: qphttpsrc location=\""
                + escUrl + "\""
                + " ! qpmpdemux ! jpegdec"
                + " ! videoscale ! video/x-raw,width=640,height=360"
                + " ! videoconvert ! queue leaky=2 max-size-buffers=3"
                + " ! qtvideosink sync=false async=false"
              : "gst-pipeline: rtspsrc location=\""
                + escUrl
                + "\" protocols=tcp latency=200 name=s"
                + " s. ! application/x-rtp,media=video ! queue"
                + " ! rtph264depay"
                + " ! mppvideodec out-width=640 out-height=360"
                // RTSP only: the video switcher delivers about one second
                // of frames in a burst, then pauses about
                // 300 ms. A leaky queue with sync=false
                // overflows on the burst and drops frames
                // every second (measured on device: 480
                // frames in 22 s vs 568 for this shape;
                // source is 25 fps). So RTSP uses a
                // non-leaky queue (backpressure instead of
                // dropping) and both sinks at their defaults
                // (sync=true async=true): sync paces display
                // by PTS, preroll aligns base time after
                // connect, and the audio clock paces the
                // video sink so late audio is not dropped.
                // Do not add async=false, leaky, or
                // max-lateness here: each was measured on
                // device to break RTSP (choppy picture,
                // repeated buffer-drop warnings, or no audio
                // at all). If preroll ever stalls on a
                // missing first audio buffer, the screen
                // watchdog in muse-button.py restarts
                // qmlscene. Other branches keep leaky +
                // sync=false: their PTS is arrival based and
                // sync=true froze them.
                + " out-format=RGBx"
                + " ! queue ! qtvideosink"
                + " s. ! application/x-rtp,media=audio ! queue"
                + " ! rtpmp4gdepay ! aacparse ! qpaacdec"
                + " ! audioconvert ! audioresample"
                + " ! qpvolume"
                // Pin the format alsasink negotiates to;
                // without it qpvolume left alsasink
                // unnegotiated ("stream is in the wrong
                // format"). audioconvert/audioresample
                // upstream convert any source to this.
                + " ! audio/x-raw,format=S16LE,rate=48000"
                // alsasink also stays at sync=true
                // async=true defaults; see the RTSP note
                // above (sync=false here brought back the
                // choppy picture, async=false silenced it).
                + ",channels=1 ! alsasink"
    }
    property alias errorString: vid.errorString
    // SRT only: qpsrtsrc reconnects forever without an
    // element error, so a dead server would be a black
    // screen with no message. It writes its state to a
    // RAM file;
    // poll it while an SRT channel is open and let Home.qml
    // show it where video errors are shown.
    property string statusText: ""
    Timer {
        interval: 1000
        repeat: true
        running: vid.isSrt && url !== ""
        triggeredOnStart: true
        onTriggered: {
            var xhr = new XMLHttpRequest();
            xhr.onreadystatechange = function() {
                if (xhr.readyState === XMLHttpRequest.DONE)
                    statusText = xhr.responseText || "";
            };
            xhr.open("GET", "file:///tmp/qpsrt-status.txt");
            xhr.send();
        }
    }
}
