# Research Notes: Custom Home Screen for Qingping Air Monitor 2

This document records the non-trivial problems found while building a custom
home screen for the Qingping Air Monitor 2, and how each one was handled.
Simple syntax errors and one-off typos are excluded.

The custom screen runs alongside the stock application rather than replacing
the firmware. The stock application keeps running in the background without
its own screen, because it still owns sensor readings, weather data, alarms,
and several system services. The custom screen reads values the stock
application produces, adds its own pages (for example an air conditioner via
an IR remote blaster, a smart lighting bridge, a TV/recorder, a soundbar, a
smart plug, and a KVM-over-IP device), and can hand the display back to the
stock screen.

Each item below follows the same format:

- **Symptom** — what was observed on the device.
- **Cause** — what actually turned out to be wrong, once measured.
- **Fix** — what was changed.
- **Status** — what is verified on the real device, and what is not.

"Verified" means observed working on the real device. Anything only checked
locally, in simulation, or by reading logs is marked as unverified.

## 1. Blackouts and flicker between the stock and custom screens

### Symptom

In early versions the display went black, or flickered between the stock
screen and the custom screen. Sometimes the custom screen never appeared at
all after starting the supervisor. At other times sensor values on the custom
screen jumped back and forth between new and old readings.

### Cause

Several separate faults produced similar-looking failures:

- The process listing available in the working terminal only showed
  processes attached to that same terminal. Processes started elsewhere were
  invisible, so checks based on that listing concluded the stock UI was not
  running, and the watchdog restarted the stock UI on top of the custom
  screen.
- The supervisor itself was not launching the custom screen in some paths,
  so nothing replaced the stock screen even though the stock UI had been
  stopped.
- Cleanup steps that killed processes by name pattern also matched their own
  parent process and the start script itself, killing the very code that was
  supposed to finish the startup.
- Stale updater processes from earlier runs kept writing sensor values, so
  two writers alternately wrote new and old values to the same place.

### Fix

- Stop the watchdog that would otherwise restart the stock UI, instead of
  fighting it.
- Stop processes by PID file rather than by broad name patterns, so cleanup
  cannot match the cleanup code itself.
- Later, replace PID-file stopping with a scan of `/proc` that stops all
  matching processes while explicitly excluding the current process and its
  parent.
- Keep the value files that the custom screen reads in RAM under `/tmp`, with
  a single writer, so stale writers cannot silently alternate values on
  flash storage.

### Status

Verified. The display has been stable since an early version, and returning
from the custom screen to the stock screen has been verified on the device.

## 2. Duplicate and stale processes

### Symptom

After repeated restarts the interface degraded: an experiment page rendered
incorrectly, and behaviour got worse after each restart or reboot attempt.
After a software update, some video stream types were misjudged — for
example HLS and DASH streams were treated as MJPEG and did not display.
Newly added video plugins were sometimes not found even though the files
were present.

### Cause

- The PID written to the PID file diverged from the real process, because
  the screen process forked when detaching into its own session. Stopping
  "the PID in the file" therefore left the real screen process alive, and
  each restart added another copy of the screen renderer.
- The file-transfer step of an update copied new files but did not restart
  the screen or its helper server, so old processes kept running with old
  stream-type detection logic.
- The GStreamer registry cache in `/tmp` did not pick up new plugins whose
  file modification time was older than the cached entry, so the plugins
  appeared to be missing.

### Fix

- Stop processes by scanning `/proc` and stopping every matching process,
  excluding the current process and its parent, instead of trusting a single
  PID file.
- Make the transfer step restart the screen and helper server after copying
  new files, so an update always runs the new code.
- Delete `/tmp/gst-registry.bin` at startup so the plugin registry is rebuilt
  and new plugins are always discovered.

### Status

Verified. After repeated consecutive starts, exactly one copy of each
process remains. Stream-type detection after an update, with the restart
step included, has been verified on the device.

## 3. Stopping alarms from the custom screen

### Symptom

A sounding alarm could originally only be stopped by returning to the stock
screen, which took time. Both the wake-up alarm and the threshold alarm
needed to be stoppable directly from the custom screen.

### Cause

- The alarm sound is produced inside the stock application itself. There is
  no external stop API, no separate alarm process to signal, and no
  documented control channel.
- Killing the stock application stops the sound, but the device then reboots
  after about 10 seconds, because a hardware watchdog expects the stock
  application to feed it.
- On one occasion the stop button stopped working for an unrelated reason:
  the bundled Python interpreter had lost its executable bit during file
  transfer, so the helper that performs the stop could not run at all.

### Fix

- When stopping an alarm, kill the stock application to silence it, then
  feed `/dev/watchdog` from outside while it is down. Keep feeding until the
  alarm minute has passed and the stock application has restarted, so the
  alarm does not immediately sound again and the hardware watchdog does not
  reboot the device. Sensor values pause for about 50 seconds during this
  sequence and then resume.
- Restore executable bits on bundled binaries at startup, so a transfer that
  drops permission bits cannot silently break helper programs.

### Status

Verified. Both the wake-up alarm and the threshold alarm can be stopped from
the custom screen, the device does not reboot, and sensor values recover
after the pause. The executable-bit restore is in place; it guards against a
failure that was observed once.

## 4. Speaker occupancy and beep delay

### Symptom

Button beeps were sometimes missing, or arrived about 2 seconds after the
tap, which made the interface feel unresponsive and invited repeated taps
that then toggled functions back off. In the worst case an alarm could not
sound because the speaker was already held open.

### Cause

- The wake-word standby process held the speaker device open continuously,
  so beeps and alarms could not use it.
- Beep generation re-read the volume settings file for every audio sample —
  about 3600 file reads per beep — which accounted for the roughly 2-second
  delay.
- The button helper server handled requests one at a time in a single
  thread, so taps queued behind each other instead of being handled as they
  arrived.

### Fix

- Release the speaker when idle and open it only for the moment of playback,
  so beeps and alarms can always claim it.
- Cache the volume value instead of re-reading the settings file per sample.
- Handle button requests concurrently rather than serially.
- Play the beep on press rather than on release, so feedback is immediate.

### Status

Verified in part. Beep delay is resolved and alarm audibility has been
re-verified after these fixes. One accepted limitation remains: on a very
fast double tap, the second beep may not sound; this is accepted in order to
avoid heavier machinery. Whether an alarm is audible while video playback is
running is still unverified.

## 5. Audio call limits and self-conversation

### Symptom

Realtime voice calls disconnected during long spoken replies. Separately,
the assistant sometimes responded to its own voice, producing a
self-conversation loop.

### Cause

- The voice SDK rejected audio chunks longer than 4 seconds, and its
  playback buffer had a 5-second ceiling. Long replies filled the buffer and
  the call was dropped.
- A long reply could also overflow the local playback queue.
- The microphone picked up the device's own speaker output. An input delay
  of 1 second after the assistant finished speaking was not enough for the
  tail of the playback and room echo to die down.
- A no-speech guard ended calls after a short silence following the wake
  word, which cut off slow speakers.

### Fix

- Raise the chunk and playback-buffer limits to 120 seconds.
- Use a 128-frame playback queue (about 5.1 seconds) that drops the oldest
  audio when the water level exceeds 75 percent, so long replies degrade
  gracefully instead of disconnecting.
- Split receiving and playback into a double buffer, so network reception
  never blocks on playback.
- Delay microphone input after the assistant speaks: 1 second proved
  insufficient, 3 seconds was used, and the final version uses 2 seconds.
- For the other AI voice path, add a half-duplex echo gate: mute the
  microphone during playback and for 1.0 seconds afterwards.
- Disable the no-speech guard through a wrapper override. This override must
  not be removed: deleting it re-enables the SDK's built-in 5-second guard.
- Raise the call time limit from 5 minutes to 24 hours, effectively removing
  it. The 60-second silence auto-end remains in place.

### Status

Verified in part. Long replies no longer disconnect the call, and the raised
limits, queue behaviour, and double buffering have been exercised in real
calls. The final 2-second input delay and the half-duplex echo gate for the
other AI voice path are unverified on the device. The disabled no-speech
guard and the 24-hour call limit are in place, with the 60-second silence
auto-end retained.

## 6. Polling heaviness

### Symptom

The interface became sluggish: opening the settings page could take about
2 seconds, and interactions felt heavy even though the visible content had
not changed much.

### Cause

- Holiday calculation for the calendar ran every second instead of once per
  day.
- Settings were fetched every 0.5 seconds whether or not the settings page
  was open.
- Image fetching was polled continuously, and diagnostic values were
  collected even when not visible.
- Sensor polling continued during voice calls and video playback, competing
  for CPU with work that mattered more at that moment.

### Fix

- Compute holidays only when the date changes.
- Fetch settings every 2 seconds, and only while the settings page is open.
- Collect diagnostics only while they are visible.
- Pause sensor polling during voice calls and video playback.

### Status

Verified that the interface returned to its earlier lightness after these
changes, with no features removed. As a load reference, one midday
measurement showed a load average around 4.0, CPU around 56 percent, and a
CPU temperature of 77 degrees Celsius; this is a single measurement, not a
continuous profile.

## 7. Dropdown layering, hit-testing, and gesture conflicts

### Symptom

Taps sometimes did nothing, dropdown menus were hidden behind other elements
or let taps fall through to controls underneath, swipes starting on buttons
either failed to change page or triggered the button, long-presses were
cancelled, and the settings page sometimes showed default values instead of
the saved ones.

### Cause

- A transparent full-screen tap layer sat above the controls and swallowed
  taps meant for elements below it.
- Dropdowns were not the topmost layer, had transparent backgrounds, and did
  not block hit-testing for elements underneath while open.
- Swipe detection only saw drags that started on empty areas. Drags starting
  on buttons were either consumed by the button or, conversely, a swipe
  still activated the button on release.
- The swipe handler stole touch events from long-press handling, cancelling
  long-presses before they fired.
- The settings page loaded saved values on some open paths but not others,
  so depending on how it was opened it displayed factory defaults while the
  real saved values were unchanged underneath.

### Fix

- Make dropdowns the topmost layer, give them an opaque background, and
  block hit-testing below them while they are open.
- Let swipe detection observe drags that start on buttons while still
  passing genuine taps through, and cancel the button press when a drag
  turns into a swipe.
- Implement long-press with a timer plus a movement threshold, suppressing
  the resulting click, so the swipe handler cannot cancel it.
- Reload saved values every time the settings page is opened, on every open
  path.

### Status

Verified on the device for dropdown display and selection, page swipes
starting on buttons, and settings values being shown correctly after
reopening. Long-press behaviour with the timer implementation is in place;
treat edge cases around simultaneous gestures as less thoroughly exercised
than ordinary taps and swipes.

## 8. Green frames in video playback

### Symptom

Video playback showed solid green frames, most visibly in HLS playback.

### Cause

The hardware image scaler (RGA) was used with asynchronous blitting
(`sync_mode=0`). The source frame buffer could be reused by the decoder
before the scaler had finished reading it, so the scaler read a buffer that
was being overwritten and produced green frames. In addition, frames flagged
by the hardware decoder as error or discard frames, and access units
arriving before the first keyframe (IDR), were passed through to display.

### Fix

- Switch the scaler to synchronous blitting (`sync_mode=1`) so the source
  buffer is not reused until the copy has finished.
- Drop decoder frames flagged as error or discard.
- Drop access units that arrive before the first IDR keyframe.

### Status

Verified by measurement. In HLS playback the green-frame count went from
63 frames to 0 after the fix.

## 9. Frame drops, fast-forward, and freezes in streaming video

### Symptom

Depending on the stream type, video dropped frames, played in fast-forward
and then froze, or froze outright. Audio generally continued without
interruption while the picture misbehaved. This affected RTMP, WHEP, and
DASH in different ways, and the KVM-over-IP device feed over WebRTC and
direct H.264 was choppy.

### Cause

- The display sink runs with `sync=false`, so the picture advances at
  whatever rate buffers arrive. Any source that delivers buffers without
  pacing therefore plays at arrival speed, not at media speed.
- RTMP and WHEP sources provided no pacing, so frames arrived in bursts.
- The DASH source used an absolute schedule with a 750 ms lead, and when it
  fell behind it dropped forward to the next keyframe. Dropping to a
  keyframe broke reference frames, losing 50 to 70 frames at a time and
  producing the fast-forward-then-freeze pattern.
- Enlarging the queue had no effect because the queue element's
  `max-size-bytes` default of 200 KiB silently capped it; a single decoded
  frame is 921600 bytes, already larger than that cap.
- For WebRTC and direct H.264, clock synchronisation discarded frames as
  too late (`max-lateness`), which froze or stuttered the picture even
  though frames were arriving.

### Fix

- Add a pacing element (`qppace`) in front of the sink for the unpaced and
  mis-paced sources (HLS, DASH, RTMP, WHEP, and SRT): it absorbs lateness
  and only skips forward to a keyframe when playback is more than 2 seconds
  late and a backlog exists.
- Set `max-size-bytes=0` on the relevant queues so the byte cap no longer
  nullifies the queue size.
- For WebRTC and direct H.264, re-origin the presentation timestamps and
  keep `sync=false`, removing the clock-sync discarding that caused the
  freeze.
- Cap the pacing wait and re-anchor when media time jumps: an unbounded
  pacing wait froze RTMP playback when the stream's media time jumped
  forward, because the pacer waited for the full size of the jump.

### Status

Verified in part. Measured after pacing: DASH played at a stable 30.0 fps
with no resyncs or skips, WHEP lag was 87 ms, and HLS showed no regression
at about 60 fps. The capped re-anchor for RTMP media-time jumps is in place.
Watch item: the same unbounded-wait pattern may still exist in the SRT and
WHEP paths, so long-running playback of those types should be observed
before calling them fully stable.

## 10. Pipeline teardown freezing the interface

### Symptom

Switching away from an RTSP stream froze the whole interface; the screen
stopped responding even though the device itself was still running.

### Cause

Destroying the video pipeline blocked the GUI thread, so the interface could
not process input or redraw while teardown was stuck. Stale processes left
behind by earlier runs made the situation worse.

### Fix

- Change the shape of the video sink so teardown no longer blocks the GUI
  thread in the same way.
- Add a screen heartbeat watchdog: if the screen's status heartbeat stops
  for 12 seconds, kill and restart the screen automatically.
- Force-kill (SIGKILL) stale processes at startup so leftovers cannot
  interfere with the new instance.

### Status

Verified that the freeze on switching away from RTSP is fixed. An RTSP audio
regression appeared after this change and was addressed later; in the final
version, 9 stream types are verified displaying video on the device.

## 11. Storage filling and flash wear

### Symptom

Frequent small writes risked wearing the internal flash and filling the very
small user storage area. Separately, sensor values once stopped updating at
a date change.

### Cause

- Value updates and logs were originally written to flash storage at short
  intervals.
- The user storage area (`/userdata`) is only about 146 MB in total, with
  about 46 MB free after the bundled runtime and tools were installed, so
  there is little room for growth.
- The stock application's log handling rolled over at the date change in a
  way that stopped the value feed the custom screen depended on.

### Fix

- Move value update files to RAM under `/tmp`.
- Keep logs in RAM only, so they vanish on reboot and never wear the flash.
- Treat the remaining storage as a budget: warn before adding anything that
  would exceed the free space.
- Fix the date-rollover handling so values keep updating across midnight.

### Status

Verified. Value updates and logs live in RAM, the free-space budget is known
(about 46 MB after bundles), and values continue across a date change.

## 12. TV/recorder session handling

### Symptom

After leaving the TV/recorder page and coming back, reconnection sometimes
failed, or the page stayed disconnected indefinitely.

### Cause

- The TV/recorder allows only a single session at a time.
- Leaving the page without closing the connection cleanly (a FIN close)
  left the session half-open on the device side. An abrupt reset (RST)
  broke subsequent reconnection.
- A reconnect guard of 45 seconds applies after disconnect, and the TV page
  originally made no retry attempts, so a single failed attempt left it
  disconnected for good.

### Fix

- Close the session with a proper FIN when leaving the page.
- Retry connection attempts every 5 seconds, staying within the 45-second
  reconnect guard.
- Send connect and disconnect notifications in a defined order so the
  device side sees a consistent sequence.

### Status

Verified that leaving and returning to the TV/recorder page reconnects
reliably with the ordered close and retry behaviour in place.

## 13. Weather icons showing as boxes

### Symptom

Weather symbols drawn as text characters appeared as empty boxes on the
custom screen.

### Cause

The device font does not contain the symbol glyphs used for weather marks,
so the renderer substituted missing-glyph boxes. Suitable weather images do
exist embedded inside the stock application binary.

### Fix

During development, extracted stock images were used to confirm the approach
worked. For this repository, placeholder icons are used instead of extracted
stock images, so no assets from the stock binary are redistributed.

### Status

Verified that image-based weather icons display correctly on the device. The
placeholder icons shipped in this repository are a packaging choice, not a
device limitation; supplying real icon images in their place is expected to
work the same way, but the placeholder set itself is what ships here.

## 14. Volume and settings file quirks

### Symptom

Volume and other settings were sometimes read incorrectly, per-channel video
volume was forgotten after an update, and the settings page could show
values that did not match what was actually saved.

### Cause

- The stock application rewrites its settings file (`alarmx.ini`) with
  quoted values, which broke a parser that expected unquoted values.
- Video volume is per channel, but it was not recorded persistently, so an
  update reset it.
- As described in item 7, the settings page did not reload saved values on
  every open path, so it could display defaults over the top of correct
  saved values.

### Fix

- Parse the settings file tolerantly, accepting both quoted and unquoted
  values.
- Record per-channel video volume when the volume control is released, and
  carry those recorded values over when updating, instead of overwriting
  them with defaults.
- Reload saved values every time the settings page opens (see item 7).

### Status

Verified. Quoted values written by the stock application parse correctly,
per-channel volume survives updates, and the settings page shows the saved
values on open.
