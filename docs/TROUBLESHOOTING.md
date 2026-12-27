# Troubleshooting

## Screen stays stock after transfer

The transfer script restarts the screen and server. If the stock
screen remains, check that adb sees the device, then run the
transfer again. Old processes left in memory can also misjudge
new settings, so a restart is part of the update, not optional.

## Black screen or flicker between screens

Usually duplicate or stale processes. Reboot the device (stock
screen returns), then start the custom screen once. Repeated
starts are handled by a process scan that stops old copies, but
a reboot is the cleanest reset.

## Sensor values frozen or jumping between old and new

The updater writes values to RAM files. Frozen values after a
date change and alternating old/new values were both fixed;
if it recurs, restart the custom screen. During alarm stop,
values pause for about 50 seconds while the stock app restarts;
that is expected.

## Alarm does not sound, or beeps are late

Something may be holding the speaker. Wake-word standby
releases the speaker when idle in the final version. If beeps
are delayed by seconds, check that the local server is the
current version; an old single-threaded build queued taps.
Alarm audibility during video playback is unverified; side
pages return to the main page after a timeout so playback
cannot hold the speaker overnight.

## Call ends immediately or disconnects on long speech

Check the popup on the device: disconnect reasons are shown
there. Long speech overflow and SDK buffer limits were fixed by
raising limits and dropping old audio at a high water mark. If
Muse answers itself, the input delay after speech is the knob;
the final version uses 2.0 s, not yet verified on the device.

## Video does not start, freezes, or drops frames

- Confirm the entry's `stream-type` matches the stream; explicit
  type wins over URL guessing.
- Authentication is injected only for entries with an `auth`
  reference in `settings.json`.
- Frame drops and freezes had several causes (pacing, queue byte
  limits, clock sync). See RESEARCH.md. If a stream freezes
  after a long run, note the stream type and how long it ran.
- The recorder allows one session. If reconnection fails after
  leaving its screen, wait about 45 seconds and retry; the TV
  page retries automatically under that guard.

## Settings page shows default values

The settings page reloads saved values every time it opens in
the final version. If defaults appear, the local server may be
an old build; transfer again to restart it.

## Weather icons look like plain squares

That is expected in this repository: placeholder icons replace
the stock images, which are not redistributed. Put your own
PNG files with the same names in
`themes/device-default/weather/`.

## Running out of space on the device

`/userdata` is about 146 MB total and the voice bundle uses most
of it. Logs and call data are kept in RAM only. Check free space
before pushing large files, and remove old test files first.
