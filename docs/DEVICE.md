# Device notes: Qingping Air Monitor 2

This document records the stock, pre-modification state of the Qingping Air Monitor 2, as probed on a real device, plus measurements taken while the custom home screen was running where noted. It is a record of one device and its stock software, not a specification sheet.

Evidence labels used throughout:

- **[Measured]** — observed or measured directly on the device.
- **[Inferred]** — a conclusion drawn from measurements; not itself directly observed.
- **[Unknown]** — not established by the available records.

## Display, SoC, and memory

- **[Measured]** Display resolution is 720x720.
- **[Measured]** The SoC/board is PX30 (Rockchip), aarch64, with Cortex-A35 x4.
- **[Measured]** RAM is 465 MB in total. At the time of the initial probe, 328 MB was available.
- **[Measured]** Later, during a voice call with the custom home screen running, free memory was about 242 MB, total CPU use was 28-45%, temperature was 68 C, and load average was about 4.0. These figures describe that workload, not the idle stock state.

## Operating system and access

- **[Measured]** The OS is Buildroot Linux with glibc 2.29. There is no `ldd`.
- **[Measured]** A root shell is available over adb via USB, after enabling the developer / Adbd Debugging menu.
- **[Measured]** BusyBox `tar` lacks gzip support (`-z`), so archives must be handled accordingly.

## Qt and graphics

- **[Measured]** Qt 5.14.2 is present, including `qmlscene`, running on EGLFS.
- **[Measured]** QtMultimedia and GStreamer are present.
- **[Measured]** There are no GIF or WebP Qt image plugins.

## Stock application and watchdog

- **[Measured]** The stock application, `QingSnow2App`, is a single binary. Its QML and images are embedded in the binary (`qrc:/`); there are no QML files on disk to edit.
- **[Measured]** A watchdog script restarts the stock application.
- **[Measured]** The stock application feeds `/dev/watchdog` (writing `echo meat` to it) about every 10 seconds. If the stock application is killed without anything else feeding the watchdog, the device reboots in about 10 seconds.
- **[Inferred]** Because the stock QML is embedded in a single binary, a custom home screen cannot be installed by replacing QML files; it has to run as its own program while the stock application is kept alive (or its watchdog duties are taken over).

## Storage

- **[Measured]** `/userdata` is about 146 MB in total. Before modification, 137 MB was free. After the bundled Python runtime was added, about 47 MB was free; later measurements showed 46 MB free.
- **[Measured]** `/etc` is read-only, so init scripts cannot be added there.
- **[Measured]** `/oem` and `/userdata` are writable.
- **[Inferred]** Auto-start at boot would require modifying writable stock scripts, which carries a risk of making the device unbootable. For that reason the custom home screen is started manually instead.

## Sensors and weather

- **[Measured]** Sensors cover PM2.5, PM10, CO2, eTVOC, temperature, humidity, and noise.
- **[Measured]** A SQLite database, `Snow2.db`, holds history tables at 15-minute intervals.
- **[Measured]** The stock log records realtime sensor value changes every few seconds, so realtime values are available from the log rather than only from the 15-minute history.
- **[Measured]** The stock application fetches weather JSON about every 30 minutes, and the response is recorded in the stock log.
- **[Measured]** The city name is stored in `setting.ini`.

## Audio

- **[Measured]** The device has a speaker and a PDM microphone.
- **[Measured]** ALSA tools `arecord`, `aplay`, and `amixer` are present, as is `sox`.
- **[Measured]** The microphone is shared through `dsnoop`, so noise sensing continues while a voice call is using the microphone.
- **[Measured]** Recording and playback at 24 kHz were verified.
- **[Measured]** There is no hardware master volume control. The `Playback Path` switch only selects OFF / RCV / SPK / HP.
- **[Measured]** Alarm and notification volumes are stored in `/userdata/etc/alarmx.ini`, in the `[volume]` section.
- **[Measured]** There is no hardware microphone gain control.

## Bluetooth and runtimes present in stock

- **[Measured]** Bluetooth software is present (`bluetoothd`, `bluetoothctl`), but no adapter is exposed: `/sys/class/bluetooth` is absent and only `/dev/ttyS1` is present.
- **[Measured]** Python is absent from the stock system.
- **[Measured]** `libopus` is absent from the stock system.

## Network

- **[Measured]** Wi-Fi on 5 GHz measured -49 to -56 dBm, with ping averaging about 4 ms and 0% loss.
- **[Measured]** A Wi-Fi scan occurs exactly every 60 seconds.
- **[Unknown]** What requests that 60-second Wi-Fi scan has not been identified.

## Battery and power

- **[Measured]** Battery readings at probe time: 100%, Full, 4.178 V, -1 mA, 34 C, with a full-charge capacity of 1800 mAh.
- **[Unknown]** The sign convention of the current reading is unconfirmed, so the -1 mA value should not be read as charging or discharging without further evidence.
- **[Measured]** Type-C PD voltage is not readable from Linux: there is no `/sys/class/typec`, and only the RK817 PMIC is exposed.

## Hardware video decoding

- **[Measured]** Rockchip MPP is available for hardware decoding. In a custom test it decoded all tested RTSP channels, including 1080p at 61 fps with low CPU use, at 67.7 C.
- **[Measured]** Stock GStreamer has gaps that matter for streaming video:
  - No H.264 decoder element; an H.264 Main Profile RTSP stream failed.
  - No AAC decoder.
  - No `webrtcbin`.
  - No multipart demuxer suitable for MJPEG streams.
  - `libnice` and `libsrtp` are missing, which WebRTC needs.
- **[Measured]** RTSP over TCP connects; RTSP with UDP transport setup fails.
- **[Measured]** RGA is available for scaling and color conversion.
- **[Measured]** Asynchronous RGA blit (`sync_mode=0`) caused green frames, because the source frame buffer could be reused before the blit finished reading it. Setting `sync_mode=1` fixed this: green frames went from 63 to 0 in an HLS test.
- **[Measured]** Producing 640x360 RGBx output through RGA roughly halved CPU use in an RTSP test: user time fell from 9.06 s to 3.80 s per 20 seconds.
- **[Measured]** Without early downscaling, display conversion at 1080p runs at about 2.8 fps.
- **[Inferred]** Display conversion, not decoding, is the bottleneck at 1080p when frames are not downscaled early.
- **[Measured]** With RGA downscaling and `sync=false` sinks, a KVM-over-IP WebRTC stream reached about 28 fps, and direct H.264 improved from 2.6 fps to 29.6 fps.
- **[Inferred]** Because the stock GStreamer elements above are missing while MPP and RGA hardware blocks are present and fast, the missing pieces were supplied as custom GStreamer plugins. They are listed in [LIBRARIES.md](LIBRARIES.md).

## Summary of unknowns

- **[Unknown]** The requester of the 60-second Wi-Fi scan.
- **[Unknown]** The sign convention of the battery current reading.
- **[Unknown]** Anything not listed above: this document only records what was probed, and absence of a feature from this list does not prove the device lacks it.
