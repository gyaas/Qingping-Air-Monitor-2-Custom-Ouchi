# Install and roll back

## Prerequisites

- Qingping Air Monitor 2 with adb debugging enabled (developer
  menu on the device; USB connection is enough).
- A Windows PC with adb. If `adb.exe` does not start alone, put
  `AdbWinApi.dll` and `AdbWinUsbApi.dll` next to it.
- Optional, for Muse voice and wake word: the bundled Python
  tree, SDK pairing state, and wake-word library already placed
  on the device. They are not in this repository. See
  [VOICE-SETUP.md](VOICE-SETUP.md) for a reproduction procedure
  and its disclaimer.

## Before you start

- Nothing in the firmware or stock files is modified. Custom
  files go to `/userdata/qingping-home/` only.
- There is no auto-start. After every reboot the stock screen
  appears, and the custom screen is started manually. This is
  deliberate: the boot script area is read-only, and modifying
  writable stock scripts risks bricking the device.
- Free space on `/userdata` is small (about 146 MB total). Check
  the remaining space before adding anything large.
- Back up your own `settings.json` and `credentials.json` from
  the device if you have them. The transfer script overwrites
  `settings.json` (carrying over recorded per-channel volumes)
  and never touches `credentials.json`.

## Steps

1. Copy `settings.example.json` to `settings.json` and edit the
   video entries and labels for your network. Example addresses
   in the file are placeholders.
2. Create `credentials.json` on the device from
   `credentials.example.json`, editing it directly on the device
   or pushing it once yourself. Keep the filled file on the
   device only; do not commit it.
3. Run the transfer script `try-home.ps1` from this folder. It
   pushes the custom files and plugins, restarts the screen and
   the local server, and clears the GStreamer registry cache.
4. Check the device screen: the custom main page should appear
   with live sensor values. Swipe to the video, TV, and device
   pages to confirm they open.

## Roll back

- Run `restore-home.ps1`, or simply reboot the device. The stock
  screen returns and the official app keeps working.
- To remove the custom files entirely, delete
  `/userdata/qingping-home/` on the device after restoring.
  The bundled Python tree in `/userdata/musegadget-bundle/` can
  be removed separately if Muse voice is no longer wanted.

## Updating

Run the transfer script again with the new files. It restarts the
screen and server so old code does not stay in memory, and it
carries over per-channel volume values recorded on the device.
`credentials.json` is left untouched.
