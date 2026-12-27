# Qingping Air Monitor 2 Custom-Ouchi

"Ouchi" means home in Japanese.

A custom home screen for the Qingping Air Monitor 2 (CGS2), built
without rewriting the firmware. The stock app keeps running in the
background without a screen (`-platform offscreen`), so sensors,
weather, alarms, and the official app keep working. The custom
screen is started manually; rebooting returns to the stock screen.

Japanese documentation: [README.ja.md](README.ja.md)

> **Use at your own risk.** This is an independent personal project,
> not affiliated with or endorsed by the device maker. It was
> developed with AI assistance. Do whatever you like with it; the
> author takes no responsibility for anything that happens.

<p align="center">
  <img src="screenshots/main.png" width="360" alt="Main page">
</p>

<p align="center">
  <img src="screenshots/video.png" width="170" alt="Video page">
  <img src="screenshots/tv.png" width="170" alt="TV page">
  <img src="screenshots/devices.png" width="170" alt="Devices page">
  <img src="screenshots/settings.png" width="170" alt="Settings screen">
  <img src="screenshots/experiment.png" width="170" alt="Experiment screen">
</p>

The video areas in the video and TV screenshots are covered with
color bars, and device labels are replaced with generic names.

## What it does

Four pages, switched by swiping: TV / Video / Main / Devices.
Settings open from the date panel on the main page; an experiment
screen opens by long-pressing the calendar.

- **Main**: weather, city, outdoor temperature, AQI, UV, date with
  Japanese holiday names, a HH:MM:SS clock with all digits the same
  size, and seven sensor values with threshold bars that follow the
  stock evaluation colors. Tapping the weather panel starts or ends
  a voice call with the selected AI assistant (Muse or Gemini);
  long-pressing the weather icon switches the assistant.
- **Video**: RTSP, MJPEG, direct H.264, WebRTC, WHEP, HLS, DASH,
  SRT, and RTMP playback with per-channel volume. Channels are
  configured as `url1` to `url12` in `settings.json`.
- **TV**: one configured stream entry plus a recorder remote
  control and a volume slider.
- **Devices**: air conditioner (via an IR remote blaster), smart
  lighting bridge and lighting sync box, TV/recorder, video
  switcher, smart plugs, and a soundbar, generated from the
  device list in `credentials.json` on the device.
- **Experiment**: a beep test button, a toggle for whether the
  Muse daemon and wake-word standby run on the device, and a
  toggle for whether Muse may operate the device freely.
- Wake word ("Hey Muse"), image display sent from Muse,
  alarm stop from the custom screen, threshold frame blinking,
  themes, and a settings screen with volume bars and system state.

## How it works

The stock firmware is untouched. Files are transferred over USB
(adb) into `/userdata/qingping-home/` only. The stock app is
restarted headless so it keeps publishing sensor and weather data
and sounding alarms, while `qmlscene -platform eglfs` shows the
custom QML screen. A small local HTTP server (`muse-button.py`)
handles calls, device control, video URL resolution, and settings.
Video uses the stock GStreamer plus custom plugins built on the
Rockchip MPP hardware decoder, because the stock GStreamer has no
H.264 decoder element and no WebRTC support.

Details: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md),
[docs/DEVICE.md](docs/DEVICE.md) (pre-modification device specs,
including the hardware decoder),
[docs/LIBRARIES.md](docs/LIBRARIES.md),
[docs/RESEARCH.md](docs/RESEARCH.md) (troublesome processing and
how each was fixed).

## Install and roll back

See [docs/INSTALL.md](docs/INSTALL.md). In short: enable adb
debugging on the device, copy `settings.example.json` to
`settings.json` and edit it, create `credentials.json` on the
device from `credentials.example.json`, then run the transfer
script (`try-home.ps1` never overwrites the device's
`credentials.json`). To go back, run the restore script or reboot. There is
no auto-start by design: the boot script area is read-only, and
touching writable stock scripts risks bricking the device.

Configuration: [docs/CONFIGURATION.md](docs/CONFIGURATION.md).
Verified vs unverified features: [docs/STATUS.md](docs/STATUS.md).
Troubleshooting: [docs/TROUBLESHOOTING.md](docs/TROUBLESHOOTING.md).

## Notes and limits

- The Muse voice bundle (bundled Python, SDK, pairing state) and
  the wake-word library are device-side prerequisites and are not
  included in this repository. Without them the screen, sensors,
  video, and device control still work; Muse voice and wake word
  do not. A reproduction procedure is in
  [docs/VOICE-SETUP.md](docs/VOICE-SETUP.md); as written there, it
  has not been tested by following it.
- Weather icons in `themes/device-default/weather/` are simple
  placeholder images. Replace them with your own if you want the
  stock look; the extracted stock images are not redistributed.
- Character and Muse theme images are not included; each theme
  folder explains where to put your own image.
- The air conditioner IR capture data and a client certificate
  file are not included. IR codes for unrecorded combinations are
  generated in code where possible.
- Logs and call data stay in RAM (`/tmp`) only and disappear on
  reboot.
- Creation rules learned from past corrections are recorded as a
  requirements specification in
  [docs/AI_WORKING_REQUIREMENTS.md](docs/AI_WORKING_REQUIREMENTS.md)
  (Japanese).

## Repository layout

- `Home.qml`, `VideoLayer.qml`, `ClockHHMMSS.qml`, `theme.js`:
  device-side display.
- `muse-button.py`: local HTTP server. `qingping_live.py`: Muse
  voice call. `ai_voice.py`: Gemini voice call.
  `appliances.py`, `ir_remote.py`: device control.
- `run-home.sh`, `state-updater.sh`, `restore-home.sh`: start,
  sensor state, and restore. `try-home.ps1`, `restore-home.ps1`:
  Windows transfer and restore.
- `gst-plugins/`: prebuilt custom GStreamer plugins (aarch64).
  Sources and build scripts are in `Analysis/`.
- `themes/`: five themes. `docs/`: documentation.
  `screenshots/`: screenshots of all screens.

## Credits

Thanks to
[callumj/Qingping-Air-Monitor-2-Custom-Dash](https://github.com/callumj/Qingping-Air-Monitor-2-Custom-Dash),
whose custom dashboard for the same device showed that the stock
screen can be replaced while the stock app keeps running in the
background.

## License

MIT License. See [LICENSE](LICENSE). Third-party components keep
their own licenses; see [NOTICES.md](NOTICES.md).
