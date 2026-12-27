# Configuration

Two files on the device hold all configuration. Examples with
dummy values are in this repository; filled files must stay on
the device and out of version control (`.gitignore` covers them).

## settings.json (display and video)

Copied from `settings.example.json`. Missing file means defaults.

- `video.default-channel`: `url1` to `url12`, the entry selected
  when the video page opens.
- `video.tv-channel`: `url1` to `url12`, the entry shown on the
  TV page. Missing or invalid values fall back to the channel 4
  entry when one is configured.
- `video.default-volume`: initial volume percent, 0 to 100.
  The final version uses 1.
- `video.urlN.url`: stream URL. Supported forms include
  `rtsp://`, `http(s)://` MJPEG, `ws(s)://` direct H.264,
  `wss://host/janus/ws` WebRTC, `http(s)://.../x.m3u8` HLS,
  `http(s)://.../x.mpd` DASH, `srt://host:port` SRT caller with
  MPEG-TS payload, and `rtmp(s)://host/app/stream` RTMP.
  Empty entries are omitted from the dropdown.
- `video.urlN.stream-type`: `RTSP`, `MJPEG`, `Direct H.264`,
  `WebRTC`, `WHEP`, `HLS`, `DASH`, `SRT`, or `RTMP`. Explicit
  selection takes priority over guessing from the URL shape.
- `video.urlN.label`: dropdown name; empty means automatic.
- `video.urlN.aspect`: `4:3`, `16:9`, or `default` (keep the
  source ratio).
- `video.urlN.max-bitrate-kbps`: optional cap. HLS/DASH pick the
  highest variant at or under it; WebRTC/WHEP declare it as SDP
  `b=AS` and RTCP REMB. Unset means no declaration.
- `video.urlN.volume`: per-channel percent recorded when the
  volume bar is released. Empty or unset means `default-volume`.
- `video.urlN.auth`: name of a section in `credentials.json`.
  Only entries with `auth` get credentials injected; no `auth`
  means no authentication is attempted.
- Lighting initial selection keys choose the category and group
  shown first on the device page, with fallback scene names.
- `hue.sync-poll-seconds`: lighting sync box state fetch
  interval while its screen is shown (default 4, 0 stops it).
  The key name is kept for compatibility with existing device
  settings.
- `side-page-timeout-hours`: side pages return to the main page
  after this many hours (default 3, 0 means never), so video
  playback cannot hold the speaker overnight and silence the
  alarm.

## credentials.json (secrets, device only)

Created from `credentials.example.json` and edited on the device.
It holds appliance accounts, tokens, the KVM-over-IP user and
password, and the Gemini API key. Addresses belong in
`settings.json`; only secrets belong here. The update script
never transfers or overwrites this file.

## control.example.json

Legacy generic control definitions (URL templates with an
`{action}` placeholder) kept as a reference example. Current
device control is generated from `credentials.json` instead.

## Themes

`themes/` holds five themes. Screen layout is adjusted by
editing `Home.qml` and the theme files directly; there is no
editor in the final version. Character and Muse theme images
are not included: put your own image at the path named in each
theme folder's README. Weather icons are placeholders with the
same file names as the final version expects.
