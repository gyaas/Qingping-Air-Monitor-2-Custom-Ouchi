# Changelog

Milestones only. The final version is v296.

- Investigation: stock app found to be a single binary with
  embedded QML, so the custom screen replaces the display while
  the stock app runs headless. Seconds clock, realtime sensor
  values from the stock log, weather from stock data.
- Stable screen: watchdog handling, process cleanup, restore to
  stock, threshold bars with stock evaluation colors, holiday
  calendar, settings with alarm/notification/microphone volumes.
- Alarm stop from the custom screen by feeding the watchdog
  while the stock app restarts.
- Muse on the device alone: bundled Python, direct text,
  realtime voice call, wake word, transcript popup, image
  display. Gemini voice call added on the experiment screen;
  other AI voice providers were tried and removed.
- Device control without a PC server: air conditioner via IR
  remote blaster, smart lighting bridge, then a generated
  device page for recorder, video switcher, smart plugs, and
  soundbar.
- Video: custom GStreamer plugins on the MPP hardware decoder.
  RTSP, MJPEG, direct H.264, WebRTC, and WHEP first; HLS, DASH,
  SRT, and RTMP added. Pacing code fixed frame drops and
  freezes; synchronous RGA fixed green frames.
- Pages: experiment / video / main / air conditioner / lighting
  became TV / video / main / devices, with the experiment
  screen as a long-press overlay. Muse reside/evict and
  device-operation toggles added there.
- Final: editor removed (screen adjustment is by editing
  `Home.qml` and `themes/` directly), input delay after Muse
  speech set to 2.0 s, then a cleanup pass removed
  update-history comments, unused code, and old files.
