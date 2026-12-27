# Architecture

## Principle

The firmware and stock files are never modified. Everything custom
lives in `/userdata/qingping-home/` on the device, plus a bundled
Python tree in `/userdata/musegadget-bundle/` for Muse voice.
Rebooting returns to the stock screen; nothing auto-starts.

## Processes on the device

- Stock app, headless: restarted with `-platform offscreen`. It
  keeps sensor sampling, weather fetching, alarm sounding, and the
  official app connection alive. It also feeds the hardware
  watchdog; see RESEARCH.md for why that matters.
- Custom screen: `qmlscene -platform eglfs` running `Home.qml`
  (pages, settings, experiment overlay) and `VideoLayer.qml`
  (video pipelines). Pages are laid out side by side and shifted
  horizontally; hidden pages limit their polling.
- Local server: `muse-button.py` on 127.0.0.1:8765. It serves
  state to the QML screen, starts and ends calls, controls
  appliances, resolves video URLs and injects authentication,
  and reads/writes settings and volumes. Requests are handled
  concurrently so a slow action cannot queue up taps.
- Sensor updater: `state-updater.sh` writes realtime sensor and
  weather values, taken from the stock log and settings, into
  RAM (`/tmp`) about every 2 seconds. The screen reads only
  those files. Flash is not written for value updates.
- Muse daemon and wake-word standby: run from the bundled Python
  tree when the experiment-screen toggle allows it. Turning the
  toggle off stops both and prevents automatic revival; the
  device-operation toggle is a flag file the assistant checks
  before operating the device (an operational rule, not a
  technical block).

## Data flow

- Sensors and weather: stock app -> stock log / settings ->
  `state-updater.sh` -> `/tmp` state files -> QML screen.
- Settings: `settings.json` on the device (display and video).
  The screen and server read it when pages open; per-channel
  volume is written back when the volume bar is released.
- Credentials: `credentials.json` on the device only, edited by
  the owner directly. It is never transferred by the update
  script and never included in this repository. Only
  `credentials.example.json` shows the format with dummy values.
- Video: `settings.json` entries `url1` to `url12` with an
  explicit `stream-type`. The server resolves each entry to a
  playable URL, injecting authentication only for entries that
  name an `auth` reference into `credentials.json`. Pipelines are
  built in `VideoLayer.qml` from stock GStreamer elements plus
  the custom plugins in `gst-plugins/`.
- Calls: Muse voice runs on the device itself (bundled Python,
  direct connection, no PC relay). Microphone capture and
  playback use ALSA tools directly. Gemini voice uses a
  WebSocket from `ai_voice.py`. Call audio and logs stay in RAM.

## Video pipeline shape

Decoding is done by the Rockchip MPP hardware decoder through a
custom plugin. Frames are downscaled and color-converted by RGA
to 640x360 RGBx before display, which roughly halves CPU use
compared with full-size conversion. Sinks run with `sync=false`
and timestamps are re-origined, so the pipeline clock cannot
discard every frame as late. Sources that arrive in bursts are
paced by shared pacing code (`qppace`) that absorbs lateness
instead of dropping to the next keyframe. See RESEARCH.md and
`Analysis/VIDEO-REPORT-v240.md` for measurements.

## Update and restore

The Windows transfer script pushes the custom files, carries over
per-channel volume values recorded on the device, restarts the
screen and server, and clears the GStreamer registry cache so new
plugins are seen. It never pushes or overwrites
`credentials.json`. The restore script stops the custom screen
and brings the stock screen back; rebooting does the same.
