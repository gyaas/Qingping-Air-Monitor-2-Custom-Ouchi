# Third-party notices

The original code and documentation in this repository are licensed
under the MIT License (see [LICENSE](LICENSE)). The components
below are not covered by that license; each keeps its own license.

- **GStreamer** — the custom plugins in `gst-plugins/` (sources in
  `Analysis/`) link against the stock GStreamer libraries on the
  device. GStreamer is licensed under the GNU Lesser General Public
  License (LGPL). GStreamer itself is not redistributed here.
- **faad2** — `libgstqpaacdec` (source: `Analysis/gstqpaacdec.c`)
  is an AAC decoder element built on faad2, which is distributed
  under the GNU General Public License (GPL). The prebuilt
  `gst-plugins/libgstqpaacdec.so` contains faad2 code and remains
  subject to faad2's license. faad2 sources are not included in
  this repository.
- **libsrt** — `libgstqpsrtsrc` (source: `Analysis/gstqpsrtsrc.c`)
  statically links libsrt 1.5.4, which is licensed under the
  Mozilla Public License 2.0 (MPL-2.0). The prebuilt
  `gst-plugins/libgstqpsrtsrc.so` contains libsrt code and remains
  subject to the MPL-2.0. libsrt sources are not included in this
  repository.
- **Stock system components** — Qt, Rockchip MPP and RGA, OpenSSL,
  ALSA, BusyBox, and other libraries provided by the device's stock
  system are used as-is on the device and are not redistributed
  here. Their respective licenses apply.
- **Device-side prerequisites not included here** — the bundled
  Python runtime, the Muse gadget SDK, the wake-word library, and
  libopus must already be present on the device; they are not part
  of this repository and their own licenses apply.
- **Stock assets** — no stock firmware, stock application code, or
  extracted stock images are included. Weather icons are simple
  placeholder images drawn for this project.

This project is not affiliated with or endorsed by the device
maker. The device name is used only to say which device the
software works with.
