# RTMP / SRT sources (qprtmpsrc, qpsrtsrc)

Custom GStreamer source elements for Qingping Air Monitor 2.
The device GStreamer 1.18.5 has no rtmpsrc, srtsrc or
tsdemux (verified with gst-inspect on device; flvdemux,
aacparse, mpegaudioparse and mpg123audiodec do exist,
alawdec/mulawdec do not).

Both elements have always-present `video` and `audio` pads,
a `location` property, `retries` (default -1 = reconnect
forever, 2 s backoff, PTS kept continuous, video dropped
until the next keyframe) and `timeout` (seconds; a session
with no media for 3x this is dropped). Logs go to RAM:
`/tmp/qprtmp.log`, `/tmp/qpsrt.log`. URLs, stream names,
stream ids and passphrases are never logged.

## qprtmpsrc (gstqprtmpsrc.c, libgstqprtmpsrc.so 31816 B)

Pure C, no extra library. Simple RTMP handshake (no Flash
digest handshake), AMF0 connect/createStream/play, chunk
stream reassembly (fmt 0-3, extended timestamps, aggregate
messages, ping reply, window acknowledgement), FLV tag
split:

- video pad: `video/x-h264, stream-format=byte-stream,
  alignment=au`. Legacy AVC (codec id 7) and Enhanced RTMP
  `avc1` fourcc; AVCC converted to Annex-B, SPS/PPS from
  the sequence header prepended to keyframes. Width/height
  from onMetaData when present.
- audio pad: AAC as `audio/mpeg, mpegversion=4,
  stream-format=raw` with `codec_data` = ASC (feeds
  qpaacdec directly); MP3 as `audio/mpeg, mpegversion=1,
  layer=3` (needs mpegaudioparse + mpg123audiodec);
  G.711 A-law/mu-law decoded in-element to
  `audio/x-raw, S16LE, 8000 Hz` (no alawdec on device).
- HEVC/VP9/Opus/Speex etc. are dropped with a log line.
- `rtmp://` and `rtmps://` (TLS via device OpenSSL 1.1,
  certificate not verified, SNI sent). App = first path
  segment, stream = the rest; a query string stays attached
  to app or stream (SRS `?vhost=` style, token auth).
  Userinfo is accepted and ignored.

## qpsrtsrc (gstqpsrtsrc.c, libgstqpsrtsrc.so 945936 B)

libsrt 1.5.4 vendored in `srt/` (MPL-2.0), compiled from
source by `build-qpsrtsrc.sh` and linked statically
(bonding and C++11 sync excluded, matching upstream
ENABLE_BONDING=OFF / ENABLE_STDCXX_SYNC=OFF; zig libc++
linked statically). Encryption is ON against the device
OpenSSL 1.1, so passphrase streams work (verified).
Caller mode only. Own minimal MPEG-TS demux (PAT/PMT,
continuity check with partial-PES drop, PES PTS/DTS
33-bit unwrap):

- video pad: same H.264 Annex-B AU caps as above.
- audio pad: AAC ADTS (`audio/mpeg, mpegversion=4,
  stream-format=adts`, frames split out of PES, feeds
  qpaacdec) or MP3.
- HEVC, AC-3 and AAC-LATM (stream type 0x11) are detected
  and logged, not emitted. ffmpeg/OBS SRT output is ADTS.
- Payload must be MPEG-TS (normal SRT live payload).
- Location: `srt://host:port?streamid=...&passphrase=...`
  `&latency=200`. latency is ms; a value >= 10000 is
  treated as microseconds (ffmpeg style). streamid and
  passphrase are percent-decoded. `mode=listener` /
  rendezvous are rejected.
- Stats (Mbps, RTT, loss, drop) logged every 10 s.

Note: the HLS/DASH element (gstqpabrsrc.c) has its own
MPEG-TS demux; the one here is a separate minimal copy so
the two could be developed in parallel. Unifying them is
optional future work.

## Build

    sh build-qprtmpsrc.sh
    sh build-qpsrtsrc.sh

Same rules as the other qp* plugins: zig cc/c++
aarch64-linux-gnu.2.29, GST_DISABLE_GST_DEBUG, SONAME
stub libs (in `stubs-qprtmp/` and `stubs-qpsrt/` so
parallel builds do not clash). libsrt objects are cached
in `srt-obj/` (deletable; a clean build takes ~90 s).
Max GLIBC symbol version is 2.29 (pow), matching the
device. Total added size on device: 977752 B;
`/userdata` free went 45 MB -> 44 MB.

## Pipeline proposals for VideoLayer integration

RTMP (AAC audio, the common case), mirroring the Janus
shape (leaky queues, RGA downscale, sync=false):

    gst-pipeline: qprtmpsrc location="rtmp://host/app/stream" name=s
      s.video ! queue leaky=2 max-size-buffers=10
      ! mppvideodec out-width=640 out-height=360 out-format=RGBx
      ! videoscale ! qtvideosink sync=false
      s.audio ! queue leaky=2 max-size-buffers=20
      ! qpaacdec ! audioconvert ! audioresample ! qpvolume
      ! audio/x-raw,format=S16LE,rate=48000,channels=2
      ! alsasink sync=false

SRT: identical shape with `qpsrtsrc` and an `srt://`
location. Note the audio caps differ (RTMP raw+codec_data
vs SRT ADTS) but qpaacdec accepts both, so the branch
text can be shared.

Caveats for integration:

- If a stream has no audio (or no video), that pad never
  sends caps/buffers. With `sync=false` sinks the other
  branch still plays, but preroll can stall; consider
  `async=false` on both sinks for these two types.
- MP3/G.711 RTMP audio does not fit the qpaacdec branch
  (MP3 needs mpegaudioparse ! mpg123audiodec, G.711 PCM
  needs only audioconvert). AAC is the expected case.
- Suggested stream-type values: "RTMP" and "SRT", with
  URL-scheme guessing for `rtmp://`, `rtmps://`, `srt://`.
- `try-home.ps1` plugin list needs `libgstqprtmpsrc.so`
  and `libgstqpsrtsrc.so` added (not done here; final
  integration is the parent's). Both .so files are
  already installed in the device
  `/userdata/qingping-home/gst-plugins/`.

## Device verification (2026-12-26)

RTMP, public stream `rtmp://ns8.indexforce.com/home/mystream`
(1920x1080 H.264 + AAC 48 kHz stereo), decode pipeline
(mppvideodec 640x360/320x180 RGBx + qpaacdec):
handshake/connect/play OK, metadata and sequence headers
parsed, 274 decoded RGBx frames and 17.4 s of PCM in an
18 s run, no errors. Other public candidates tried:
`rtmp://live.hkstv.hk.lxdns.com/live/hks` and `/hks1`
(Play.Start but no media, server closed after ~11 s;
stream appears unpublished), `rtmp://media3.scctv.net/
live/scctv_800` (StreamNotFound, handled), SRS public
server `r.ossrs.net` (DNS gone), Wowza/Flashphoner demo
hosts (unreachable from the device).

SRT: no always-on public SRT playback stream was found
(SRS public server gone, Ant Media/Callaba demos are
publish-ingest with per-session endpoints). What was
verified on the device instead:

- Public server handshake: `srt://try.antmedia.io:4200`
  connected successfully from the device (ingest server
  closed the idle session after ~4.6 s, no media, as
  expected). `srt://ossrs.net:10080` timed out.
- Protocol unit test on the device loopback: real libsrt
  sender (`Analysis/qp-srt-test-sender.c`, listener)
  streaming an ffmpeg-generated MPEG-TS (640x360 H.264
  30 fps + AAC 48 kHz stereo) to qpsrtsrc caller,
  decode pipeline: PAT/PMT/ADTS parsed, 558 decoded
  frames and 18.1 s of PCM in an 18 s run, stats logged
  (0.26 Mbps, RTT 0.7 ms). Repeated with a passphrase:
  encrypted session decoded the same way.

Not verified: RTMPS against a real server (TLS code path
is the same OpenSSL 1.1 usage as qpkvmdsrc), SRT against
a real public playback server, MP3/G.711/LATM/HEVC
streams, reconnect after a mid-stream drop (code path
exists, only session-end + retry=0 paths exercised).

## Analysis/

- `Analysis/qp-srt-test-sender.c` - SRT listener test
  sender used for the loopback unit test. Build:
  zig c++ -target aarch64-linux-gnu.2.29 -Os -Isrt/include
  -Isrt/srtcore -o qp-srt-test-sender
  Analysis/qp-srt-test-sender.c srt-obj/*.o
  -Lstubs-qpsrt -lssl -lcrypto -lpthread -lm -ldl
  (run build-qpsrtsrc.sh first so srt-obj/ exists).
