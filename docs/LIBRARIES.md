# Libraries and runtimes

What the custom home screen for the Qingping Air Monitor 2 uses, where each piece comes from, and what was tried and dropped. Device facts behind these choices are in [DEVICE.md](DEVICE.md).

Evidence labels used throughout:

- **[Measured]** — observed or measured directly on the device.
- **[Inferred]** — a conclusion drawn from measurements; not itself directly observed.
- **[Unknown]** — not established by the available records.

## (a) Provided by the stock system and used as-is

- **[Measured]** Qt 5.14.2 with QML on EGLFS — the custom home screen itself is a QML program run by the stock `qmlscene`.
- **[Measured]** QtMultimedia.
- **[Measured]** GStreamer core and stock elements such as `rtspsrc` and `souphttpsrc`.
- **[Measured]** Rockchip MPP — hardware video decoding.
- **[Measured]** RGA — hardware scaling and color conversion.
- **[Measured]** ALSA tools (`arecord`, `aplay`, `amixer`) for recording and playback.
- **[Measured]** `sqlite3` for the stock sensor history database.
- **[Measured]** BusyBox userland.
- **[Measured]** `sox`.

## (b) Brought in or custom-built, still used in the final version (v296)

### Bundled Python runtime (device-side prerequisite, not in this repository)

- **[Measured]** CPython 3.12.16 for aarch64, about 84 MB unpacked, with:
  - `cryptography` 51.0.1
  - `websockets` 17.4
  - `cffi` 2.1.1
  - `musegadget` 0.1.0 (the Muse gadget SDK)
- This bundle is **not included in the repository**. It is a prerequisite that must already be present on the device.
- **[Measured]** The stock system has no Python, which is why a bundled runtime is needed at all. See [DEVICE.md](DEVICE.md).

### Audio libraries (device-side)

- **[Measured]** `libopus` for aarch64, about 208 KB. The stock system does not provide it.
- **[Measured]** `libmuse_wakeword.so`, about 1.8 MB, for wake-word detection. The trigger phrase is fixed in the model and cannot be changed. Audio for detection stays in a RAM ring buffer only.
- `libmuse_wakeword.so` is **not in the distribution zip**; it is a device-side component.

### TLS trust store

- **[Measured]** A separate CA bundle is supplied through `SSL_CERT_FILE`, because the stock trust store rejected the connection the voice features need.

### Custom GStreamer plugins

- **[Measured]** The stock GStreamer lacks an H.264 decoder element, an AAC decoder, `webrtcbin`, a suitable multipart demuxer, and `libnice`/`libsrtp`, while MPP and RGA hardware blocks are present. The gaps are filled by custom plugins.
- The plugins ship in the repository as prebuilt `.so` files; their sources are in `Analysis/`.
- `libgstmppdec` — H.264 decoding through Rockchip MPP.
- `libgstqpaacdec` — AAC decoding via faad2.
- `libgstqpmpdemux` — MJPEG multipart demuxing.
- `libgstqpvolume` — runtime volume control read from a RAM file.
- `libgstqpkvmdsrc` — KVM-over-IP direct H.264 plus HTTP source.
- `libgstqpjanussrc` — WebRTC gateway and WHEP source, with DTLS-SRTP and ICE implemented in the plugin.
- `libgstqpabrsrc` — HLS and DASH source.
- `libgstqprtmpsrc` — RTMP source.
- `libgstqpsrtsrc` — SRT source, with libsrt statically linked and encryption support.
- **[Measured]** A shared pacing component, `qppace`, is used by the ABR (HLS/DASH), RTMP, WHEP, and SRT plugins to pace frames for display.

## (c) Excluded or no longer needed

Each entry gives the reason only; there are no installation instructions for these.

- Other AI voice providers besides Muse and Gemini: tried, then removed — paid-only access, closed registration, or errors. Only Gemini remains besides Muse.
- Heavy media players: rejected — too large, ffmpeg dependency, no aarch64 build, or GUI stack mismatch.
- A music service application: rejected for its size and runtime downloads.
- PortAudio: replaced by a direct `arecord`/`aplay` wrapper.
- The home-screen editor: removed in the final version.
- A supervisor script: removed.
- A mock streaming server used during development: kept out of the distribution.

## Unknowns

- **[Unknown]** Whether the bundled Python runtime and the wake-word library can be redistributed is not established here; both are treated as device-side prerequisites and are not included. See [VOICE-SETUP.md](VOICE-SETUP.md) for the reproduction procedure and its disclaimer.
- **[Unknown]** Compatibility of any of the above with other firmware versions or other devices has not been established.
