# Muse voice bundle: reproduction procedure

> **Read this first.** The author had an AI install this bundle, so
> this chapter itself has no track record of being followed
> successfully. It is a reconstruction from the records of that
> installation, not a procedure the author tested end to end by
> following it. Steps marked **[Reconstructed]** are inferred from
> those records; steps marked **[Recorded]** describe what actually
> happened on the author's device. Expect to adapt details, and
> check each step against the Muse Gadget SDK documentation.

Japanese version: [VOICE-SETUP.ja.md](VOICE-SETUP.ja.md)

## What is missing from this repository, and why

The custom home screen itself, sensors, video, and device control
work without anything in this chapter. Muse voice calls and the
"Hey Muse" wake word do not, because they depend on components
that are not included in this repository:

- **[Recorded]** A bundled CPython 3.12.16 for aarch64, about
  84 MB unpacked, with `cryptography` 51.0.1, `websockets` 17.4,
  `cffi` 2.1.1, and `musegadget` 0.1.0 (the Muse Gadget SDK).
  The stock system has no Python at all, and its glibc is 2.29,
  so the bundle must be built or obtained for aarch64 against a
  glibc no newer than that.
- **[Recorded]** Pairing state for the SDK: the identity and
  pairing files and the SDK token created when the gadget was
  paired with the author's Muse account. This contains a token,
  so it is never shared or committed.
- **[Recorded]** `libopus` for aarch64, about 208 KB. The stock
  system does not provide it. In the author's layout it lives
  under `musegadget-bundle/musegadget-voice/lib/`, which
  `muse-button.py` puts on `LD_LIBRARY_PATH`.
- **[Recorded]** `libmuse_wakeword.so`, about 1.8 MB, for
  wake-word detection. The trigger phrase "Hey Muse" is fixed in
  the model and cannot be changed. Whether this library may be
  redistributed is not established here, so it is not included.
- **[Recorded]** A separate CA bundle,
  `qingping-ca-certificates.crt`, supplied through
  `SSL_CERT_FILE` (with `SSL_CERT_DIR=/nonexistent`), because the
  stock trust store rejected the connection the voice features
  need. The stock trust store itself was not modified.

Space matters: `/userdata` is about 146 MB in total. On the
author's device 137 MB was free before modification and about
47 MB was free after the bundled Python runtime was added.
Check the remaining space before copying anything large.

## Layout on the device

**[Recorded]** The code in this repository expects exactly these
paths:

```
/userdata/musegadget-bundle/
    python/bin/python3.12        bundled CPython
    qingping_live.py             voice call entry point (in this repo)
    libmuse_wakeword.so          wake-word library
    qingping-ca-certificates.crt CA bundle for SSL_CERT_FILE
    musegadget-voice/lib/        libopus (on LD_LIBRARY_PATH)
/userdata/musegadget-state/      SDK pairing state (contains a token)
```

`muse-button.py` starts the voice call and the SDK daemon with
`MUSEGADGET_STATE_DIR=/userdata/musegadget-state`,
`MUSE_WAKEWORD_LIBRARY` pointing at the wake-word library, and
`SSL_CERT_FILE` pointing at the CA bundle. `run-home.sh` starts
the daemon the same way after a reboot. If your layout differs,
those paths are what you have to change.

## How the author's setup was actually done

**[Recorded]** The Qingping Air Monitor 2 does not expose a
Bluetooth adapter to its Linux system, even though Bluetooth
software is present. Pairing a Muse gadget with the Muse app
needs Bluetooth, so pairing could not be done on the device
itself.

**[Recorded]** Instead, the SDK was first installed and paired
on another Linux computer with Bluetooth, using a phone running
the Muse app. Pairing completed there: `musegadget info`
reported version 0.1.0 and `paired: yes`. The bundled Python
tree and the pairing state were then copied to the Qingping
device under `/userdata/`. After that, the device alone ran the
SDK: `musegadget info` on the device returned `paired: yes`,
and direct text messages and realtime voice calls from the
device alone worked. The pairing state also survived a reboot
of the device.

**[Recorded]** The CA bundle was added after the first on-device
run failed on certificate verification; pointing `SSL_CERT_FILE`
at the separate bundle and setting `SSL_CERT_DIR=/nonexistent`
let the session start. `libopus` and the wake-word library were
added for voice and wake-word support, and voice was verified
with a WAV round trip before realtime calls.

## Procedure for a reader

This is the reconstructed order. Exact commands for obtaining
the SDK and building the Python bundle are not in the author's
records, so they are described by shape only; follow the Muse
Gadget SDK documentation for the current commands.

1. **[Reconstructed]** Obtain the Muse Gadget SDK (`musegadget`,
   version 0.1.0 in the author's setup) and read its pairing
   instructions.
2. **[Reconstructed]** Prepare an aarch64 Python bundle that runs
   on glibc 2.29: CPython 3.12 with `cryptography`, `websockets`,
   and `cffi`, plus the SDK installed into it. The author's
   bundle is about 84 MB unpacked; confirm `/userdata` has room
   before copying.
3. **[Recorded in outline]** On a Linux computer with Bluetooth,
   run the SDK and pair it with your own Muse account using the
   Muse app on a phone. Confirm with `musegadget info` that it
   reports `paired: yes`.
4. **[Recorded in outline]** Copy the bundle to
   `/userdata/musegadget-bundle/` and the pairing state to
   `/userdata/musegadget-state/` on the Qingping Air Monitor 2
   (for example over adb, the same way the rest of this project
   is transferred). Keep the pairing state private; it contains
   a token.
5. **[Reconstructed]** Add aarch64 `libopus` under
   `musegadget-bundle/musegadget-voice/lib/`, the wake-word
   library as `musegadget-bundle/libmuse_wakeword.so`, and a CA
   bundle as `musegadget-bundle/qingping-ca-certificates.crt`.
   Where to obtain the wake-word library is not in the author's
   records; without it, voice calls can still work but the wake
   word does not.
6. **[Recorded]** Verify on the device with the bundled Python,
   in this shape (exact flags depend on the SDK version):

   > `MUSEGADGET_STATE_DIR=/userdata/musegadget-state /userdata/musegadget-bundle/python/bin/python3.12 -m musegadget info`

   It should report `paired: yes`. If certificate verification
   fails, set `SSL_CERT_FILE` to the CA bundle and
   `SSL_CERT_DIR=/nonexistent`, as `run-home.sh` does.
7. **[Reconstructed]** Test in stages: a text message first,
   then a voice call from the weather panel, then the wake word.
   The daemon is started by `run-home.sh` and by
   `muse-button.py`; logs are in `/tmp/musegadget.log` and
   disappear on reboot.

## Security notes

- The pairing state contains a token tied to your Muse account.
  Never share it, commit it, or put it in a repository. Anyone
  holding it can act as your paired gadget.
- `credentials.json` for device control stays on the device
  only, as described in [INSTALL.md](INSTALL.md). Nothing in
  this chapter changes that.
- No secrets of any kind belong in this repository; the bundle
  and state live only under `/userdata/` on the device.

## Roll back

Delete `/userdata/musegadget-bundle/` and
`/userdata/musegadget-state/` on the device. That removes the
bundled Python, the SDK, the pairing state, and the voice
libraries, and returns the device to its prior state. The
firmware and stock files are never modified by this setup; the
custom home screen keeps working without Muse voice.
