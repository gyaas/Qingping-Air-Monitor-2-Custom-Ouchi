# Status

Final version: v296 (editor removed), after a cleanup pass that
removed update-history comments and unused code. The cleanup
itself has not been boot-tested on the device yet; behavior is
expected to be unchanged because only comments and unused code
were removed, but that is unverified until the transfer script
is run on the device.

## Verified on the device

- Custom screen runs while the stock app works headless:
  official app connection, Wi-Fi settings, sensor values close
  to the stock display, weather/city/AQI/UV display.
- Return to the stock screen from settings, and by reboot.
- Seconds clock, threshold bars and colors, holiday calendar
  coloring, settings volumes (alarm, notification, microphone).
- Alarm stop from the custom screen, for both the wake-up alarm
  and threshold alerts.
- Muse text and realtime voice call from the device alone,
  wake word start, proactive first greeting, call transcript
  popup, image display sent from Muse.
- Gemini voice call on the experiment screen.
- Air conditioner control and smart lighting bridge control
  directly from the device, without a PC server.
- Video playback, all nine stream types: RTSP, MJPEG, direct
  H.264, WebRTC, WHEP, HLS, DASH, SRT, RTMP, including
  KVM-over-IP device streams. Measured frame rates are in
  DEVICE.md and RESEARCH.md.
- Four-page layout (TV / video / main / devices) and the
  experiment overlay opened by long-pressing the calendar.
- Repeated starts leave exactly one copy of each process.

## Not yet verified on the device

- Boot and display of the cleanup-final v296 files.
- Input delay after Muse speech shortened from 3.0 s to 2.0 s:
  whether listening resumes faster without self-conversation
  recurring.
- Experiment screen layout change and close-button-only
  behavior; calendar long-press opening; settings long-press.
- TV page at 1920x1080 smoothness and the TV volume slider.
- Holiday name display on an actual holiday date.
- Soundbar selected-input highlight and air conditioner page
  layout after their fixes.
- Muse call start beep pitch change; Gemini echo gate and
  volume feel in a real call.
- Alarm audibility while video is playing.
- Muse reside/evict toggle and device-operation toggle in
  daily use.

## Known limits

- No auto-start, by design (brick risk). Manual start after
  reboot.
- Muse voice bundle, pairing state, and wake-word library are
  not in this repository; that part is not reproducible from
  the repository alone.
- Air conditioner IR capture data and the client certificate
  file are not included; some combinations are generated in
  code, others need captures.
- The recorder allows a single session; leaving its screen must
  close the connection cleanly or reconnection can be blocked
  for about 45 seconds.
- `/userdata` free space is small (about 46 MB after the voice
  bundle). Adding large files needs a space check first.
- Plugin rebuild needs the cross toolchain and dependencies to
  be fetched again; prebuilt plugins are included.
