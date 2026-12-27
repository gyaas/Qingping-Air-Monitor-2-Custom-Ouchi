import QtQuick 2.12
import "theme.js" as Theme

// Flexible home screen for the CGS2 (720x720).
// Everything visual comes from theme.js, which apply-theme.ps1
// generates from themes/<name>/theme.json. To change the look,
// edit a theme.json (background / character image, positions,
// sizes, colors, message, which sensors show) and re-apply it;
// this file does not need editing. No animation anywhere.
//
// Dynamic message: when cfg.messageDynamic is true, message.json
// next to this file ({"message": "...", "expiresAt": <unix ms>})
// overrides cfg.message while present and unexpired. Written from
// Windows by send-message.ps1 over USB (adb push).
//
// Sensor values are polled from /tmp/qingping-home-state.json
// ({"co2": 812, "temperature": 24.6, ...}), written by
// state-updater.sh; missing values show as "--". Reading a
// local file from QML needs QML_XHR_ALLOW_FILE_READ=1, which
// run-home.sh sets.
//
// Layer order at all times (top to bottom): image (60),
// message popup (50), dropdowns / pickers (40),
// settings (30), page dots / device bottom message
// (25), pages and their buttons (20), background /
// character (0). Dots and the bottom message sit
// above the opaque page containers (20) or they are
// hidden under them; their strip (y 680+) is below
// every page's buttons, so nothing overlaps.
// Dropdowns inside a page keep a high local z so they
// stay above that page's buttons; the page container
// z (20) keeps them below the popup and the image.
Rectangle {
    id: root
    width: 720
    height: 720
    color: cfg.backgroundColor

    property var cfg: Theme.config
    property var values: ({})
    property string dateText: ""
    property string dynamicMessage: ""
    property string hh: "00"
    property string mm: "00"
    property string ss: "00"
    property string weekdayEn: ""
    property string dayColor: "white"
    property string dayColorKey: ""
    property string dayNum: ""
    // Holiday name for today, shown small at the
    // bottom of the date card. Only holidays are
    // shown; ordinary days (including Sundays and
    // non-holiday events) stay blank.
    property string dayName: ""
    property string dayNameColor: "#e75480"
    property bool settingsOpen: false
    property bool controlOpen: false
    property bool expOpen: false
    // When the experiment overlay was opened by a
    // long press. The release of that same press can
    // look like a swipe (finger drift) and would
    // close the overlay again in handleSwipe() before
    // it is ever seen, so swipes within 1.5s of
    // opening are ignored.
    property double expOpenedAt: 0
    // Set when the experiment overlay was opened by a
    // long press that started on a settings button /
    // slider, so the release click of that same press
    // does not also fire the button. Cleared on the
    // next press anywhere on the settings screen.
    property bool expSuppressClick: false
    property bool museResident: false
    property bool museDeviceFree: false
    property string aiStatus: "off"
    property bool aiOn: aiStatus.indexOf("gemini") === 0
    // Chat AI selected by weather-icon long press;
    // weather-icon tap connects to this AI (muse/gemini).
    property string aiProvider: "muse"
    // Weather-icon long-press picker (Muse / Gemini).
    property bool aiPickOpen: false
    property bool videoOpen: false
    property bool tvOpen: false
    // Right side is one device page; the title dropdown
    // selects the device (aircon / smart lighting bridge / lighting sync /
    // recorder / video switcher / smart plugs / soundbar). The list
    // and per-device buttons come from muse-button
    // /device-list (labels only, no credentials).
    property var deviceItems: []
    property string deviceSel: "aircon"
    property bool deviceDrop: false
    property string deviceStateText: ""
    property string hueErrorText: ""
    property double deviceSelectAt: 0
    function deviceCurrent() {
        for (var i = 0; i < root.deviceItems.length; i++)
            if (root.deviceItems[i].id === root.deviceSel)
                return root.deviceItems[i];
        return root.deviceItems.length > 0 ? root.deviceItems[0] : null;
    }
    function deviceLabel() {
        var cur = root.deviceCurrent();
        return cur ? cur.label : root.deviceSel;
    }
    // recorder holds its single recorder session only
    // while its screen is shown: report screen moves
    // to muse-button, which connects on arrival (via
    // the state load chained after on=1) and FIN-
    // closes on leaving, so other controllers (e.g.
    // home control app) can connect in between.
    // Session reports are sent one at a time, in
    // order: muse-button is threaded, so an on=0
    // from leaving the device page could otherwise
    // be applied after the on=1 from entering the
    // TV page and leave the TV page disconnected.
    // Only the latest queued report is kept.
    property bool aquosSessBusy: false
    property var aquosSessPending: null
    function aquosSession(on, thenLoad) {
        if (root.aquosSessBusy) {
            root.aquosSessPending = [on, thenLoad];
            return;
        }
        root.aquosSessBusy = true;
        var xhr = new XMLHttpRequest();
        xhr.onreadystatechange = function() {
            if (xhr.readyState !== XMLHttpRequest.DONE) return;
            root.aquosSessBusy = false;
            var p = root.aquosSessPending;
            root.aquosSessPending = null;
            if (p) { root.aquosSession(p[0], p[1]); return; }
            if (thenLoad && root.tvOpen)
                root.tvStateLoad();
            else if (thenLoad && root.controlOpen
                    && root.deviceSel === "aquos")
                root.deviceStateLoad();
        };
        xhr.open("GET", "http://127.0.0.1:8765/aquos-session?on="
                 + (on ? "1" : "0"));
        xhr.send();
    }
    function deviceSelect(id) {
        root.deviceSelectAt = Date.now();
        root.deviceSel = id;
        root.deviceDrop = false;
        root.hueDrop1 = false;
        root.hueDrop2 = false;
        root.controlText = "";
        root.deviceStateText = "";
        root.hueErrorText = "";
        root.cdpsDrop = false;
        root.cdpsState = null;
        root.cdpsPend = ({}); root.cdpsPendRev++;
        root.pendValues = ({}); root.pendRev++;
        if (id === "aquos") root.aquosSession(true, true);
        else {
            root.aquosSession(false, false);
            if (id === "aircon") { root.airconStateText = "";
                                   root.airconLoaded = false;
                                   root.airconLoad(); }
            else if (id === "hue") root.hueLoad();
            else root.deviceStateLoad();
        }
    }
    function deviceListLoad() {
        var xhr = new XMLHttpRequest();
        xhr.onreadystatechange = function() {
            if (xhr.readyState !== XMLHttpRequest.DONE) return;
            try {
                var items = JSON.parse(xhr.responseText);
                if (items && items.length > 0) {
                    root.deviceItems = items;
                    var found = false;
                    for (var i = 0; i < items.length; i++) {
                        if (items[i].id === root.deviceSel) found = true;
                        if (items[i].id === "huesync"
                                && items[i].pollSeconds !== undefined)
                            root.syncPollMs = Math.round(
                                items[i].pollSeconds * 1000);
                    }
                    if (!found) root.deviceSel = items[0].id;
                }
            } catch (e) {}
            root.deviceSelect(root.deviceSel);
        };
        xhr.open("GET", "http://127.0.0.1:8765/device-list");
        xhr.send();
    }
    function deviceStateLoad() {
        var id = root.deviceSel;
        var xhr = new XMLHttpRequest();
        xhr.onreadystatechange = function() {
            if (xhr.readyState === XMLHttpRequest.DONE
                    && root.deviceSel === id) {
                root.deviceStateText = xhr.responseText;
                if (id === "huesync" && !root.sliderDrag
                        && Date.now() - root.syncSendAt > 4000) {
                    // Periodic fetch: let the sliders
                    // follow the box again (a just-sent
                    // value is kept for 4s so it does
                    // not snap back before the box
                    // applies it).
                    delete root.pendValues[
                        "huesync:intensity_set"];
                    delete root.pendValues[
                        "huesync:brightness_set"];
                    root.pendRev++;
                }
                if (id === "cdps") {
                    try {
                        root.cdpsState = JSON.parse(xhr.responseText);
                    } catch (e) { root.cdpsState = null; }
                }
            }
        };
        xhr.open("GET", "http://127.0.0.1:8765/device-state?device="
                 + encodeURIComponent(id));
        xhr.send();
    }
    // lighting sync state text carries "|inputN=name|status"
    // tokens after the display part (appliances.py).
    // The green state line shows only the display part;
    // each HDMI button shows its name and connection
    // status on the lines below "HDMI N".
    function syncStateDisplay() {
        var t = root.deviceStateText;
        var i = t.indexOf(" |input");
        if (i < 0) i = t.indexOf(" |in=");
        return i >= 0 ? t.substring(0, i) : t;
    }
    function syncInputLabel(item) {
        var t = root.deviceStateText;
        var key = "|" + item.action + "=";
        var i = t.indexOf(key);
        var name = "";
        var status = "";
        if (i >= 0) {
            var rest = t.substring(i + key.length);
            var parts = rest.split("|");
            name = parts[0] || "";
            status = (parts[1] || "").split(" ")[0];
        }
        if (name === "") name = item.label;
        if (status === "linked")
            status = "\u63a5\u7d9a\u4e2d";
        else if (status === "unplugged")
            status = "\u672a\u63a5\u7d9a";
        else if (status === "")
            status = "--";
        return item.label + "\n" + name + "\n" + status;
    }
    function yasMuted() {
        return root.deviceSel === "yas109"
            && (" " + root.deviceStateText + " ")
                   .indexOf(" mute ") >= 0;
    }
    // lighting sync only: poll the state while its screen
    // is shown, so sync started/stopped elsewhere
    // (app, CEC, the box itself) updates the sync
    // start/stop button, input highlight and slider
    // values without a manual refresh. Other devices
    // are not polled (recorder session, plug API rate).
    // Interval from settings.json
    // hue.sync-poll-seconds via /device-list
    // (default 4s, same as home control app; 0 = off).
    property int syncPollMs: 4000
    Timer {
        interval: root.syncPollMs > 0 ? root.syncPollMs : 4000
        repeat: true
        running: root.controlOpen
                 && root.deviceSel === "huesync"
                 && root.syncPollMs > 0
                 && !root.deviceDrop && !root.sliderDrag
        onTriggered: root.deviceStateLoad()
    }
    // video switcher dedicated layout state (JSON from
    // appliances._cdps_state). Slider values are
    // 0..100; dragging updates the pending value and
    // releasing sends it (no send button).
    property var cdpsState: null
    property bool cdpsDrop: false
    property bool cdpsDrag: false
    property var cdpsPend: ({})
    property int cdpsPendRev: 0
    function cdpsVal(key) {
        root.cdpsPendRev;  // rebind on pending change
        var v = root.cdpsPend[key];
        if (v !== undefined) return v;
        if (root.cdpsState && root.cdpsState.mixer)
            return root.cdpsState.mixer[key];
        return null;
    }
    function cdpsSliderSet(key, action, frac, send) {
        var v = Math.max(0, Math.min(100,
                                     Math.round(frac * 100)));
        root.cdpsPend[key] = v;
        root.cdpsPendRev++;
        if (send)
            root.controlSend("cdps", action + "_" + v);
    }
    function cdpsToggle(kind) {
        var v = root.cdpsState ? root.cdpsState[kind] : null;
        if (kind === "mixer")
            v = root.cdpsState && root.cdpsState.mixer
                ? root.cdpsState.mixer.enabled : null;
        if (v === null || v === undefined) {
            root.deviceRefresh();
            return;
        }
        root.controlSend("cdps", kind + (v ? "_off" : "_on"));
    }
    function cdpsMixerUsable() {
        return !!(root.cdpsState && root.cdpsState.mixer
                  && root.cdpsState.mixer.enabled
                  && root.cdpsState.mixerAvailable);
    }
    // Aircon-style stepper rows in the generic device
    // grid (same layout as the aircon temperature /
    // fan rows): label, -, pending value, +, send, in
    // one row. -/+ only change the pending value on
    // screen; send transmits "<action>_<value>".
    // Pending values are keyed by device + action and
    // cleared when another device is selected. Until
    // edited, the value follows the state text (the
    // action's "parse" token precedes the number, or
    // the level name for a "levels" stepper, whose
    // value is the index into the level names).
    property var pendValues: ({})
    property int pendRev: 0
    function stepperKey(item) {
        return root.deviceSel + ":" + item.action;
    }
    function stepperValue(item) {
        root.pendRev;  // rebind on pending change
        var v = root.pendValues[root.stepperKey(item)];
        if (v !== undefined) return v;
        if (item.parse) {
            var t = " " + root.deviceStateText + " ";
            var i = t.indexOf(" " + item.parse + " ");
            if (i >= 0) {
                var rest = t.substring(
                    i + item.parse.length + 2);
                if (item.levels) {
                    for (var k = 0; k < item.levels.length;
                         k++) {
                        if (rest.indexOf(item.levels[k]
                                         + " ") === 0)
                            return k;
                    }
                } else {
                    var n = parseInt(rest);
                    if (!isNaN(n)) return n;
                }
            }
        }
        return null;
    }
    function stepperText(item) {
        var v = root.stepperValue(item);
        if (v === null) return "--";
        return item.levels ? item.levels[v] : v;
    }
    function stepperStep(item, dir) {
        var v = root.stepperValue(item);
        if (v === null) return;
        v = Math.max(item.min,
                     Math.min(item.max, v + dir * item.step));
        root.pendValues[root.stepperKey(item)] = v;
        root.pendRev++;
    }
    function stepperSend(item) {
        var v = root.stepperValue(item);
        if (v === null) return;
        root.controlSend(root.deviceSel,
                         item.action + "_"
                         + (item.levels ? item.levels[v]
                                        : v));
    }
    // Slider variant of the stepper row (soundbar
    // volume, lighting sync intensity): dragging changes
    // the pending value snapped to the item step,
    // releasing sends it, video switcher mixer style. There
    // is no send button. sliderDrag disables the
    // page swipe while dragging, like cdpsDrag.
    property bool sliderDrag: false
    property double syncSendAt: 0
    function sliderSet(item, frac, send) {
        frac = Math.max(0, Math.min(1, frac));
        var raw = item.min + frac * (item.max - item.min);
        var v = item.min
            + Math.round((raw - item.min) / item.step)
              * item.step;
        v = Math.max(item.min, Math.min(item.max, v));
        root.pendValues[root.stepperKey(item)] = v;
        root.pendRev++;
        if (send) {
            if (root.deviceSel === "huesync")
                root.syncSendAt = Date.now();
            root.controlSend(root.deviceSel,
                             item.action + "_"
                             + (item.levels ? item.levels[v]
                                            : v));
        }
    }
    function sliderFrac(item) {
        var v = root.stepperValue(item);
        if (v === null || item.max === item.min) return 0;
        return (v - item.min) / (item.max - item.min);
    }
    // Update button at the top right: reload
    // the current device state (all device kinds).
    function deviceRefresh() {
        root.controlText = "";
        root.cdpsPend = ({}); root.cdpsPendRev++;
        if (root.deviceSel === "aircon") root.airconLoad();
        else if (root.deviceSel === "hue") root.hueLoad();
        else root.deviceStateLoad();
    }
    // Unified top row: power (or lighting pairing) at the
    // top left, device dropdown in the center using
    // all remaining width, update at the top right.
    // The two side buttons have equal width so the
    // dropdown stays centered. Power is one button
    // labeled power: green while ON, red while OFF,
    // neutral while unknown (tap only reloads state,
    // never sends a guessed direction).
    function devicePowerState() {
        var t = root.deviceSel === "aircon"
                ? root.airconStateText : root.deviceStateText;
        if (root.deviceSel === "huesync") {
            if (t.indexOf("powersave") === 0) return -1;
            if (t.indexOf("passthrough") === 0
                    || t.indexOf("video") === 0
                    || t.indexOf("game") === 0
                    || t.indexOf("music") === 0) return 1;
            return 0;
        }
        if (root.deviceSel === "cdps") {
            if (root.cdpsState && root.cdpsState.power === "On")
                return 1;
            if (root.cdpsState
                    && root.cdpsState.power === "Standby")
                return -1;
            return 0;
        }
        if (root.deviceSel.indexOf("switchbot:") === 0) {
            if (t.indexOf("OFF") === 0) return -1;
            if (t.indexOf("ON") === 0) return 1;
            return 0;
        }
        // aircon / aquos / yas109: state starts with
        // the power ON/OFF marker.
        if (t.indexOf("\u96fb\u6e90ON") === 0) return 1;
        if (t.indexOf("\u96fb\u6e90OFF") === 0) return -1;
        return 0;
    }
    function devicePowerToggle() {
        var st = root.devicePowerState();
        if (st === 0) { root.deviceRefresh(); return; }
        var on = root.deviceSel.indexOf("switchbot:") === 0
                 ? "on" : "power_on";
        var off = root.deviceSel.indexOf("switchbot:") === 0
                  ? "off" : "power_off";
        root.controlSend(root.deviceSel, st > 0 ? off : on);
    }
    // lighting pairing button at the top left (lighting only).

    function huePair() {
        root.controlText = "Push hue bridge button...";
        var xhr = new XMLHttpRequest();
        xhr.onreadystatechange = function() {
            if (xhr.readyState === XMLHttpRequest.DONE) {
                root.controlText = xhr.responseText;
                root.hueLoad();
            }
        };
        xhr.open("GET", "http://127.0.0.1:8765/hue-pair");
        xhr.send();
    }
    // Page order: 0 TV, 1 video, 2 main, 3 device.
    // The experiment screen is not a page: it is an
    // overlay opened by long-pressing the calendar
    // (date card) or the settings screen. The TV page is leftmost: the TV
    // stream (video.tv-channel in settings.json,
    // url12 = Channel 2) on top, recorder remote
    // rows (program
    // info through the color buttons) below, no
    // page dots there.
    property int pageIdx: tvOpen ? 0 : (videoOpen ? 1
                             : (controlOpen ? 3 : 2))
    // Side pages return to main after a long stay
    // (settings.json side-page-timeout-hours via
    // /page-timeout, default 3h, 0 = never), so
    // falling asleep on the video page stops
    // playback and frees the speaker for the alarm.
    // Leaving the video page unloads VideoLayer;
    // leaving the device page FIN-closes recorder.
    // The stay clock restarts on every page change.
    property real sideTimeoutMs: 3 * 3600 * 1000
    property double sideSince: 0
    function pageTimeoutLoad() {
        var xhr = new XMLHttpRequest();
        xhr.onreadystatechange = function() {
            if (xhr.readyState === XMLHttpRequest.DONE) {
                var v = parseFloat(xhr.responseText);
                if (!isNaN(v) && v >= 0)
                    root.sideTimeoutMs = v * 3600 * 1000;
            }
        };
        xhr.open("GET", "http://127.0.0.1:8765/page-timeout");
        xhr.send();
    }
    onPageIdxChanged: {
        root.sideSince = root.pageIdx !== 2 ? Date.now() : 0;
        if (root.pageIdx !== 2) root.pageTimeoutLoad();
    }
    onExpOpenChanged: {
        // The experiment overlay also returns to main
        // after the side-page timeout.
        if (root.expOpen) {
            root.sideSince = Date.now();
            root.pageTimeoutLoad();
        } else if (root.pageIdx === 2) {
            root.sideSince = 0;
        }
    }
    Timer {
        interval: 30000
        repeat: true
        running: (root.pageIdx !== 2 || root.expOpen)
                 && root.sideTimeoutMs > 0
        onTriggered: {
            if (root.sideSince > 0
                    && Date.now() - root.sideSince
                       >= root.sideTimeoutMs) {
                root.expOpen = false;
                root.tvOpen = false;
                root.videoOpen = false;
                root.controlOpen = false;
                root.settingsOpen = false;
            }
        }
    }
    // Playback starts 2s after the video page is shown, so
    // swiping through it stays smooth; leaving before the
    // timer fires cancels the start (videoDelayTimer below).
    property bool videoPlayReady: false
    onVideoOpenChanged: {
        // Tell muse-button so it pauses the stock
        // noise analysis (1 s arecord/sox cycle) while
        // the video page is open; it stalls RTSP once
        // a second. Resumed on close.
        var xhr = new XMLHttpRequest();
        xhr.open("GET", "http://127.0.0.1:8765/video-state?on="
                 + (videoOpen ? "1" : "0"));
        xhr.send();
        if (videoOpen) {
            root.videoPlayReady = false;
            videoDelayTimer.restart();
            videoPoll(); battPoll(); logPoll();
        } else {
            videoDelayTimer.stop();
            root.videoPlayReady = false;
            videoDrop = false;
        }
    }
    // TV page: recorder buttons are the device-page
    // remote rows from program info through the
    // color buttons (actions slice below), reused
    // as-is so widths/heights/colors match. The
    // recorder session is held only while this page
    // (or the recorder device screen) is shown and
    // FIN-closed on leaving, same as the device
    // page. Playback starts after the same 2s
    // delay as the video page, so swiping through
    // the TV page never starts the RTSP stream.
    property var tvActions: []
    property string tvStateText: ""
    property bool tvPlayReady: false
    property string tvUrl: ""
    property int tvIndex: -1
    property string tvAspect: tvIndex >= 0
        ? (videoAspects[tvIndex] || "16:9") : "16:9"
    property string tvCodec: tvIndex >= 0
        ? (videoCodecs[tvIndex] || "") : ""
    property int tvMaxBitrate: tvIndex >= 0
        ? (videoMaxBitrates[tvIndex] || 0) : 0
    function tvStateLoad() {
        var xhr = new XMLHttpRequest();
        xhr.onreadystatechange = function() {
            if (xhr.readyState === XMLHttpRequest.DONE
                    && root.tvOpen) {
                root.tvStateText = xhr.responseText;
                root.tvErrorText =
                    xhr.responseText.indexOf("error") === 0
                    ? xhr.responseText : "";
            }
        };
        xhr.open("GET", "http://127.0.0.1:8765/device-state"
                 + "?device=aquos");
        xhr.send();
    }
    function tvActionsLoad() {
        var xhr = new XMLHttpRequest();
        xhr.onreadystatechange = function() {
            if (xhr.readyState !== XMLHttpRequest.DONE) return;
            try {
                var items = JSON.parse(xhr.responseText);
                for (var i = 0; i < items.length; i++) {
                    if (items[i].id === "aquos") {
                        // Skip the channel row; keep
                        // program info .. color buttons
                        // (5 rows, 16 buttons). On the TV
                        // page only, the display button
                        // becomes the home-screen button
                        // (same size; the device-page
                        // remote keeps display).
                        var acts =
                            items[i].actions.slice(4, 20);
                        for (var j = 0; j < acts.length; j++)
                            if (acts[j].action === "disp")
                                acts[j] = {
                                    action: "home",
                                    label: "\u30db\u30fc\u30e0"
                                           + "\u753b\u9762",
                                    w: acts[j].w,
                                    h: acts[j].h,
                                    fs: acts[j].fs };
                        root.tvActions = acts;
                        break;
                    }
                }
            } catch (e) {}
        };
        xhr.open("GET", "http://127.0.0.1:8765/device-list");
        xhr.send();
    }
    function tvFetch() {
        if (root.tvIndex < 0) { root.tvUrl = ""; return; }
        var xhr = new XMLHttpRequest();
        xhr.onreadystatechange = function() {
            if (xhr.readyState === XMLHttpRequest.DONE
                    && xhr.status === 200)
                root.tvUrl = xhr.responseText;
        };
        xhr.open("GET", "http://127.0.0.1:8765/video-url?i="
                 + root.tvIndex);
        xhr.send();
    }
    onTvOpenChanged: {
        // Same noise-analysis pause as the video page
        // (RTSP stalls on its 1s CPU spike otherwise).
        var xhr = new XMLHttpRequest();
        xhr.open("GET", "http://127.0.0.1:8765/video-state?on="
                 + (tvOpen ? "1" : "0"));
        xhr.send();
        if (tvOpen) {
            root.tvPlayReady = false;
            tvDelayTimer.restart();
            root.controlText = "";
            root.tvErrorText = "";
            root.tvStateText = "";
            root.tvActionsLoad();
            root.videoPoll();
            root.tvVolApply();
            root.aquosSession(true, true);
        } else {
            tvDelayTimer.stop();
            root.tvPlayReady = false;
            root.controlText = "";
            root.tvErrorText = "";
            root.tvStateText = "";
            // FIN-close unless the recorder device screen
            // is the one now shown.
            if (!(root.controlOpen
                    && root.deviceSel === "aquos"))
                root.aquosSession(false, false);
        }
    }
    property var hueData: null
    property int hueCat: 0
    property int hueGroup: 0
    property bool hueDrop1: false
    property bool hueDrop2: false
    // lighting loading is driven by the device page selection
    // (deviceSel === "hue").
    function hueCats() {
        return ["\u30eb\u30fc\u30e0", "\u30be\u30fc\u30f3",
                "\u5168\u4f53\u30fb\u90e8\u5c4b\u672a\u6307\u5b9a"];
    }
    function hueGroups() {
        if (!root.hueData) return [];
        var keys = ["room", "zone", "all"];
        return root.hueData[keys[root.hueCat]] || [];
    }
    function hueCurrent() {
        var g = root.hueGroups();
        return g.length > 0 ? g[Math.min(root.hueGroup, g.length - 1)] : null;
    }
    function hueLoad() {
        var xhr = new XMLHttpRequest();
        xhr.onreadystatechange = function() {
            if (xhr.readyState !== XMLHttpRequest.DONE) return;
            try {
                root.hueData = JSON.parse(xhr.responseText);
                root.hueErrorText = "";
                // Initial selection on each load: settings.json
                // hue initial-category / initial-group (defaults:
                // zone category and the group named light).
                root.hueCat = 0;
                root.hueGroup = 0;
                var init = root.hueData["initial"] || {};
                var keys = ["room", "zone", "all"];
                var cat = keys.indexOf(init.category || "zone");
                if (cat < 0) cat = 1;
                var groups = root.hueData[keys[cat]] || [];
                for (var i = 0; i < groups.length; i++) {
                    if (groups[i].name === (init.group || "\u30e9\u30a4\u30c8")) {
                        root.hueCat = cat;
                        root.hueGroup = i;
                        break;
                    }
                }
            } catch (e) {
                root.hueData = null;
                root.hueErrorText = xhr.responseText !== ""
                    ? xhr.responseText : "HTTP " + xhr.status;
            }
        };
        xhr.open("GET", "http://127.0.0.1:8765/hue-data");
        xhr.send();
    }
    function hueSend(action, sceneId) {
        var cur = root.hueCurrent();
        if (!cur) { root.controlText = "error: no group"; return; }
        root.controlText = "\u9001\u4fe1\u4e2d...";
        var xhr = new XMLHttpRequest();
        xhr.onreadystatechange = function() {
            if (xhr.readyState === XMLHttpRequest.DONE) {
                root.controlText = xhr.responseText !== ""
                    ? xhr.responseText : "HTTP " + xhr.status;
            }
        };
        xhr.open("GET", "http://127.0.0.1:8765/control?device=hue&action="
                 + action + "&group=" + encodeURIComponent(cur.id)
                 + "&scene=" + encodeURIComponent(sceneId || ""));
        xhr.send();
    }
    function hueAllOff() {
        // Every light on the bridge (group 0), below
        // the selected-group off button. Works even
        // before a group is loaded.
        root.controlText = "\u9001\u4fe1\u4e2d...";
        var xhr = new XMLHttpRequest();
        xhr.onreadystatechange = function() {
            if (xhr.readyState === XMLHttpRequest.DONE) {
                root.controlText = xhr.responseText !== ""
                    ? xhr.responseText : "HTTP " + xhr.status;
            }
        };
        xhr.open("GET", "http://127.0.0.1:8765/control?device=hue"
                 + "&action=all_off");
        xhr.send();
    }
    property string controlText: ""
    // Connection / state errors (e.g. recorder
    // "error: no prompt") show at the very bottom for
    // as long as the error state lasts, even without a
    // button press. Other messages are button-press
    // only: they take the bottom strip from the page
    // dots for about 3s (in-progress texts stay until
    // the response replaces them), then the dots (or
    // a still-present connection error) come back.
    property string deviceErrorText:
        root.deviceSel === "hue" ? root.hueErrorText
        : (root.deviceStateText.indexOf("error") === 0
           ? root.deviceStateText : "")
    property string tvErrorText: ""
    property string bottomText: root.controlText !== ""
                                ? root.controlText
                                : (root.tvOpen
                                   ? root.tvErrorText
                                   : root.deviceErrorText)
    onControlTextChanged: {
        if (controlText === "" || controlText === "\u9001\u4fe1\u4e2d..."
                || controlText.indexOf("Push hue") === 0)
            controlTextTimer.stop();
        else
            controlTextTimer.restart();
    }
    Timer {
        id: controlTextTimer
        interval: 3000
        onTriggered: root.controlText = ""
    }
    property string airconStateText: ""
    property real timerHours: 1.0
    property int pendTemp: 24
    property int pendFan: 0
    property string airconMode: "Cool"
    // Selected-mode highlight state, from /aircon-state:
    // mode (Cool/Heat/Dry/Fan), save, internal clean and
    // timer kind ("" = no timer, "off", "on"). Nothing is
    // highlighted until the first state load finishes.
    property bool airconLoaded: false
    property bool airconSave: false
    property bool airconClean: false
    property string airconTimerKind: ""
    function airconSelColor(sel) {
        return sel ? "#2e7d4f" : root.cfg.panelColor;
    }
    function airconSelBorder(sel) { return sel ? 3 : 0; }
    // Fan range per mode (home control app original): Dry Auto-2,
    // Fan 1-5 (no Auto), Cool/Heat Auto-5.
    function fanLo() { return root.airconMode === "Fan" ? 1 : 0; }
    function fanHi() { return root.airconMode === "Dry" ? 2 : 5; }
    function clampPendFan() {
        root.pendFan = Math.max(root.fanLo(),
                                Math.min(root.fanHi(), root.pendFan));
    }
    onControlOpenChanged: {
        if (controlOpen) root.deviceListLoad();
        else { root.deviceDrop = false; root.hueDrop1 = false;
               root.hueDrop2 = false; root.cdpsDrop = false;
               // Leaving the device page FIN-closes the
               // recorder session; coming back reconnects
               // via deviceListLoad -> deviceSelect.
               root.aquosSession(false, false); }
    }
    function airconLoad() {
        var xhr = new XMLHttpRequest();
        xhr.onreadystatechange = function() {
            if (xhr.readyState === XMLHttpRequest.DONE && xhr.status === 200) {
                try {
                    var s = JSON.parse(xhr.responseText);
                    var modes = {"Cool":"\u51b7\u623f","Heat":"\u6696\u623f",
                                 "Dry":"\u9664\u6e7f","Auto":"\u81ea\u52d5",
                                 "Fan":"\u9001\u98a8"};
                    var fans = {"Auto":"\u81ea\u52d5","Min":"1","Low":"2",
                                "Mid":"3","High":"4","Max":"5"};
                    // Every attribute, including the ones
                    // that are off / unset (save OFF, clean
                    // OFF, no timer), over two lines so
                    // nothing overflows the state area.
                    // The button-press message at the
                    // bottom is short English (ir_remote.py).
                    var t = (s.power ? "\u96fb\u6e90ON " : "\u96fb\u6e90OFF ")
                        + (modes[s.mode] || s.mode) + " "
                        + s.temperature + "\u00b0C "
                        + "\u98a8\u91cf" + (fans[s.fan] || s.fan)
                        + "\n\u30bb\u30fc\u30d6"
                        + (s.saveMode ? "ON" : "OFF")
                        + " \u5185\u90e8\u30af\u30ea\u30fc\u30f3"
                        + (s.internalClean ? "ON" : "OFF")
                        + " " + (s.timer
                            ? (s.timer.kind === "off"
                               ? "\u5207" : "\u5165")
                              + "\u30bf\u30a4\u30de\u30fc"
                              + (s.timer.minutes / 60) + "h"
                            : "\u30bf\u30a4\u30de\u30fc\u7121");
                    root.airconStateText = t;
                    root.airconSave = !!s.saveMode;
                    root.airconClean = !!s.internalClean;
                    root.airconTimerKind = s.timer
                        ? s.timer.kind : "";
                    root.airconLoaded = true;
                    root.pendTemp = s.temperature;
                    var fanOrder = ["Auto","Min","Low","Mid","High","Max"];
                    root.airconMode = s.mode;
                    var fi = fanOrder.indexOf(s.fan);
                    if (fi >= 0) root.pendFan = fi;
                    root.clampPendFan();
                } catch (e) {}
            }
        };
        xhr.open("GET", "http://127.0.0.1:8765/aircon-state");
        xhr.send();
    }
    property bool museOn: false
    property int micLevel: 0
    property bool micSpeaking: false
    property bool museSpeaking: false
    property bool blinkOn: true
    property var alertSince: ({})
    function blinkActive(key) {
        if (!bandAlert(key)) return false;
        var since = alertSince[key];
        if (since === undefined) return true;
        return (Date.now() - since) < 10000;
    }
    property string popupText: ""
    property string imagePath: ""
    property string micDb: "-60.0"
    property bool micBusy: false
    property int museTick: 0
    onMuseOnChanged: if (!museOn && !aiOn) { micLevel = 0; micSpeaking = false; }
    onAiOnChanged: if (!aiOn && !museOn) { micLevel = 0; micSpeaking = false; museSpeaking = false; }
    property string daemonText: ""
    property string sysText: ""
    property string videoUrl: ""
    property bool videoUrlKnown: false
    property var videoItems: []
    property int videoIndex: 0
    property bool videoDrop: false
    // Diagnostic log saving (qp*.log in RAM). Off by
    // default; clock tap on the video page toggles it via
    // muse-button /log-state, label under the dropdown
    // shows while saving.
    property bool logOn: false
    function logPoll() {
        var xhr = new XMLHttpRequest();
        xhr.onreadystatechange = function() {
            if (xhr.readyState === XMLHttpRequest.DONE)
                root.logOn = xhr.responseText === "on";
        };
        xhr.open("GET", "http://127.0.0.1:8765/log-state");
        xhr.send();
    }
    function logToggle() {
        var xhr = new XMLHttpRequest();
        xhr.onreadystatechange = function() {
            if (xhr.readyState === XMLHttpRequest.DONE)
                root.logOn = xhr.responseText === "on";
        };
        xhr.open("GET", "http://127.0.0.1:8765/log-state?toggle=1");
        xhr.send();
    }
    property var videoAspects: []
    property string videoAspect: videoAspects[videoIndex] || "16:9"
    property var videoCodecs: []
    property string videoCodec: videoCodecs[videoIndex] || ""
    property var videoMaxBitrates: []
    property int videoMaxBitrate: videoMaxBitrates[videoIndex] || 0
    property var videoVolumes: []
    property real videoVol: 0.3
    property bool videoVolDrag: false
    property double videoVolSentAt: 0
    function videoVolSend(force, save) {
        var now = Date.now();
        if (!force && now - root.videoVolSentAt < 80) return;
        root.videoVolSentAt = now;
        // Keep the per-channel value in sync locally; on bar
        // release (save) muse-button records it as
        // urlN.volume in settings.json. Unset channels use
        // default-volume (resolved server-side in volumes).
        if (root.videoIndex < root.videoVolumes.length) {
            var vols = root.videoVolumes.slice();
            vols[root.videoIndex] = Math.round(root.videoVol * 100);
            root.videoVolumes = vols;
        }
        var xhr = new XMLHttpRequest();
        xhr.open("GET", "http://127.0.0.1:8765/video-volume?v="
                 + root.videoVol.toFixed(3)
                 + "&i=" + root.videoIndex
                 + (save ? "&save=1" : ""));
        xhr.send();
    }
    function videoVolApply() {
        if (root.videoIndex < root.videoVolumes.length
                && root.videoVolumes[root.videoIndex] !== undefined)
            root.videoVol = root.videoVolumes[root.videoIndex] / 100;
        root.videoVolSend(true, false);
    }
    // TV page volume: same per-channel volume as the
    // video page, for the TV channel (tvIndex, picked
    // by video.tv-channel in settings.json). Dragging
    // applies live via /video-volume; release records
    // it as that channel's urlN.volume, so the video
    // page shows the same value for that channel.
    property real tvVol: 0.01
    property bool tvVolDrag: false
    property double tvVolSentAt: 0
    function tvVolSend(force, save) {
        if (root.tvIndex < 0) return;
        var now = Date.now();
        if (!force && now - root.tvVolSentAt < 80) return;
        root.tvVolSentAt = now;
        if (root.tvIndex < root.videoVolumes.length) {
            var vols = root.videoVolumes.slice();
            vols[root.tvIndex] = Math.round(root.tvVol * 100);
            root.videoVolumes = vols;
        }
        if (root.videoIndex === root.tvIndex)
            root.videoVol = root.tvVol;
        var xhr = new XMLHttpRequest();
        xhr.open("GET", "http://127.0.0.1:8765/video-volume?v="
                 + root.tvVol.toFixed(3)
                 + "&i=" + root.tvIndex
                 + (save ? "&save=1" : ""));
        xhr.send();
    }
    function tvVolApply() {
        if (root.tvIndex < 0) return;
        if (root.tvIndex < root.videoVolumes.length
                && root.videoVolumes[root.tvIndex] !== undefined)
            root.tvVol = root.videoVolumes[root.tvIndex] / 100;
        root.tvVolSend(true, false);
    }
    property bool videoCfgApplied: false
    function videoPoll() {
        var xhr = new XMLHttpRequest();
        xhr.onreadystatechange = function() {
            if (xhr.readyState === XMLHttpRequest.DONE && xhr.status === 200) {
                try {
                    var cfg = JSON.parse(xhr.responseText);
                    if (cfg instanceof Array) {
                        root.videoItems = cfg;
                    } else {
                        root.videoItems = cfg.items || [];
                        root.videoAspects = cfg.aspects || [];
                        root.videoCodecs = cfg.codecs || [];
                        root.videoMaxBitrates = cfg.maxBitrates || [];
                        if (cfg.tvIndex !== undefined)
                            root.tvIndex = cfg.tvIndex;
                        else {
                            root.tvIndex = -1;
                            for (var ti = 0;
                                 ti < root.videoItems.length;
                                 ti++) {
                                var lab = root.videoItems[ti];
                                if (lab.indexOf("Channel") >= 0
                                        && lab.indexOf("ch4") >= 0) {
                                    root.tvIndex = ti;
                                    break;
                                }
                            }
                        }
                        if (root.tvOpen) root.tvFetch();
                        if (cfg.volumes !== undefined)
                            root.videoVolumes = cfg.volumes;
                        if (!root.videoCfgApplied) {
                            root.videoCfgApplied = true;
                            if (cfg.defaultIndex !== undefined
                                    && cfg.defaultIndex < root.videoItems.length)
                                root.videoIndex = cfg.defaultIndex;
                            if (cfg.volume !== undefined
                                    && root.videoVolumes.length === 0)
                                root.videoVol = cfg.volume / 100;
                            root.videoVolApply();
                        }
                        // TV page: (re)apply the TV
                        // channel volume once the list
                        // (and its volumes) is known.
                        if (root.tvOpen && !root.tvVolDrag)
                            root.tvVolApply();
                    }
                } catch (e) { root.videoItems = []; }
                if (root.videoIndex >= root.videoItems.length)
                    root.videoIndex = 0;
                if (root.videoItems.length > 0) root.videoFetch();
                else { root.videoUrl = ""; root.videoUrlKnown = true; }
            }
        };
        xhr.open("GET", "http://127.0.0.1:8765/video-list");
        xhr.send();
    }
    function videoSelect(i) {
        root.videoDrop = false;
        if (i === root.videoIndex && root.videoUrl !== "") return;
        root.videoIndex = i;
        root.videoVolApply();
        root.videoUrl = ""; root.videoUrlKnown = false;
        root.videoFetch();
    }
    function videoFetch() { var xhr = new XMLHttpRequest(); xhr.onreadystatechange = function() { if (xhr.readyState === XMLHttpRequest.DONE && xhr.status === 200) { root.videoUrl = xhr.responseText; root.videoUrlKnown = true; } }; xhr.open("GET", "http://127.0.0.1:8765/video-url?i=" + root.videoIndex); xhr.send(); }
    property string battText: "--%"
    function battPoll() {
        var xhr = new XMLHttpRequest();
        xhr.onreadystatechange = function() {
            if (xhr.readyState === XMLHttpRequest.DONE && xhr.status === 200) {
                var m = /batt (\d+)%/.exec(xhr.responseText);
                if (m) root.battText = m[1] + "%";
            }
        };
        xhr.open("GET", "http://127.0.0.1:8765/sysinfo");
        xhr.send();
    }
    property real alarmVol: 0.8
    property real overVol: 0.8
    property real micVol: 1.0
    onSettingsOpenChanged: if (settingsOpen) { volLoad(); micLoad(); }
    // Settings long press opens the experiment overlay.
    // A plain MouseArea onPressAndHold did not fire on
    // the real panel (the root swipe DragHandler can
    // steal the grab on slight finger drift and cancel
    // the MouseArea before 600ms), so the hold is timed
    // here instead: every press on the settings screen
    // (background, title, sliders, buttons) starts the
    // timer, release stops it, and a cancel (grab
    // stolen by a swipe) deliberately does not, so
    // drift cannot kill the hold. A slow swipe that
    // crosses 600ms opens the overlay and the release
    // swipe then closes it again.
    function settingsHoldStart() {
        root.expSuppressClick = false;
        settingsHoldTimer.restart();
    }
    function settingsHoldEnd() { settingsHoldTimer.stop(); }
    function micLoad() { var xhr = new XMLHttpRequest(); xhr.onreadystatechange = function() { if (xhr.readyState === XMLHttpRequest.DONE) { var v = parseFloat(xhr.responseText); if (!isNaN(v)) root.micVol = v; } }; xhr.open("GET", "http://127.0.0.1:8765/micgain"); xhr.send(); }
    function volLoad() { var xhr = new XMLHttpRequest(); xhr.onreadystatechange = function() { if (xhr.readyState === XMLHttpRequest.DONE) { var p = xhr.responseText.split(" "); if (p.length === 2) { root.alarmVol = parseFloat(p[0]); root.overVol = parseFloat(p[1]); } } }; xhr.open("GET", "http://127.0.0.1:8765/volume"); xhr.send(); }
    function volSet(key, v) { var xhr = new XMLHttpRequest(); xhr.open("GET", "http://127.0.0.1:8765/volume?" + key + "=" + v.toFixed(1)); xhr.send(); }
    function museToggle() {
        var xhr = new XMLHttpRequest();
        xhr.onreadystatechange = function() {
            if (xhr.readyState === XMLHttpRequest.DONE)
                root.museOn = (xhr.responseText === "on");
        };
        xhr.open("GET", "http://127.0.0.1:8765/toggle");
        xhr.send();
    }
    function musePoll() {
        var xhr = new XMLHttpRequest();
        xhr.onreadystatechange = function() {
            if (xhr.readyState === XMLHttpRequest.DONE)
                root.museOn = (xhr.responseText === "on");
        };
        xhr.open("GET", "http://127.0.0.1:8765/status");
        xhr.send();
        var xhr2 = new XMLHttpRequest();
        xhr2.onreadystatechange = function() {
            if (xhr2.readyState === XMLHttpRequest.DONE)
                root.popupText = xhr2.responseText;
        };
        xhr2.open("GET", "http://127.0.0.1:8765/popup");
        var xhr5 = new XMLHttpRequest();
        xhr5.onreadystatechange = function() {
            if (xhr5.readyState === XMLHttpRequest.DONE && xhr5.status === 200)
                root.imagePath = xhr5.responseText;
        };
        xhr5.open("GET", "http://127.0.0.1:8765/image");
        xhr5.send();
        var xhr6 = new XMLHttpRequest();
        xhr6.onreadystatechange = function() {
            if (xhr6.readyState === XMLHttpRequest.DONE)
                root.aiStatus = xhr6.responseText;
        };
        xhr6.open("GET", "http://127.0.0.1:8765/ai-status");
        xhr6.send();
        root.museTick++;
        if (root.settingsOpen && root.museTick % 4 === 0) {
            var xhr3 = new XMLHttpRequest();
            xhr3.onreadystatechange = function() {
                if (xhr3.readyState === XMLHttpRequest.DONE && xhr3.status === 200)
                    root.daemonText = xhr3.responseText;
            };
            xhr3.open("GET", "http://127.0.0.1:8765/daemons");
            xhr3.send();
            var xhr4 = new XMLHttpRequest();
            xhr4.onreadystatechange = function() {
                if (xhr4.readyState === XMLHttpRequest.DONE && xhr4.status === 200)
                    root.sysText = xhr4.responseText;
            };
            xhr4.open("GET", "http://127.0.0.1:8765/sysinfo");
            xhr4.send();
        }
        xhr2.send();
    }
    // Mic level from muse-button.py: GET /mic returns
    // "level speaking" (level 0-100, speaking 0/1). The SDK has
    // no user-transcript event, so this level/speaking display
    // stands in for a user utterance transcript in the popup.
    function micPoll() {
        if (root.micBusy) return;
        root.micBusy = true;
        var xhr = new XMLHttpRequest();
        xhr.onreadystatechange = function() {
            if (xhr.readyState === XMLHttpRequest.DONE) {
                root.micBusy = false;
                if (xhr.status === 200) {
                    var p = xhr.responseText.split(" ");
                    if (p.length >= 2) {
                        root.micLevel = parseInt(p[0]);
                        root.micSpeaking = (p[1] === "1");
                        if (p.length >= 3) root.micDb = p[2];
                        root.museSpeaking = (p.length >= 4 && p[3] === "1");
                    }
                }
            }
        };
        xhr.open("GET", "http://127.0.0.1:8765/mic");
        xhr.send();
    }
    function controlSend(device, action) {
        // Ignore taps that fall through from the device
        // dropdown selection (the list overlaps the first
        // button row, e.g. lighting sync sync_on).
        if (device !== "aircon" && device !== "hue"
                && Date.now() - root.deviceSelectAt < 800)
            return;
        root.controlText = "\u9001\u4fe1\u4e2d...";
        var xhr = new XMLHttpRequest();
        xhr.onreadystatechange = function() {
            if (xhr.readyState === XMLHttpRequest.DONE) {
                root.controlText = xhr.responseText !== ""
                    ? xhr.responseText : "HTTP " + xhr.status;
                if (root.tvOpen && device === "aquos")
                    root.tvStateLoad();
                else if (device === "aircon") root.airconLoad();
                else if (device !== "hue") root.deviceStateLoad();
            }
        };
        xhr.open("GET", "http://127.0.0.1:8765/control?device="
                 + encodeURIComponent(device) + "&action="
                 + encodeURIComponent(action));
        xhr.send();
    }
    // Swipe right: close control if open, else open settings.
    // Swipe left: close settings if open, else open control.
    function handleSwipe(dx, dy) {
        // Horizontal swipe wins easily: a mostly-diagonal drag
        // still counts, so scene-grid vertical scrolling does
        // not swallow page swipes.
        if (Math.abs(dx) < 60) return;
        if (Math.abs(dx) < Math.abs(dy) * 0.5) return;
        if (root.expOpen) {
            // The experiment overlay closes only via
            // its close button, never by swipe.
            return;
        }
        if (dx > 0) {
            if (root.controlOpen) root.controlOpen = false;
            else if (root.videoOpen) { root.videoOpen = false; root.tvOpen = true; }
            else if (!root.settingsOpen && !root.tvOpen) root.videoOpen = true;
        } else {
            if (root.tvOpen) { root.tvOpen = false; root.videoOpen = true; }
            else if (root.videoOpen) root.videoOpen = false;
            else if (root.settingsOpen) root.settingsOpen = false;
            else if (!root.controlOpen) {
                root.controlText = "";
                root.controlOpen = true;
            }
        }
    }

    property var labels: ({
        "co2": "CO2", "temperature": "温度", "humidity": "湿度",
        "pm25": "PM2.5", "pm10": "PM10", "tvoc": "eTVOC", "noise": "騒音"
    })
    property var flipLabels: ({
        "pm25": "PM2.5", "pm10": "PM10", "co2": "CO2", "tvoc": "eTVOC",
        "noise": "Noise", "temperature": "Temp", "humidity": "RH"
    })
    property var units: ({
        "co2": "ppm", "temperature": "°C", "humidity": "%",
        "pm25": "µg/m³", "pm10": "µg/m³", "tvoc": "ppb", "noise": "dB"
    })

    // Stock-like threshold bands: green / yellow / orange / red.
    function bandColor(key) {
        var v = root.values[key];
        if (v === undefined || v === null) return "#3a3f47";
        var g = "#35d05a", y = "#e8c832", r = "#e5484d", c = "#35b6d0";
        // Official rating thresholds from the Qingping app bundle:
        // pm25 75/150, pm10 159/350, tvoc 211/660, co2 1000/2000,
        // temperature 23/26, humidity 40/60, noise 30/60.
        if (key === "pm25") return v <= 75 ? g : v <= 150 ? y : r;
        if (key === "pm10") return v <= 159 ? g : v <= 350 ? y : r;
        if (key === "co2") return v <= 1000 ? g : v <= 2000 ? y : r;
        if (key === "tvoc") return v <= 50 ? g : v <= 150 ? y : r;
        if (key === "noise") return v <= 50 ? g : v <= 65 ? y : r;
        if (key === "temperature") return v < 23 ? c : v <= 26 ? g : y;
        if (key === "humidity") return v < 40 ? y : v <= 60 ? g : y;
        return g;
    }
    // Alert = yellow or red band (not green / cyan / gray).
    function bandAlert(key) {
        if (key === "aqi") { var a = aqiColor(); return a !== "#35d05a" && a !== "#3a3f47"; }
        if (key === "uv") { var u = uvColor(); return u !== "#35d05a" && u !== "#3a3f47"; }
        var c = bandColor(key);
        return c === "#e8c832" || c === "#e5484d" || (key === "temperature" && c === "#35b6d0");
    }
    function bandFraction(key) {
        var v = Number(root.values[key]);
        if (root.values[key] === undefined) return 0;
        var max = { "pm25": 150, "pm10": 300, "co2": 2500, "tvoc": 1000,
                    "noise": 90, "temperature": 40, "humidity": 100 }[key];
        if (!max) return 1;
        var f = v / max;
        return f < 0.05 ? 0.05 : f > 1 ? 1 : f;
    }
    function alignOf(name) {
        if (name === "center") return Text.AlignHCenter;
        if (name === "right") return Text.AlignRight;
        return Text.AlignLeft;
    }

    function pad2(v) { return (v < 10 ? "0" : "") + v; }
    function aqiColor() {
        var v = root.values["aqi"]
        if (v === undefined) return "#3a3f47"
        if (v <= 50) return "#35d05a"
        if (v <= 100) return "#e8912d"
        if (v <= 150) return "#e5484d"
        return "#a02c5a"
    }
    function uvColor() {
        var v = root.values["uv"]
        if (v === undefined) return "#3a3f47"
        if (v <= 2) return "#35d05a"
        if (v <= 5) return "#e8c832"
        if (v <= 7) return "#e8912d"
        return "#e5484d"
    }
    function fmt(key) {
        var v = root.values[key];
        if (v === undefined) return "--";
        if (key === "temperature" || key === "humidity")
            return Number(v).toFixed(1);
        return "" + Math.round(Number(v));
    }

    function jpHolidays(year) {
        var set = {};
        function add(m, d, name) { set[m + "/" + d] = name; }
        function nthMonday(m, n) {
            var first = new Date(year, m - 1, 1).getDay();
            return 1 + ((8 - first) % 7) + (n - 1) * 7;
        }
        add(1, 1, "\u5143\u65e5"); add(2, 11, "\u5efa\u56fd\u8a18\u5ff5\u306e\u65e5");
        add(2, 23, "\u5929\u7687\u8a95\u751f\u65e5"); add(4, 29, "\u662d\u548c\u306e\u65e5");
        add(5, 3, "\u61b2\u6cd5\u8a18\u5ff5\u65e5"); add(5, 4, "\u307f\u3069\u308a\u306e\u65e5");
        add(5, 5, "\u3053\u3069\u3082\u306e\u65e5"); add(8, 11, "\u5c71\u306e\u65e5");
        add(11, 3, "\u6587\u5316\u306e\u65e5"); add(11, 23, "\u52e4\u52b4\u611f\u8b1d\u306e\u65e5");
        add(1, nthMonday(1, 2), "\u6210\u4eba\u306e\u65e5");
        add(7, nthMonday(7, 3), "\u6d77\u306e\u65e5");
        add(9, nthMonday(9, 3), "\u656c\u8001\u306e\u65e5");
        add(10, nthMonday(10, 2), "\u30b9\u30dd\u30fc\u30c4\u306e\u65e5");
        add(3, Math.floor(20.8431 + 0.242194 * (year - 1980) - Math.floor((year - 1980) / 4)), "\u6625\u5206\u306e\u65e5");
        add(9, Math.floor(23.2488 + 0.242194 * (year - 1980) - Math.floor((year - 1980) / 4)), "\u79cb\u5206\u306e\u65e5");
        add(10, 1, "\u90fd\u6c11\u306e\u65e5"); // Tokyo citizens day
        // Tokyo year-end / new-year holidays
        add(12, 29, "\u5e74\u672b\u4f11\u6687"); add(12, 30, "\u5e74\u672b\u4f11\u6687");
        add(12, 31, "\u5927\u6666\u65e5");
        add(1, 2, "\u5e74\u59cb\u4f11\u6687"); add(1, 3, "\u5e74\u59cb\u4f11\u6687");
        // substitute holidays: Sunday holiday moves to next weekday
        var keys = Object.keys(set);
        for (var i = 0; i < keys.length; i++) {
            var md = keys[i].split("/");
            var dt = new Date(year, Number(md[0]) - 1, Number(md[1]));
            if (dt.getDay() === 0) {
                do { dt.setDate(dt.getDate() + 1); }
                while (set[(dt.getMonth() + 1) + "/" + dt.getDate()]);
                set[(dt.getMonth() + 1) + "/" + dt.getDate()] = "\u632f\u66ff\u4f11\u65e5";
            }
        }
        // citizens holiday: weekday sandwiched by two holidays
        for (var m = 1; m <= 12; m++) {
            var dim = new Date(year, m, 0).getDate();
            for (var d = 1; d <= dim; d++) {
                if (set[m + "/" + d]) continue;
                var cur = new Date(year, m - 1, d);
                if (cur.getDay() === 0) continue;
                var prev = new Date(year, m - 1, d - 1);
                var nxt = new Date(year, m - 1, d + 1);
                if (set[(prev.getMonth() + 1) + "/" + prev.getDate()] &&
                    set[(nxt.getMonth() + 1) + "/" + nxt.getDate()])
                    set[m + "/" + d] = "\u56fd\u6c11\u306e\u4f11\u65e5";
            }
        }
        return set;
    }
    function skyColor() {
        var sky = root.values["skycon"] === undefined ? "" : root.values["skycon"];
        if (sky.indexOf("SNOW") >= 0) return "#bfe8ff";
        if (sky.indexOf("RAIN") >= 0) return "#4da3ff";
        if (sky === "CLEAR_NIGHT" || sky === "PARTLY_CLOUDY_NIGHT") return "#7a6fd0";
        if (sky.indexOf("PARTLY") >= 0) return "#e8c84a";
        if (sky === "CLOUDY") return "#9aa3ad";
        if (sky === "FOG") return "#cfd4da";
        if (sky === "HAZE" || sky === "DUST" || sky === "SAND") return "#c08a4a";
        if (sky === "WIND") return "#3fbfae";
        return "#f59e0b";
    }
    function updateDayColor(now) {
        var key = now.getFullYear() + "/" + (now.getMonth() + 1) + "/" + now.getDate();
        if (key === dayColorKey) return;
        dayColorKey = key;
        var dow = now.getDay();
        var md = (now.getMonth() + 1) + "/" + now.getDate();
        var hol = jpHolidays(now.getFullYear())[md];
        if (dow === 0 || hol) dayColor = "#e75480";
        else if (dow === 6) dayColor = "#4da3ff";
        else dayColor = "white";
        // Holiday name only. Ordinary days stay blank:
        // no weekday name and no non-holiday events.
        if (hol) { dayName = hol; dayNameColor = "#e75480"; }
        else dayName = "";
    }
    function updateClock() {
        var now = new Date();
        hh = pad2(now.getHours()); mm = pad2(now.getMinutes());
        ss = pad2(now.getSeconds());
        weekdayEn = ["Sun","Mon","Tue","Wed","Thu","Fri","Sat"][now.getDay()];
        dayNum = "" + now.getDate();
        updateDayColor(now);
    }
    function updateDate() {
        var now = new Date();
        var days = ["日", "月", "火", "水", "木", "金", "土"];
        dateText = (now.getMonth() + 1) + "月" + now.getDate() + "日（"
                 + days[now.getDay()] + "）";
    }

    function pollState() {
        var xhr = new XMLHttpRequest();
        xhr.onreadystatechange = function() {
            if (xhr.readyState === XMLHttpRequest.DONE && xhr.responseText) {
                try { root.values = JSON.parse(xhr.responseText); }
                catch (e) { /* keep previous values */ }
            }
        };
        xhr.open("GET", "file:///tmp/qingping-home-state.json");
        xhr.send();
    }

    function pollMessage() {
        var xhr = new XMLHttpRequest();
        xhr.onreadystatechange = function() {
            if (xhr.readyState === XMLHttpRequest.DONE && xhr.responseText) {
                try {
                    var m = JSON.parse(xhr.responseText);
                    if (m.expiresAt && Date.now() > m.expiresAt)
                        root.dynamicMessage = "";
                    else
                        root.dynamicMessage = m.message || "";
                } catch (e) { /* keep previous message */ }
            }
        };
        xhr.open("GET", "message.json");
        xhr.send();
    }

    Component.onCompleted: { updateDate(); updateClock(); pollState(); pollMessage(); videoPoll(); aiSelectPoll(); }
    function aiSelectPoll() {
        var xhr = new XMLHttpRequest();
        xhr.onreadystatechange = function() {
            if (xhr.readyState === XMLHttpRequest.DONE
                    && (xhr.responseText === "muse"
                        || xhr.responseText === "gemini"))
                root.aiProvider = xhr.responseText;
        };
        xhr.open("GET", "http://127.0.0.1:8765/ai-select");
        xhr.send();
    }
    function aiSelectSet(provider) {
        root.aiProvider = provider;
        root.aiPickOpen = false;
        var xhr = new XMLHttpRequest();
        xhr.open("GET", "http://127.0.0.1:8765/ai-select?provider=" + provider);
        xhr.send();
    }

    Timer {
        interval: 1000
        running: cfg.layoutStyle === "flip" || root.videoOpen
        repeat: true
        onTriggered: root.updateClock()
    }
    Timer {
        interval: 30000
        running: root.videoOpen
        repeat: true
        onTriggered: root.battPoll()
    }
    Timer {
        interval: 30000
        running: true
        repeat: true
        onTriggered: root.updateDate()
    }
    Timer {
        interval: 2000
        // Pause sensor poll while video plays (main
        // thread jank); values refresh after leaving video.
        running: !root.museOn && !root.videoOpen && !root.tvOpen
        repeat: true
        onTriggered: root.pollState()
    }
    Timer {
        interval: 500
        running: true
        repeat: true
        onTriggered: root.musePoll()
    }
    Timer {
        interval: 100
        running: (root.museOn || root.aiOn) && root.popupText !== ""
        repeat: true
        onTriggered: root.micPoll()
    }
    // Alert frame blink (approved exception to the no-animation rule).
    Timer {
        interval: 600
        running: !root.museOn && !root.videoOpen && !root.tvOpen
        repeat: true
        onTriggered: {
            root.blinkOn = !root.blinkOn;
            var keys = ["pm25", "pm10", "co2", "tvoc", "noise", "temperature", "humidity", "aqi", "uv"];
            var next = {};
            for (var i = 0; i < keys.length; i++) {
                var k = keys[i];
                if (root.bandAlert(k))
                    next[k] = root.alertSince[k] !== undefined ? root.alertSince[k] : Date.now();
            }
            root.alertSince = next;
        }
    }
    Timer {
        interval: 5000
        running: cfg.messageDynamic === true
        repeat: true
        onTriggered: root.pollMessage()
    }

    Image {
        anchors.fill: parent
        source: cfg.backgroundImage
        visible: cfg.backgroundImage !== ""
        opacity: cfg.backgroundOpacity
        fillMode: cfg.backgroundMode === "fit" ? Image.PreserveAspectFit
                : cfg.backgroundMode === "stretch" ? Image.Stretch
                : Image.PreserveAspectCrop
        asynchronous: true
    }

    Rectangle {
        anchors.fill: parent
        color: "black"
        opacity: cfg.dim
        visible: cfg.dim > 0
    }

    Image {
        source: cfg.characterImage
        visible: cfg.characterImage !== "" && cfg.characterWidth > 0
        x: cfg.characterX
        y: cfg.characterY
        width: cfg.characterWidth
        fillMode: Image.PreserveAspectFit
        opacity: cfg.characterOpacity
        asynchronous: true
        transform: Scale {
            xScale: cfg.characterFlip ? -1 : 1
            origin.x: cfg.characterWidth / 2
        }
    }

    Rectangle {
        visible: cfg.layoutStyle !== "flip" && cfg.clockPanelOpacity > 0
        x: cfg.clockX - 20
        y: cfg.clockY - 12
        width: clock.width + 40
        height: clock.height + 24
        radius: 24
        color: "black"
        opacity: cfg.clockPanelOpacity
    }

    ClockHHMMSS {
        visible: cfg.layoutStyle !== "flip"
        id: clock
        x: cfg.clockX
        y: cfg.clockY
        pixelSize: cfg.clockPixelSize
        color: cfg.clockColor
    }

    Text {
        visible: cfg.layoutStyle !== "flip" && cfg.dateShow
        text: root.dateText
        x: cfg.dateX
        y: cfg.dateY
        width: cfg.dateWidth
        horizontalAlignment: root.alignOf(cfg.dateAlign)
        font.pixelSize: cfg.datePixelSize
        color: cfg.dateColor
    }

    Rectangle {
        visible: cfg.layoutStyle !== "flip" && cfg.sensorsShow && cfg.sensorsPanelOpacity > 0
        x: cfg.sensorsX - 18
        y: cfg.sensorsY - 14
        width: sensorGrid.width + 36
        height: sensorGrid.height + 28
        radius: 20
        color: "black"
        opacity: cfg.sensorsPanelOpacity
    }

    Grid {
        id: sensorGrid
        visible: cfg.layoutStyle !== "flip" && cfg.sensorsShow
        x: cfg.sensorsX
        y: cfg.sensorsY
        columns: cfg.sensorsColumns
        columnSpacing: 48
        rowSpacing: 14

        Repeater {
            model: cfg.sensorItems
            Text {
                font.pixelSize: cfg.sensorsPixelSize
                color: cfg.sensorsColor
                text: root.labels[modelData] + " "
                    + root.fmt(modelData)
                    + " " + root.units[modelData]
            }
        }
    }


    // Device-default flip-clock layout (stock-like): weather / city /
    // AQI / date card on top, HH MM SS panels, sensor row at bottom.
    // Weather and AQI come from state.json keys weatherTemp / aqi.
    Item {
        z: 20
        visible: cfg.layoutStyle === "flip"
        width: 720; height: 720
        x: (2 - root.pageIdx) * 720
        Behavior on x { NumberAnimation { duration: 250 } }

        Row {
            anchors.horizontalCenter: parent.horizontalCenter
            y: 36; spacing: 18
            Rectangle {
                z: 10
                width: 118; height: 118; radius: 16
                color: root.museOn ? "#2e7d4f" : cfg.panelColor
                border.width: 3; border.color: root.skyColor()
                Image {
                    anchors.centerIn: parent; width: 96; height: 96
                    fillMode: Image.PreserveAspectFit
                    source: {
                        var sky = root.values["skycon"] === undefined ? "" : root.values["skycon"]
                        var base = "themes/device-default/weather/"
                        if (sky.indexOf("SNOW") >= 0) return base + "snow.png"
                        if (sky === "LIGHT_RAIN") return base + "light-rain.png"
                        if (sky.indexOf("RAIN") >= 0) return base + "rain.png"
                        if (sky === "CLEAR_NIGHT") return base + "clear-night.png"
                        if (sky === "PARTLY_CLOUDY_DAY") return base + "partly-day.png"
                        if (sky === "PARTLY_CLOUDY_NIGHT") return base + "partly-night.png"
                        if (sky === "CLOUDY") return base + "cloudy.png"
                        if (sky === "FOG") return base + "fog.png"
                        if (sky === "HAZE" || sky === "DUST" || sky === "SAND") return base + "haze.png"
                        if (sky === "WIND") return base + "wind.png"
                        return base + "clear-day.png"
                    }
                }
            }
            Column {
                visible: cfg.weatherShow
                width: 130; spacing: 2
                Text { anchors.horizontalCenter: parent.horizontalCenter
                       text: root.values["cityName"] !== undefined ? root.values["cityName"] : (cfg.city !== "" ? cfg.city : "City")
                       font.pixelSize: 30; color: "#cfd4da" }
                Text { anchors.horizontalCenter: parent.horizontalCenter
                       text: (root.values["weatherTemp"] === undefined
                              ? "--" : Math.round(root.values["weatherTemp"])) + "\u00b0"
                       font.pixelSize: 52; font.bold: true; color: "white" }
                Text { anchors.horizontalCenter: parent.horizontalCenter
                       text: (root.values["tempMin"] === undefined ? "--" : Math.round(root.values["tempMin"]))
                             + "\u00b0/" + (root.values["tempMax"] === undefined ? "--" : Math.round(root.values["tempMax"])) + "\u00b0"
                       font.pixelSize: 24; color: "#9aa3ad" }
            }
            Item {
                visible: cfg.aqiShow
                width: 100; height: 118
                Rectangle {
                    anchors.fill: parent; anchors.margins: -4
                    radius: 10; color: "transparent"; border.width: 3
                    border.color: root.bandAlert("aqi") && (!root.blinkActive("aqi") || root.blinkOn)
                                  ? root.aqiColor() : "transparent"
                }
            Column {
                width: 100; spacing: 2
                Text { anchors.horizontalCenter: parent.horizontalCenter
                       text: "AQI"; font.pixelSize: 30; color: "#cfd4da" }
                Text { anchors.horizontalCenter: parent.horizontalCenter
                       text: root.values["aqi"] === undefined
                             ? "--" : root.values["aqi"]
                       font.pixelSize: 52; font.bold: true; color: "white" }
                Rectangle { width: 80; height: 6; radius: 3; color: "#2a2e35"
                            anchors.horizontalCenter: parent.horizontalCenter
                    Rectangle { height: 6; radius: 3; color: root.aqiColor()
                                width: root.values["aqi"] === undefined ? 0
                                       : Math.max(4, Math.min(80, 80 * root.values["aqi"] / 300)) } }
            }
            }
            Item {
                visible: cfg.aqiShow
                width: 70; height: 118
                Rectangle {
                    anchors.fill: parent; anchors.margins: -4
                    radius: 10; color: "transparent"; border.width: 3
                    border.color: root.bandAlert("uv") && (!root.blinkActive("uv") || root.blinkOn)
                                  ? root.uvColor() : "transparent"
                }
            Column {
                width: 70; spacing: 2
                Text { anchors.horizontalCenter: parent.horizontalCenter
                       text: "UV"; font.pixelSize: 30; color: "#cfd4da" }
                Text { anchors.horizontalCenter: parent.horizontalCenter
                       text: root.values["uv"] === undefined ? "--" : root.values["uv"]
                       font.pixelSize: 52; font.bold: true; color: "white" }
                Rectangle { width: 56; height: 6; radius: 3; color: "#2a2e35"
                            anchors.horizontalCenter: parent.horizontalCenter
                    Rectangle { height: 6; radius: 3; color: root.uvColor()
                                width: root.values["uv"] === undefined ? 0
                                       : Math.max(4, Math.min(56, 56 * root.values["uv"] / 11)) } }
            }
            }
            Rectangle {
                z: 10
                width: 132; height: 122; radius: 16
                color: cfg.panelColor
                Column {
                    anchors.horizontalCenter: parent.horizontalCenter
                    // y 0: weekday/day baselines match UV/AQI/Tokyo
                    // label/value rows (same font sizes, spacing 2).
                    y: 0; spacing: 2
                    Text { anchors.horizontalCenter: parent.horizontalCenter
                           text: root.weekdayEn
                           font.pixelSize: 30; color: root.dayColor === "white" ? "#cfd4da" : root.dayColor }
                    Text { anchors.horizontalCenter: parent.horizontalCenter
                           text: root.dayNum
                           font.pixelSize: 52; font.bold: true; color: root.dayColor }
                }
                // Holiday name only, inside the card
                // (132x122) at its bottom; width-capped
                // with Fit so long names shrink instead
                // of spilling out of the frame.
                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    y: 96; width: 124; height: 24
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                    text: root.dayName
                    font.pixelSize: 20; minimumPixelSize: 13
                    fontSizeMode: Text.Fit
                    elide: Text.ElideRight
                    color: root.dayNameColor
                }
            }
        }

        Row {
            anchors.horizontalCenter: parent.horizontalCenter
            y: 196; spacing: 18
            Repeater {
                model: cfg.flipSeconds ? [root.hh, root.mm, root.ss]
                                       : [root.hh, root.mm]
                Rectangle {
                    width: cfg.flipSeconds ? 208 : 316
                    height: 300; radius: 18; color: cfg.panelColor
                    Text { anchors.centerIn: parent; text: modelData
                           font.pixelSize: cfg.flipSeconds ? 150 : 210
                           font.bold: true; color: cfg.clockColor }
                    Rectangle { anchors.left: parent.left
                                anchors.right: parent.right
                                y: parent.height / 2; height: 3
                                color: "black"; opacity: 0.55 }
                }
            }
        }

        Row {
            x: 28; y: 548; spacing: 8
            Repeater {
                model: cfg.sensorItems
                Item {
                    width: 88; height: sensorCol.height
                    // Alert frame: drawn 4px outside the column so
                    // the layout size/position does not change.
                    Rectangle {
                        anchors.fill: parent; anchors.margins: -4
                        radius: 10; color: "transparent"; border.width: 3
                        border.color: root.bandAlert(modelData) && (!root.blinkActive(modelData) || root.blinkOn)
                                      ? root.bandColor(modelData) : "transparent"
                    }
                    Column {
                        id: sensorCol
                        width: 88; spacing: 2
                        Text { anchors.horizontalCenter: parent.horizontalCenter
                               text: root.flipLabels[modelData]
                               font.pixelSize: 21; color: "#cfd4da" }
                        Text { anchors.horizontalCenter: parent.horizontalCenter
                               text: root.fmt(modelData)
                               font.pixelSize: 36; font.bold: true
                               color: cfg.sensorsColor }
                        Rectangle { width: 72; height: 6; radius: 3
                                    color: "#2a2e35"
                                    anchors.horizontalCenter: parent.horizontalCenter
                            Rectangle { width: parent.width * root.bandFraction(modelData)
                                        height: parent.height; radius: 3
                                        color: root.bandColor(modelData) } }
                    }
                }
            }
        }
    }

    Text {
        visible: text !== ""
        text: (cfg.messageDynamic === true && root.dynamicMessage !== "")
              ? root.dynamicMessage : cfg.message
        x: cfg.messageX
        y: cfg.messageY
        width: cfg.messageWidth
        horizontalAlignment: root.alignOf(cfg.messageAlign)
        font.pixelSize: cfg.messagePixelSize
        color: cfg.messageColor
        wrapMode: Text.WordWrap
    }

    // Background tap swallower. Page swipes are detected by the
    // root DragHandler below, so swipes starting on buttons work
    // too. The gear button is an optional extra
    // (settingsButtonShow).
    MouseArea {
        anchors.fill: parent
    }
    // Swipe layer for every page (main / TV / video / settings /
    // aircon / smart lighting bridge): a horizontal DragHandler on the root.
    // It only takes the exclusive grab once horizontal dragging
    // starts, which cancels the button MouseArea underneath, so
    // a swipe never fires the start button's onClicked. A plain
    // tap never activates it, so button taps (weather, calendar,
    // sliders, scenes) pass through unchanged. Vertical dragging
    // does not activate it (yAxis disabled), so the lighting scene
    // grid Flickable keeps vertical scrolling; whichever of
    // horizontal swipe / vertical scroll starts first wins.
    // Disabled while a lighting dropdown is open (no swipe, no
    // button taps) and while the popup / image overlay is
    // shown (tap closes it first).
    // Note: the experiment beep button fires onPressed, before
    // a swipe can be known, so swiping from it still beeps.
    DragHandler {
        id: swipeHandler
        target: null
        enabled: !root.hueDrop1 && !root.hueDrop2 && !root.videoDrop
                 && !root.deviceDrop && !root.aiPickOpen
                 && !root.cdpsDrop && !root.cdpsDrag
                 && !root.sliderDrag
                 && root.popupText === "" && root.imagePath === ""
                 && !root.museOn && !root.videoVolDrag
                 && !root.tvVolDrag
        xAxis.enabled: true
        yAxis.enabled: false
        maximumPointCount: 1
        property real startY: 0
        property real lastY: 0
        property real lastDx: 0
        property bool haveStart: false
        property bool tracking: false
        onCentroidChanged: {
            if (!centroid.pressed) return;
            if (!active && !tracking) {
                startY = centroid.position.y;
                haveStart = true;
            }
            lastY = centroid.position.y;
        }
        onTranslationChanged: {
            if (active) {
                lastDx = translation.x;
                lastY = centroid.position.y;
            }
        }
        onGrabChanged: function(transition, point) {
            // Grab stolen (e.g. Flickable scroll) or canceled:
            // this gesture is not a page swipe.
            if (transition === PointerDevice.CancelGrabExclusive
                    || transition === PointerDevice.CancelGrabPassive)
                tracking = false;
        }
        onActiveChanged: {
            if (active) {
                if (!haveStart) startY = centroid.position.y;
                lastY = centroid.position.y;
                lastDx = translation.x;
                tracking = true;
            } else if (tracking) {
                tracking = false;
                haveStart = false;
                // Thresholds in handleSwipe():
                // |dx| >= 60 and |dx| >= |dy| * 0.5.
                root.handleSwipe(lastDx, lastY - startY);
            } else {
                haveStart = false;
            }
        }
    }
    MouseArea {
        z: 20
        visible: cfg.layoutStyle === "flip" && !root.settingsOpen && root.pageIdx === 2
        x: 49; y: 36; width: 118; height: 118
        pressAndHoldInterval: 600
        property bool longPressed: false
        onPressed: longPressed = false
        onPressAndHold: {
            longPressed = true;
            root.aiSelectPoll();
            root.aiPickOpen = true;
        }
        onClicked: {
            // Release after a long press must not start/stop
            // a call; it only opened the picker above.
            if (longPressed) { longPressed = false; return; }
            root.museToggle();
        }
        onCanceled: longPressed = false
    }
    // Calendar (date card): tap opens settings,
    // long press opens the experiment overlay
    // directly (same pressAndHold shape as the
    // weather icon long press above).
    MouseArea {
        z: 20
        visible: cfg.layoutStyle === "flip" && !root.settingsOpen && root.pageIdx === 2
        x: 539; y: 36; width: 132; height: 122
        pressAndHoldInterval: 600
        property bool longPressed: false
        onPressed: longPressed = false
        onPressAndHold: {
            longPressed = true;
            root.expOpenedAt = Date.now();
            root.expOpen = true;
        }
        onClicked: {
            // Release after a long press must not
            // also open settings.
            if (longPressed) { longPressed = false; return; }
            root.volLoad(); root.micLoad();
            root.settingsOpen = true;
        }
        onCanceled: longPressed = false
    }
    Rectangle {
        z: 20
        visible: cfg.settingsButtonShow === true && !root.settingsOpen && root.pageIdx === 2
        anchors.top: parent.top; anchors.right: parent.right
        anchors.margins: 14
        width: 56; height: 56; radius: 14
        color: "#14161a"; opacity: 0.8
        border.color: "#5a6068"; border.width: 1
        Text { anchors.centerIn: parent; text: "\u2699"
               font.pixelSize: 32; color: "white" }
        MouseArea { anchors.fill: parent
                    onClicked: root.settingsOpen = true }
    }

    Row {
        z: 25
        anchors.horizontalCenter: parent.horizontalCenter
        y: 690; spacing: 14
        visible: !root.settingsOpen && !root.tvOpen
                 && !root.expOpen
                 && !(root.controlOpen && root.bottomText !== "")
        Repeater {
            model: 4
            Rectangle {
                width: 12; height: 12; radius: 6
                color: index === root.pageIdx ? "white" : "#5a6068"
            }
        }
    }

    // Device-page bottom message: very bottom, in place
    // of the page dots (same layer band, z 25, above the
    // opaque page containers). Button results show for
    // about 3s; connection errors stay while they last.
    // TV page: the bottom strip holds the volume
    // slider, so only button-press messages show there
    // (over the slider, on a dark backing, for ~3s);
    // a lasting connection error is already shown in
    // red in the TV status line at the top and must
    // not cover the slider permanently.
    Rectangle {
        z: 24
        anchors.horizontalCenter: parent.horizontalCenter
        y: 684; width: 680; height: 34; radius: 10
        color: "#101216"; opacity: 0.92
        visible: root.tvOpen && root.controlText !== ""
                 && !root.settingsOpen
    }
    Text {
        z: 25
        anchors.horizontalCenter: parent.horizontalCenter
        // TV page: below the remote rows (end 682),
        // dots are hidden there anyway.
        y: root.tvOpen ? 686 : 680
        width: 680; height: root.tvOpen ? 30 : 32
        visible: ((root.controlOpen && root.bottomText !== "")
                  || (root.tvOpen && root.controlText !== ""))
                 && !root.settingsOpen
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
        elide: Text.ElideRight
        text: root.bottomText
        font.pixelSize: 24; color: "#cfd4da"
    }

    // Video page (second from left, right of TV). Loader active only while open
    // and after the 2s start delay, so leaving the page unloads
    // VideoLayer and stops playback, and passing through the page
    // never starts a stream.
    Rectangle {
        z: 20
        x: (1 - root.pageIdx) * 720
        width: 720; height: 720
        color: "black"
        Behavior on x { NumberAnimation { duration: 250 } }
        MouseArea { anchors.fill: parent }
        Timer {
            id: videoDelayTimer
            interval: 2000
            repeat: false
            onTriggered: if (root.videoOpen)
                             root.videoPlayReady = true
        }
        Loader {
            id: videoLoader
            anchors.fill: parent
            active: root.videoOpen && root.videoPlayReady
                    && root.videoUrl !== ""
            source: "VideoLayer.qml"
            onLoaded: {
                // url last: the pipeline string is built from
                // codec + maxBitrateKbps + url, so setting url
                // first would start a guessed/uncapped stream
                // and then restart it.
                item.codec = root.videoCodec;
                item.maxBitrateKbps = root.videoMaxBitrate;
                item.aspect = root.videoAspect;
                item.url = root.videoUrl;
            }
        }
        Connections {
            target: root
            onVideoAspectChanged:
                if (videoLoader.item)
                    videoLoader.item.aspect = root.videoAspect
        }
        Text {
            anchors.centerIn: parent
            width: 640
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.WordWrap
            visible: !root.videoUrlKnown || root.videoUrl === ""
            text: !root.videoUrlKnown ? "loading..."
                  : "video not set\n\nSet video.url1..url12\nin settings.json on the device,\nthen reopen this page."
            font.pixelSize: 30; color: "#cfd4da"
        }
        // Tap blocker while the dropdown is open (below it,
        // above the video). Tap closes the dropdown.
        Rectangle {
            z: 90
            anchors.fill: parent
            color: "transparent"
            visible: root.videoDrop
            MouseArea { anchors.fill: parent
                        onClicked: root.videoDrop = false }
        }
        // Clock (top-left) and battery (top-right), flanking
        // the shrunken dropdown. Clock uses hh/mm/ss updated
        // every second; battery from /sysinfo every 30s while
        // this page is open.
        // Text only, no background panel. Tapping the battery
        // text opens settings (same as the calendar tap), so
        // CPU usage in the settings sysinfo can be checked
        // while video is playing.
        Text {
            z: 101
            visible: !root.settingsOpen
            x: 12; y: 16; width: 156; height: 64
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            text: root.hh + ":" + root.mm + ":" + root.ss
            font.pixelSize: 28; color: "white"
            MouseArea { anchors.fill: parent
                        onClicked: root.logToggle() }
        }
        // Log saving indicator under the dropdown.
        Text {
            z: 101
            visible: root.logOn && !root.settingsOpen
                     && !root.videoDrop
            x: 180; y: 84; width: 360; height: 36
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            text: "\u30ed\u30b0\u4fdd\u5b58\u4e2d"
            font.pixelSize: 24; color: "#ffd54f"
        }
        Text {
            z: 101
            visible: !root.settingsOpen
            x: 552; y: 16; width: 156; height: 64
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            text: root.battText
            font.pixelSize: 28; color: "white"
            MouseArea { anchors.fill: parent
                        onClicked: { root.volLoad(); root.micLoad();
                                     root.settingsOpen = true; } }
        }
        // Source dropdown (topmost on this page). Empty urlN
        // entries are omitted server-side. The expanded list
        // fills the screen height: row 56 + spacing 2, at most
        // 10 rows fit under the header (720 - 74 header area),
        // more entries scroll inside the list.
        Item {
            z: 102
            width: 360; height: 64
            x: 180; y: 16
            visible: root.videoItems.length > 0 && !root.settingsOpen
            Rectangle {
                anchors.fill: parent; radius: 14; color: "#23262d"
                opacity: 0.92
                border.color: "#5a6068"; border.width: 1
                Text { anchors.centerIn: parent
                       anchors.horizontalCenterOffset: -20
                       width: 300
                       horizontalAlignment: Text.AlignHCenter
                       elide: Text.ElideMiddle
                       text: (root.videoItems[root.videoIndex] || "-")
                       font.pixelSize: 28; color: "white" }
                Text { anchors.right: parent.right
                       anchors.rightMargin: 12
                       anchors.verticalCenter: parent.verticalCenter
                       text: "\u25bc"
                       font.pixelSize: 24; color: "white" }
                MouseArea { anchors.fill: parent
                            onClicked: root.videoDrop = !root.videoDrop }
            }
            Rectangle {
                visible: root.videoDrop
                y: 58; z: 102; width: 360
                height: Math.min(videoDropCol.height + 12, 632)
                radius: 12; color: "#23262d"
                border.color: "#5a6068"; border.width: 1
                Flickable {
                    anchors.fill: parent
                    anchors.margins: 6
                    clip: true
                    contentWidth: width
                    contentHeight: videoDropCol.height
                    Column {
                        id: videoDropCol
                        spacing: 2
                        Repeater {
                            model: root.videoItems
                            Rectangle {
                                width: 348; height: 56; radius: 10
                                color: index === root.videoIndex
                                       ? "#2e7d4f" : "#23262d"
                                Text { anchors.centerIn: parent
                                       width: 308
                                       horizontalAlignment: Text.AlignHCenter
                                       elide: Text.ElideMiddle
                                       text: modelData
                                       font.pixelSize: 26; color: "white" }
                                MouseArea { anchors.fill: parent
                                            onClicked: root.videoSelect(index) }
                            }
                        }
                    }
                }
            }
        }
        // Volume bar (bottom, above the page dots at y 690).
        // Applied live via /video-volume -> qpvolume element,
        // no stream restart.
        Item {
            z: 70
            x: 60; y: 616; width: 600; height: 56
            // Hidden for MJPEG (http/https): no audio there.
            visible: root.videoItems.length > 0 && !root.videoDrop
                     && !root.settingsOpen
                     && (root.videoCodec === "RTSP"
                         || root.videoCodec === "WebRTC"
                         || root.videoCodec === "WHEP"
                         || root.videoCodec === "HLS"
                         || root.videoCodec === "DASH"
                         || root.videoCodec === "SRT"
                         || root.videoCodec === "RTMP"
                         || (root.videoCodec === ""
                             && (root.videoUrl.indexOf("rtsp://") === 0
                                 || root.videoUrl.indexOf("srt://") === 0
                                 || root.videoUrl.indexOf("rtmp://") === 0
                                 || root.videoUrl.indexOf("rtmps://") === 0
                                 || root.videoUrl.toLowerCase()
                                        .split("?")[0].slice(-5)
                                    === ".m3u8"
                                 || root.videoUrl.toLowerCase()
                                        .split("?")[0].slice(-4)
                                    === ".mpd"
                                 || root.videoUrl.indexOf("/janus/ws") >= 0)))
            Rectangle {
                anchors.fill: parent; radius: 14; color: "#23262d"
                opacity: 0.92
                border.color: "#5a6068"; border.width: 1
            }
            Text {
                x: 16; anchors.verticalCenter: parent.verticalCenter
                text: "VOL"; font.pixelSize: 24; color: "#cfd4da"
            }
            Rectangle {
                id: videoVolTrack
                x: 84; width: 400; height: 14; radius: 7
                anchors.verticalCenter: parent.verticalCenter
                color: "#3a3f47"
                Rectangle {
                    width: parent.width * root.videoVol
                    height: parent.height; radius: 7
                    color: "#4caf7d"
                }
                Rectangle {
                    width: 30; height: 30; radius: 15
                    x: parent.width * root.videoVol - 15
                    anchors.verticalCenter: parent.verticalCenter
                    color: "white"
                }
            }
            Text {
                x: 500; width: 84
                anchors.verticalCenter: parent.verticalCenter
                horizontalAlignment: Text.AlignRight
                text: Math.round(root.videoVol * 100) + "%"
                font.pixelSize: 26; color: "white"
            }
            MouseArea {
                anchors.fill: parent
                preventStealing: true
                function setVol(mx) {
                    var v = (mx - 84) / 400;
                    root.videoVol = Math.max(0, Math.min(1, v));
                    root.videoVolSend(false);
                }
                onPressed: { root.videoVolDrag = true; setVol(mouse.x); }
                onPositionChanged: if (pressed) setVol(mouse.x)
                onReleased: {
                    root.videoVolDrag = false;
                    root.videoVolSend(true, true);
                }
                onCanceled: {
                    root.videoVolDrag = false;
                    root.videoVolSend(true, true);
                }
            }
        }
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.bottom: parent.bottom; anchors.bottomMargin: 116
            width: 640
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.WordWrap
            visible: videoLoader.item !== null
                     && (videoLoader.item.errorString !== ""
                         || videoLoader.item.statusText !== "")
            text: videoLoader.item === null ? ""
                  : videoLoader.item.errorString !== ""
                    ? "video error: "
                      + videoLoader.item.errorString
                    : videoLoader.item.statusText
            font.pixelSize: 26; color: "#ff8080"
        }
    }

    // TV page (leftmost page): recorder status
    // at the very top, TV stream video below
    // it (662x372, 16:9, centered, clipped to its
    // box), recorder remote rows from program info
    // through the color buttons below with the
    // device-page layout kept (620 wide, 4
    // spacing; buttons 50 high here so the 5 rows
    // fill down to 682). Page dots are hidden on
    // this page only; the strip below the remote
    // (y 684-716) holds the volume slider, and
    // button messages show over it for ~3s.
    Rectangle {
        z: 20
        x: (0 - root.pageIdx) * 720
        width: 720; height: 720
        color: "black"
        Behavior on x { NumberAnimation { duration: 250 } }
        MouseArea { anchors.fill: parent }
        Timer {
            id: tvDelayTimer
            interval: 2000
            repeat: false
            onTriggered: if (root.tvOpen)
                             root.tvPlayReady = true
        }
        // recorder connect retry while the TV page is
        // shown with an error. Entering this page
        // right after leaving the recorder device
        // screen can hit the recorder still
        // releasing the previous session (no
        // prompt), and a failed connect then waits
        // 45s before the next attempt is allowed;
        // without a retry the page stayed
        // disconnected. The device page recovers
        // via its update button / reselection, this
        // page has neither. Attempts stay throttled
        // by that 45s guard in appliances.py.
        Timer {
            interval: 5000
            repeat: true
            running: root.tvOpen
                     && root.tvErrorText !== ""
            onTriggered: root.aquosSession(true, true)
        }
        // Status at the very top (power state, or
        // the connection error while retrying),
        // video below it.
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            y: 4; width: 680; height: 32
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            elide: Text.ElideRight
            text: root.tvStateText !== ""
                  ? root.tvStateText
                  : "\u63a5\u7d9a\u4e2d..."
            font.pixelSize: 26
            color: root.tvErrorText !== ""
                   ? "#ff8080" : "#35d05a"
        }
        // Clipped box: the picture can never spill
        // over the status line or the remote rows,
        // whatever size VideoLayer asks for.
        Rectangle {
            x: 29; y: 40; width: 662; height: 372
            color: "black"; clip: true
            Loader {
                id: tvLoader
                anchors.fill: parent
                active: root.tvOpen && root.tvPlayReady
                        && root.tvUrl !== ""
                source: "VideoLayer.qml"
                onLoaded: {
                    item.codec = root.tvCodec;
                    item.maxBitrateKbps = root.tvMaxBitrate;
                    item.aspect = root.tvAspect;
                    item.url = root.tvUrl;
                }
            }
        }
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            y: 40; width: 640; height: 372
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            wrapMode: Text.WordWrap
            visible: root.tvIndex < 0 || root.tvUrl === ""
                     || (tvLoader.item !== null
                         && tvLoader.item.errorString !== "")
            text: root.tvIndex < 0
                  ? "TV stream not set\n\nSet video.tv-channel in settings.json\nto a video url entry,\nthen reopen this page."
                  : (tvLoader.item !== null
                     && tvLoader.item.errorString !== ""
                     ? "video error: "
                       + tvLoader.item.errorString
                     : "loading...")
            font.pixelSize: 28; color: "#cfd4da"
        }
        Flow {
            x: 50; y: 416; width: 620; spacing: 4
            Repeater {
                model: root.tvActions
                Rectangle {
                    width: modelData.w ? modelData.w : 204
                    height: 50
                    radius: 10
                    color: modelData.color
                           ? modelData.color : cfg.panelColor
                    Text { anchors.centerIn: parent
                           text: modelData.label
                           font.pixelSize: modelData.fs
                                           ? modelData.fs : 23
                           color: modelData.fg
                                  ? modelData.fg : "white"
                           width: parent.width - 12
                           elide: Text.ElideRight
                           horizontalAlignment:
                               Text.AlignHCenter }
                    MouseArea { anchors.fill: parent
                                onClicked: root.controlSend(
                                    "aquos", modelData.action) }
                }
            }
        }
        // Volume slider in the empty strip at the very
        // bottom (remote ends at 682, dots hidden on
        // this page). Same look as the video-page VOL
        // bar, slimmer to fit the strip. Applies live
        // to the TV stream; release records it as the
        // channel volume (shared with the video page).
        Item {
            x: 50; y: 684; width: 620; height: 32
            visible: root.tvIndex >= 0
            Rectangle {
                anchors.fill: parent; radius: 12
                color: "#23262d"; opacity: 0.92
                border.color: "#5a6068"; border.width: 1
            }
            Text {
                x: 14; anchors.verticalCenter: parent.verticalCenter
                text: "VOL"; font.pixelSize: 22; color: "#cfd4da"
            }
            Rectangle {
                x: 76; width: 420; height: 12; radius: 6
                anchors.verticalCenter: parent.verticalCenter
                color: "#3a3f47"
                Rectangle {
                    width: parent.width * root.tvVol
                    height: parent.height; radius: 6
                    color: "#4caf7d"
                }
                Rectangle {
                    width: 26; height: 26; radius: 13
                    x: parent.width * root.tvVol - 13
                    anchors.verticalCenter: parent.verticalCenter
                    color: "white"
                }
            }
            Text {
                x: 508; width: 98
                anchors.verticalCenter: parent.verticalCenter
                horizontalAlignment: Text.AlignRight
                text: Math.round(root.tvVol * 100) + "%"
                font.pixelSize: 24; color: "white"
            }
            MouseArea {
                anchors.fill: parent
                preventStealing: true
                function setVol(mx) {
                    var v = (mx - 76) / 420;
                    root.tvVol = Math.max(0, Math.min(1, v));
                    root.tvVolSend(false, false);
                }
                onPressed: { root.tvVolDrag = true; setVol(mouse.x); }
                onPositionChanged: if (pressed) setVol(mouse.x)
                onReleased: {
                    root.tvVolDrag = false;
                    root.tvVolSend(true, true);
                }
                onCanceled: {
                    root.tvVolDrag = false;
                    root.tvVolSend(true, true);
                }
            }
        }
    }

    // Experiment overlay: not a swipe page. Opened by
    // long-pressing the calendar or the settings
    // screen; closed by its close button only (swipes
    // do nothing here). Above settings (30), below
    // dropdowns (40) / popup (50) / image (60).
    Rectangle {
        z: 35
        visible: root.expOpen
        anchors.fill: parent
        color: "#101216"
        // Tap swallower only; swipes via root DragHandler.
        MouseArea {
            anchors.fill: parent
        }
        Text { anchors.horizontalCenter: parent.horizontalCenter; y: 40
               text: "\u5b9f\u9a13\u753b\u9762"; font.pixelSize: 40; color: "white" }
        // Beep test: square button at the top right with
        // a speaker mark drawn on Canvas (the device
        // font has no speaker glyph). Fires onPressed.
        Rectangle {
            id: expBtn
            anchors.right: parent.right; anchors.rightMargin: 24
            anchors.top: parent.top; anchors.topMargin: 24
            width: 84; height: 84; radius: 18
            color: expMouse.pressed ? "#2e7d4f" : "#23262d"
            border.color: "#5a6068"; border.width: 2
            Canvas {
                anchors.fill: parent
                onPaint: {
                    var ctx = getContext("2d");
                    ctx.clearRect(0, 0, width, height);
                    ctx.fillStyle = "white";
                    ctx.beginPath();
                    ctx.moveTo(16, 33);
                    ctx.lineTo(28, 33);
                    ctx.lineTo(46, 19);
                    ctx.lineTo(46, 65);
                    ctx.lineTo(28, 51);
                    ctx.lineTo(16, 51);
                    ctx.closePath();
                    ctx.fill();
                    ctx.strokeStyle = "white";
                    ctx.lineWidth = 5;
                    ctx.lineCap = "round";
                    ctx.beginPath();
                    ctx.arc(50, 42, 11, -0.9, 0.9);
                    ctx.stroke();
                    ctx.beginPath();
                    ctx.arc(50, 42, 20, -0.9, 0.9);
                    ctx.stroke();
                }
            }
            MouseArea {
                id: expMouse
                anchors.fill: parent
                onPressed: {
                    var xhr = new XMLHttpRequest();
                    xhr.open("GET", "http://127.0.0.1:8765/beep");
                    xhr.send();
                }
            }
        }
        Timer {
            interval: 1000; repeat: true
            running: root.expOpen
            triggeredOnStart: true
            onTriggered: {
                var xhr = new XMLHttpRequest();
                xhr.onreadystatechange = function() {
                    if (xhr.readyState === XMLHttpRequest.DONE)
                        root.aiStatus = xhr.responseText;
                };
                xhr.open("GET", "http://127.0.0.1:8765/ai-status");
                xhr.send();
                root.aiSelectPoll();
                var xhr2 = new XMLHttpRequest();
                xhr2.onreadystatechange = function() {
                    if (xhr2.readyState === XMLHttpRequest.DONE)
                        root.museResident =
                            (xhr2.responseText === "on");
                };
                xhr2.open("GET",
                    "http://127.0.0.1:8765/muse-reside");
                xhr2.send();
                var xhr3 = new XMLHttpRequest();
                xhr3.onreadystatechange = function() {
                    if (xhr3.readyState === XMLHttpRequest.DONE)
                        root.museDeviceFree =
                            (xhr3.responseText === "on");
                };
                xhr3.open("GET", "http://127.0.0.1:8765"
                          + "/muse-device-control");
                xhr3.send();
            }
        }
        // All buttons below share one width (460).
        Column {
            anchors.centerIn: parent; spacing: 24
            // Muse resident toggle: residing (green)
            // means the musegadget daemon + wake-word
            // listener are running; pressing then evicts
            // Muse (stops both), pressing while not
            // residing starts them again.
            Rectangle {
                anchors.horizontalCenter: parent.horizontalCenter
                width: 460; height: 90; radius: 24
                color: root.museResident ? "#2e7d4f" : "#23262d"
                border.color: root.museResident ? "white" : "#5a6068"
                border.width: 2
                Text { anchors.centerIn: parent
                       text: root.museResident
                             ? "Muse\u3092\u8ffd\u3044\u51fa\u3059"
                             : "Muse\u3092\u4f4f\u307e\u305b\u308b"
                       font.pixelSize: 36; color: "white" }
                MouseArea {
                    anchors.fill: parent
                    onClicked: {
                        var xhr = new XMLHttpRequest();
                        xhr.onreadystatechange = function() {
                            if (xhr.readyState
                                    === XMLHttpRequest.DONE)
                                root.museResident =
                                    (xhr.responseText === "on");
                        };
                        xhr.open("GET", "http://127.0.0.1:8765"
                                 + "/muse-reside?toggle=1");
                        xhr.send();
                    }
                }
            }
            // Muse device-control free toggle: green
            // means Muse may operate the appliances
            // freely; gray means restricted. State is
            // kept in muse-device-control.txt on the
            // device, which Muse checks before
            // operating devices. The user's own button
            // taps are not affected either way.
            Rectangle {
                anchors.horizontalCenter: parent.horizontalCenter
                width: 460; height: 90; radius: 24
                color: root.museDeviceFree ? "#2e7d4f" : "#23262d"
                border.color: root.museDeviceFree ? "white" : "#5a6068"
                border.width: 2
                Text { anchors.centerIn: parent
                       text: "Muse\u6a5f\u5668\u64cd\u4f5c\u81ea\u5728"
                       font.pixelSize: 36; color: "white" }
                MouseArea {
                    anchors.fill: parent
                    onClicked: {
                        var xhr = new XMLHttpRequest();
                        xhr.onreadystatechange = function() {
                            if (xhr.readyState
                                    === XMLHttpRequest.DONE)
                                root.museDeviceFree =
                                    (xhr.responseText === "on");
                        };
                        xhr.open("GET", "http://127.0.0.1:8765"
                                 + "/muse-device-control?toggle=1");
                        xhr.send();
                    }
                }
            }
            // Close button: the only way back to main.
            Rectangle {
                anchors.horizontalCenter: parent.horizontalCenter
                width: 460; height: 90; radius: 24
                color: expCloseMouse.pressed ? "#2e7d4f" : "#23262d"
                border.color: "#5a6068"; border.width: 2
                Text { anchors.centerIn: parent
                       text: "\u9589\u3058\u308b"
                       font.pixelSize: 36; color: "white" }
                MouseArea {
                    id: expCloseMouse
                    anchors.fill: parent
                    onClicked: root.expOpen = false
                }
            }
        }
        Text { anchors.horizontalCenter: parent.horizontalCenter; y: 640
               text: root.aiStatus.indexOf("error") === 0
                     ? root.aiStatus : ""
               font.pixelSize: 24; color: "#9aa3ad" }
    }
    Rectangle {
        z: 30
        visible: root.settingsOpen
        anchors.fill: parent; color: "#101216"; opacity: 0.97
        // Long-press anywhere on the settings screen
        // opens the experiment overlay. Timed by
        // settingsHoldTimer (see settingsHoldStart):
        // onPressAndHold alone did not fire on the
        // real panel. The sliders/buttons/title above
        // this area start the same timer on press, so
        // the hold works wherever the finger lands;
        // expSuppressClick stops the release click of
        // a hold that started on a button/slider.
        Timer {
            id: settingsHoldTimer
            interval: 600; repeat: false
            onTriggered: {
                if (!root.settingsOpen) return;
                root.settingsOpen = false;
                root.expOpenedAt = Date.now();
                root.expOpen = true;
                root.expSuppressClick = true;
            }
        }
        MouseArea {
            anchors.fill: parent
            property real pressX: 0
            property real pressY: 0
            onPressed: {
                pressX = mouse.x; pressY = mouse.y;
                root.settingsHoldStart();
            }
            onPositionChanged: {
                // A deliberate drag (swipe) is not a
                // hold; small drift still counts.
                if (pressed
                        && (Math.abs(mouse.x - pressX) > 90
                            || Math.abs(mouse.y - pressY) > 90))
                    root.settingsHoldEnd();
            }
            onReleased: root.settingsHoldEnd()
            // onCanceled: keep the timer running (grab
            // stolen by the swipe handler on drift).
        }
        Text {
            anchors.left: parent.left; anchors.leftMargin: 16
            anchors.verticalCenter: parent.verticalCenter
            text: root.sysText; color: "#9aa0a8"; font.pixelSize: 20
            lineHeight: 1.4
        }
        Text {
            anchors.right: parent.right; anchors.rightMargin: 16
            anchors.verticalCenter: parent.verticalCenter
            text: root.daemonText; color: "#9aa0a8"; font.pixelSize: 20
            lineHeight: 1.4
        }
        Column {
            anchors.centerIn: parent; spacing: 28
            Rectangle {
                anchors.horizontalCenter: parent.horizontalCenter
                width: 420; height: 64; color: "transparent"
                Text { anchors.centerIn: parent
                       text: "設定"; font.pixelSize: 48
                       font.bold: true; color: "white" }
                MouseArea {
                    anchors.fill: parent
                    onPressed: root.settingsHoldStart()
                    onReleased: root.settingsHoldEnd()
                }
            }
            Column {
                spacing: 8
                Text { text: "\u30a2\u30e9\u30fc\u30e0\u97f3\u91cf " + Math.round(root.alarmVol * 100) + "%"; font.pixelSize: 28; color: "white" }
                Rectangle {
                    width: 420; height: 36; radius: 18; color: "#2a2e35"
                    Rectangle { width: parent.width * root.alarmVol; height: parent.height; radius: 18; color: "#2e7d4f" }
                    MouseArea { anchors.fill: parent; onPressed: root.settingsHoldStart(); onReleased: root.settingsHoldEnd(); onClicked: { if (root.expSuppressClick) { root.expSuppressClick = false; return; } root.alarmVol = Math.round(mouse.x / width * 10) / 10; root.volSet("alarm_clock", root.alarmVol); } }
                }
                Text { text: "\u901a\u77e5\u97f3\u91cf " + Math.round(root.overVol * 100) + "%"; font.pixelSize: 28; color: "white" }
                Rectangle {
                    width: 420; height: 36; radius: 18; color: "#2a2e35"
                    Rectangle { width: parent.width * root.overVol; height: parent.height; radius: 18; color: "#2e7d4f" }
                    MouseArea { anchors.fill: parent; onPressed: root.settingsHoldStart(); onReleased: root.settingsHoldEnd(); onClicked: { if (root.expSuppressClick) { root.expSuppressClick = false; return; } root.overVol = Math.round(mouse.x / width * 10) / 10; root.volSet("over_limit", root.overVol); } }
                }
                Text { text: "\u30de\u30a4\u30af\u97f3\u91cf " + Math.round(root.micVol * 100) + "%"; font.pixelSize: 28; color: "white" }
                Rectangle {
                    width: 420; height: 36; radius: 18; color: "#2a2e35"
                    Rectangle { width: parent.width * root.micVol / 3; height: parent.height; radius: 18; color: "#2e7d4f" }
                    MouseArea { anchors.fill: parent; onPressed: root.settingsHoldStart(); onReleased: root.settingsHoldEnd(); onClicked: { if (root.expSuppressClick) { root.expSuppressClick = false; return; } root.micVol = Math.max(0.5, Math.round(mouse.x / width * 30) / 10); var xhr = new XMLHttpRequest(); xhr.open("GET", "http://127.0.0.1:8765/micgain?v=" + root.micVol.toFixed(1)); xhr.send(); } }
                }
            }
            Rectangle {
                width: 420; height: 84; radius: 16; color: "#7a4a1e"
                Text { anchors.centerIn: parent; text: "\u30a2\u30e9\u30fc\u30e0\u3092\u6b62\u3081\u308b"; font.pixelSize: 32; color: "white" }
                MouseArea { anchors.fill: parent; onPressed: root.settingsHoldStart(); onReleased: root.settingsHoldEnd(); onClicked: { if (root.expSuppressClick) { root.expSuppressClick = false; return; } var xhr = new XMLHttpRequest(); xhr.open("GET", "http://127.0.0.1:8765/alarm-stop"); xhr.send(); root.settingsOpen = false; } }
            }
            Rectangle {
                width: 420; height: 84; radius: 16; color: cfg.panelColor
                Text { anchors.centerIn: parent; text: "純正画面に戻る"
                       font.pixelSize: 32; color: "white" }
                MouseArea { anchors.fill: parent
                            onPressed: root.settingsHoldStart()
                            onReleased: root.settingsHoldEnd()
                            onClicked: {
                                if (root.expSuppressClick) {
                                    root.expSuppressClick = false;
                                    return;
                                }
                                Qt.exit(42);
                            } }
            }
            Rectangle {
                width: 420; height: 84; radius: 16; color: cfg.panelColor
                Text { anchors.centerIn: parent; text: "閉じる"
                       font.pixelSize: 32; color: "white" }
                MouseArea { anchors.fill: parent
                            onPressed: root.settingsHoldStart()
                            onReleased: root.settingsHoldEnd()
                            onClicked: {
                                if (root.expSuppressClick) {
                                    root.expSuppressClick = false;
                                    return;
                                }
                                root.settingsOpen = false;
                            } }
            }
        }
    }

    // Device page (right side): one page, title dropdown
    // selects the device. Aircon and smart lighting bridge keep their
    // existing layouts below the dropdown; other devices
    // use the generic button grid further down.
    // Page/button layer (20): below dropdowns (40),
    // message popup (50) and image (60).
    Rectangle {
        z: 20
        x: (3 - root.pageIdx) * 720
        width: 720; height: 720; color: "#101216"; opacity: 0.97
        visible: root.deviceSel === "aircon"
        Behavior on x { NumberAnimation { duration: 250 } }
        // Background: swallow taps (no fall-through to popup /
        // weather / date) and handle swipe-right to go back.
        // Tap swallower only; swipes via root DragHandler.
        MouseArea {
            anchors.fill: parent
        }
        Column {
            anchors.horizontalCenter: parent.horizontalCenter
            width: 620
            y: 96; spacing: 10
            // State over two lines; button messages
            // (short English) go to the bottom strip.
            // Fixed 620 width (same as the other device
            // pages) so every row below centers on the
            // same axis; a wider state text would
            // widen the column and shift the unanchored
            // temperature / timer rows to the left.
            Text { anchors.horizontalCenter: parent.horizontalCenter
                   width: 620; height: 72
                   horizontalAlignment: Text.AlignHCenter
                   verticalAlignment: Text.AlignVCenter
                   lineHeight: 1.15
                   text: root.airconStateText
                   font.pixelSize: 26
                   color: "#35d05a" }
            Row {
                anchors.horizontalCenter: parent.horizontalCenter; spacing: 10
                Rectangle {
                    width: 140; height: 64; radius: 16
                    color: root.airconSelColor(root.airconLoaded && root.airconMode === "Cool")
                    border.width: root.airconSelBorder(root.airconLoaded && root.airconMode === "Cool")
                    border.color: "white"
                    Text { anchors.centerIn: parent; text: "\u51b7\u623f"
                           font.pixelSize: 28; color: "white" }
                    MouseArea { anchors.fill: parent
                                onClicked: root.controlSend("aircon", "cool") }
                }
                Rectangle {
                    width: 140; height: 64; radius: 16
                    color: root.airconSelColor(root.airconLoaded && root.airconMode === "Heat")
                    border.width: root.airconSelBorder(root.airconLoaded && root.airconMode === "Heat")
                    border.color: "white"
                    Text { anchors.centerIn: parent; text: "\u6696\u623f"
                           font.pixelSize: 28; color: "white" }
                    MouseArea { anchors.fill: parent
                                onClicked: root.controlSend("aircon", "heat") }
                }
                Rectangle {
                    width: 140; height: 64; radius: 16
                    color: root.airconSelColor(root.airconLoaded && root.airconMode === "Dry")
                    border.width: root.airconSelBorder(root.airconLoaded && root.airconMode === "Dry")
                    border.color: "white"
                    Text { anchors.centerIn: parent; text: "\u9664\u6e7f"
                           font.pixelSize: 28; color: "white" }
                    MouseArea { anchors.fill: parent
                                onClicked: root.controlSend("aircon", "dry") }
                }
                Rectangle {
                    width: 140; height: 64; radius: 16
                    color: root.airconSelColor(root.airconLoaded && root.airconMode === "Fan")
                    border.width: root.airconSelBorder(root.airconLoaded && root.airconMode === "Fan")
                    border.color: "white"
                    Text { anchors.centerIn: parent; text: "\u9001\u98a8"
                           font.pixelSize: 28; color: "white" }
                    MouseArea { anchors.fill: parent
                                onClicked: root.controlSend("aircon", "fan_mode") }
                }
            }
            Row {
                anchors.horizontalCenter: parent.horizontalCenter; spacing: 10
                Rectangle {
                    width: 190; height: 64; radius: 16
                    color: root.airconSelColor(root.airconLoaded && root.airconSave)
                    border.width: root.airconSelBorder(root.airconLoaded && root.airconSave)
                    border.color: "white"
                    Text { anchors.centerIn: parent; text: "\u30bb\u30fc\u30d6"
                           font.pixelSize: 28; color: "white" }
                    MouseArea { anchors.fill: parent
                                onClicked: root.controlSend("aircon", "save_toggle") }
                }
                Rectangle {
                    width: 190; height: 64; radius: 16
                    color: root.airconSelColor(
                        root.airconLoaded && root.airconClean)
                    border.width: root.airconSelBorder(
                        root.airconLoaded && root.airconClean)
                    border.color: "white"
                    Text { anchors.centerIn: parent
                           text: "\u5185\u90e8\u30af\u30ea\u30fc\u30f3"
                           font.pixelSize: 26; color: "white" }
                    MouseArea { anchors.fill: parent
                                onClicked: root.controlSend("aircon", "clean_toggle") }
                }
                Rectangle {
                    width: 190; height: 64; radius: 16; color: cfg.panelColor
                    Text { anchors.centerIn: parent; text: "\u98a8\u5411"
                           font.pixelSize: 28; color: "white" }
                    MouseArea { anchors.fill: parent
                                onClicked: root.controlSend("aircon", "swing") }
                }
            }
            Row {
                anchors.horizontalCenter: parent.horizontalCenter
                spacing: 10
                Column {
                    spacing: 10
                Row {
                    spacing: 10
                    Text { width: 110; height: 64
                           verticalAlignment: Text.AlignVCenter
                           text: "\u6e29\u5ea6"; font.pixelSize: 28; color: "white" }
                    Rectangle {
                        width: 72; height: 64; radius: 16; color: cfg.panelColor
                        Text { anchors.centerIn: parent; text: "-"
                               font.pixelSize: 32; color: "white" }
                        MouseArea { anchors.fill: parent
                                    onClicked: root.pendTemp = Math.max(16, root.pendTemp - 1) }
                    }
                    Text { width: 110; height: 64
                           horizontalAlignment: Text.AlignHCenter
                           verticalAlignment: Text.AlignVCenter
                           text: root.pendTemp + "\u00b0C"
                           font.pixelSize: 30; color: "white" }
                    Rectangle {
                        width: 72; height: 64; radius: 16; color: cfg.panelColor
                        Text { anchors.centerIn: parent; text: "+"
                               font.pixelSize: 32; color: "white" }
                        MouseArea { anchors.fill: parent
                                    onClicked: root.pendTemp = Math.min(31, root.pendTemp + 1) }
                    }
                }
                Row {
                    spacing: 10
                    Text { width: 110; height: 64
                           verticalAlignment: Text.AlignVCenter
                           text: "\u98a8\u91cf"; font.pixelSize: 28; color: "white" }
                    Rectangle {
                        width: 72; height: 64; radius: 16; color: cfg.panelColor
                        Text { anchors.centerIn: parent; text: "-"
                               font.pixelSize: 32; color: "white" }
                        MouseArea { anchors.fill: parent
                                    onClicked: root.pendFan = Math.max(root.fanLo(), root.pendFan - 1) }
                    }
                    Text { width: 110; height: 64
                           horizontalAlignment: Text.AlignHCenter
                           verticalAlignment: Text.AlignVCenter
                           text: ["\u81ea\u52d5","1","2","3","4","5"][root.pendFan]
                           font.pixelSize: 30; color: "white" }
                    Rectangle {
                        width: 72; height: 64; radius: 16; color: cfg.panelColor
                        Text { anchors.centerIn: parent; text: "+"
                               font.pixelSize: 32; color: "white" }
                        MouseArea { anchors.fill: parent
                                    onClicked: root.pendFan = Math.min(root.fanHi(), root.pendFan + 1) }
                    }
                }
                }
                Rectangle {
                    width: 186; height: 138; radius: 16; color: "#2e7d4f"
                    Text { anchors.centerIn: parent; text: "\u9001\u4fe1"
                           font.pixelSize: 30; color: "white" }
                    MouseArea { anchors.fill: parent
                                onClicked: root.controlSend("aircon",
                                    "apply_" + root.pendTemp + "_" + root.pendFan) }
                }
            }
            Row {
                anchors.horizontalCenter: parent.horizontalCenter
                spacing: 10
                Text { width: 110; height: 64
                       verticalAlignment: Text.AlignVCenter
                       text: "\u30bf\u30a4\u30de\u30fc"
                       font.pixelSize: 28; color: "white" }
                Rectangle {
                    width: 72; height: 64; radius: 16; color: cfg.panelColor
                    Text { anchors.centerIn: parent; text: "-"
                           font.pixelSize: 32; color: "white" }
                    MouseArea { anchors.fill: parent
                                onClicked: root.timerHours =
                                    Math.max(0, root.timerHours - 0.5) }
                }
                Text { width: 110; height: 64
                       horizontalAlignment: Text.AlignHCenter
                       verticalAlignment: Text.AlignVCenter
                       text: root.timerHours + "h"
                       font.pixelSize: 30; color: "white" }
                Rectangle {
                    width: 72; height: 64; radius: 16; color: cfg.panelColor
                    Text { anchors.centerIn: parent; text: "+"
                           font.pixelSize: 32; color: "white" }
                    MouseArea { anchors.fill: parent
                                onClicked: root.timerHours =
                                    Math.min(12, root.timerHours + 0.5) }
                }
                Rectangle {
                    width: 88; height: 64; radius: 16
                    color: root.airconSelColor(root.airconLoaded
                        && root.airconTimerKind === "off")
                    border.width: root.airconSelBorder(root.airconLoaded
                        && root.airconTimerKind === "off")
                    border.color: "white"
                    Text { anchors.centerIn: parent; text: "\u5207"
                           font.pixelSize: 28; color: "white" }
                    MouseArea { anchors.fill: parent
                                onClicked: root.controlSend("aircon",
                                    root.timerHours === 0 ? "timer_clear"
                                    : "timer_off_" + Math.round(root.timerHours * 60)) }
                }
                Rectangle {
                    width: 88; height: 64; radius: 16
                    color: root.airconSelColor(root.airconLoaded
                        && root.airconTimerKind === "on")
                    border.width: root.airconSelBorder(root.airconLoaded
                        && root.airconTimerKind === "on")
                    border.color: "white"
                    Text { anchors.centerIn: parent; text: "\u5165"
                           font.pixelSize: 28; color: "white" }
                    MouseArea { anchors.fill: parent
                                onClicked: root.controlSend("aircon",
                                    root.timerHours === 0 ? "timer_clear"
                                    : "timer_on_" + Math.round(root.timerHours * 60)) }
                }
            }
        }
    }

    Rectangle {
        z: 20
        x: (3 - root.pageIdx) * 720
        width: 720; height: 720; color: "#101216"; opacity: 0.97
        visible: root.deviceSel === "hue"
        Behavior on x { NumberAnimation { duration: 250 } }
        // Tap swallower only; swipes via root DragHandler.
        MouseArea {
            anchors.fill: parent
            enabled: !root.hueDrop1 && !root.hueDrop2
        }
        Column {
            anchors.horizontalCenter: parent.horizontalCenter
            y: 96; spacing: 10
            // Spacer: Pairing is at the top left of the device
            // dropdown (top row); keep the layout below.
            Item { width: 620; height: 52 }
            Item { width: 560; height: 64 }

            Item { width: 560; height: 64 }

            // Scene buttons of the selected group. The
            // height leaves room for the all-lights-off
            // button below the off button.
            Flickable {
                width: 620; height: 190
                anchors.horizontalCenter: parent.horizontalCenter
                contentWidth: width
                contentHeight: sceneFlow.height
                clip: true
                interactive: !root.hueDrop1 && !root.hueDrop2
                Flow {
                    id: sceneFlow
                    width: 620; spacing: 12
                    Repeater {
                        model: root.hueCurrent() ? root.hueCurrent().scenes : []
                        Rectangle {
                            width: 196; height: 68; radius: 16
                            color: cfg.panelColor
                            Text { anchors.centerIn: parent; text: modelData.name
                                   font.pixelSize: 24; color: "white"
                                   elide: Text.ElideRight; width: 180
                                   horizontalAlignment: Text.AlignHCenter }
                            MouseArea { anchors.fill: parent
                                        enabled: !root.hueDrop1 && !root.hueDrop2
                                        onClicked: root.hueSend("scene", modelData.id) }
                        }
                    }
                }
            }
            // Off: full-width button for the selected group
            Rectangle {
                anchors.horizontalCenter: parent.horizontalCenter
                width: 620; height: 68; radius: 16; color: "#6e3436"
                Text { anchors.centerIn: parent; text: "\u30aa\u30d5"
                       font.pixelSize: 28; color: "white" }
                MouseArea { anchors.fill: parent
                            enabled: !root.hueDrop1 && !root.hueDrop2
                            onClicked: root.hueSend("off", "") }
            }
            // All lights off: group 0, below the off button.
            Rectangle {
                anchors.horizontalCenter: parent.horizontalCenter
                width: 620; height: 68; radius: 16; color: "#6e3436"
                Text { anchors.centerIn: parent
                       text: "\u5168\u7167\u660e\u30aa\u30d5"
                       font.pixelSize: 28; color: "white" }
                MouseArea { anchors.fill: parent
                            enabled: !root.hueDrop1 && !root.hueDrop2
                            onClicked: root.hueAllOff() }
            }
        }
        // Tap blocker while a dropdown is open: below the dropdowns
        // (z 101/102), above buttons (Column). Tap closes dropdowns.
        Rectangle {
            z: 90
            anchors.fill: parent
            color: "transparent"
            visible: root.hueDrop1 || root.hueDrop2
            MouseArea { anchors.fill: parent
                        onClicked: { root.hueDrop1 = false;
                                     root.hueDrop2 = false; } }
        }
        // Dropdown 1: category
        Item {
            z: 102
            width: 560; height: 64
            x: 80; y: 158
            Rectangle {
                anchors.fill: parent; radius: 14; color: cfg.panelColor
                border.color: "#5a6068"; border.width: 1
                Text { anchors.centerIn: parent
                       anchors.horizontalCenterOffset: -20
                       width: 500
                       horizontalAlignment: Text.AlignHCenter
                       elide: Text.ElideRight
                       text: root.hueCats()[root.hueCat]
                       font.pixelSize: 28; color: "white" }
                Text { anchors.right: parent.right
                       anchors.rightMargin: 12
                       anchors.verticalCenter: parent.verticalCenter
                       text: "\u25bc"
                       font.pixelSize: 24; color: "white" }
                MouseArea { anchors.fill: parent
                            onClicked: { root.hueDrop1 = !root.hueDrop1;
                                         root.hueDrop2 = false; } }
            }
            Rectangle {
                visible: root.hueDrop1
                y: 58; z: 102; width: 560
                height: drop1Col.height + 12
                radius: 12; color: "#23262d"
                border.color: "#5a6068"; border.width: 1
            Column {
                id: drop1Col
                y: 8; spacing: 2
                Repeater {
                    model: root.hueCats()
                    Rectangle {
                        width: 560; height: 56; radius: 10
                        color: index === root.hueCat ? "#2e7d4f" : "#23262d"
                        Text { anchors.centerIn: parent; text: modelData
                               font.pixelSize: 26; color: "white" }
                        MouseArea { anchors.fill: parent
                                    onClicked: { root.hueCat = index;
                                                 root.hueGroup = 0;
                                                 root.hueDrop1 = false; } }
                    }
                }
            }
            }
        }
        // Dropdown 2: group in the selected category
        Item {
            z: 101
            width: 560; height: 64
            x: 80; y: 232
            Rectangle {
                anchors.fill: parent; radius: 14; color: cfg.panelColor
                border.color: "#5a6068"; border.width: 1
                Text { anchors.centerIn: parent
                       anchors.horizontalCenterOffset: -20
                       width: 500
                       horizontalAlignment: Text.AlignHCenter
                       elide: Text.ElideRight
                       text: (root.hueCurrent()
                              ? (root.hueCurrent().name !== ""
                                 ? root.hueCurrent().name
                                 : root.hueCats()[2])
                              : "-")
                       font.pixelSize: 28; color: "white" }
                Text { anchors.right: parent.right
                       anchors.rightMargin: 12
                       anchors.verticalCenter: parent.verticalCenter
                       text: "\u25bc"
                       font.pixelSize: 24; color: "white" }
                MouseArea { anchors.fill: parent
                            onClicked: { root.hueDrop2 = !root.hueDrop2;
                                         root.hueDrop1 = false; } }
            }
            Rectangle {
                visible: root.hueDrop2
                y: 58; z: 101; width: 560
                height: drop2Col.height + 12
                radius: 12; color: "#23262d"
                border.color: "#5a6068"; border.width: 1
            Column {
                id: drop2Col
                y: 8; spacing: 2
                Repeater {
                    model: root.hueGroups()
                    Rectangle {
                        width: 560; height: 56; radius: 10
                        color: index === root.hueGroup ? "#2e7d4f" : "#23262d"
                        Text { anchors.centerIn: parent
                               text: modelData.name !== ""
                                     ? modelData.name : root.hueCats()[2]
                               font.pixelSize: 26; color: "white" }
                        MouseArea { anchors.fill: parent
                                    onClicked: { root.hueGroup = index;
                                                 root.hueDrop2 = false; } }
                    }
                }
            }
            }
        }
    }

    // video switcher dedicated layout: Video Switch
    // dropdown, HDMI/Ethernet output lines, one-button
    // record/broadcast toggles, mixer ON/OFF at the
    // right, and three volume sliders (label, slider,
    // value in one row; release sends the value).
    Rectangle {
        z: 20
        x: (3 - root.pageIdx) * 720
        width: 720; height: 720; color: "#101216"; opacity: 0.97
        visible: root.deviceSel === "cdps"
        Behavior on x { NumberAnimation { duration: 250 } }
        MouseArea { anchors.fill: parent }
        Column {
            anchors.horizontalCenter: parent.horizontalCenter
            y: 96; spacing: 12
            Row {
                spacing: 12
                Text { width: 304; height: 64
                       verticalAlignment: Text.AlignVCenter
                       text: "Video Switch"
                       font.pixelSize: 30; color: "white" }
                Rectangle {
                    width: 304; height: 64; radius: 14
                    color: cfg.panelColor
                    border.color: "#5a6068"; border.width: 1
                    Text { anchors.centerIn: parent
                           anchors.horizontalCenterOffset: -20
                           width: 244
                           horizontalAlignment: Text.AlignHCenter
                           elide: Text.ElideRight
                           text: (root.cdpsState
                                  ? root.cdpsState.input : "--")
                           font.pixelSize: 28; color: "white" }
                    Text { anchors.right: parent.right
                           anchors.rightMargin: 12
                           anchors.verticalCenter: parent.verticalCenter
                           text: "\u25bc"
                           font.pixelSize: 24; color: "white" }
                    MouseArea { anchors.fill: parent
                                onClicked: root.cdpsDrop =
                                               !root.cdpsDrop }
                }
            }
            // HDMI / Ethernet outputs as a table, like
            // the smart plug status: indented label
            // column, aligned value column, thin row
            // backgrounds.
            Column {
                spacing: 2
                Repeater {
                    model: [
                        { label: "HDMI Output",
                          value: root.cdpsState
                                 && root.cdpsState.hdmiOutput
                                 ? root.cdpsState.hdmiOutput
                                 : "--" },
                        { label: "Ethernet Output",
                          value: root.cdpsState
                                 && root.cdpsState
                                        .ethernetOutput
                                 ? root.cdpsState
                                       .ethernetOutput
                                 : "--" }
                    ]
                    Rectangle {
                        width: 620; height: 36; radius: 6
                        color: "#1b1e24"
                        Text {
                            x: 24; width: 240; height: 36
                            verticalAlignment:
                                Text.AlignVCenter
                            elide: Text.ElideRight
                            text: modelData.label
                            font.pixelSize: 26
                            color: "#aeb6c2"
                        }
                        Text {
                            x: 288; width: 308; height: 36
                            verticalAlignment:
                                Text.AlignVCenter
                            elide: Text.ElideRight
                            text: modelData.value
                            font.pixelSize: 26
                            color: "white"
                        }
                    }
                }
            }
            Row {
                spacing: 12
                Rectangle {
                    width: 304; height: 60; radius: 16
                    // OFF is the normal panel color; ON
                    // is a red highlight with white frame.
                    color: root.cdpsState
                           && root.cdpsState.record
                           ? "#b02a30" : cfg.panelColor
                    border.color: "white"
                    border.width: root.cdpsState
                                  && root.cdpsState.record
                                  ? 3 : 0
                    Text { anchors.centerIn: parent
                           text: "\u9332\u753b "
                                 + (!root.cdpsState
                                    || root.cdpsState.record
                                       === null
                                    || root.cdpsState.record
                                       === undefined
                                    ? "--"
                                    : (root.cdpsState.record
                                       ? "ON" : "OFF"))
                           font.pixelSize: 30; color: "white" }
                    MouseArea { anchors.fill: parent
                                onClicked: root.cdpsToggle(
                                               "record") }
                }
                Rectangle {
                    width: 304; height: 60; radius: 16
                    color: root.cdpsState
                           && root.cdpsState.broadcast
                           ? "#b02a30" : cfg.panelColor
                    border.color: "white"
                    border.width: root.cdpsState
                                  && root.cdpsState.broadcast
                                  ? 3 : 0
                    Text { anchors.centerIn: parent
                           text: "\u914d\u4fe1 "
                                 + (!root.cdpsState
                                    || root.cdpsState.broadcast
                                       === null
                                    || root.cdpsState.broadcast
                                       === undefined
                                    ? "--"
                                    : (root.cdpsState.broadcast
                                       ? "ON" : "OFF"))
                           font.pixelSize: 30; color: "white" }
                    MouseArea { anchors.fill: parent
                                onClicked: root.cdpsToggle(
                                               "broadcast") }
                }
            }
            Row {
                spacing: 12
                Text { width: 448; height: 64
                       verticalAlignment: Text.AlignVCenter
                       text: "\u30df\u30ad\u30b5\u30fc"
                       font.pixelSize: 30; color: "white" }
                Rectangle {
                    width: 160; height: 64; radius: 16
                    opacity: root.cdpsState
                             && root.cdpsState.mixerAvailable
                             ? 1 : 0.45
                    color: !root.cdpsState || !root.cdpsState.mixer
                           ? cfg.panelColor
                           : (root.cdpsState.mixer.enabled
                              ? "#2e7d4f" : "#6e3436")
                    Text { anchors.centerIn: parent
                           text: !root.cdpsState
                                 || !root.cdpsState.mixer
                                 ? "--"
                                 : (root.cdpsState.mixer.enabled
                                    ? "ON" : "OFF")
                           font.pixelSize: 30; color: "white" }
                    MouseArea { anchors.fill: parent
                                onClicked: {
                                    if (root.cdpsState
                                            && !root.cdpsState
                                                .mixerAvailable)
                                        root.controlText =
                                            "HDMI\u5165\u529b\u306e"
                                            + "\u3068\u304d\u3060\u3051"
                                            + "\u64cd\u4f5c\u3067"
                                            + "\u304d\u307e\u3059";
                                    else
                                        root.cdpsToggle("mixer");
                                } }
                }
            }
            Repeater {
                model: [
                    { key: "lineIn", action: "mixer_line",
                      label: "Line in Volume" },
                    { key: "hdmiIn", action: "mixer_hdmi",
                      label: "HDMI in Volume" },
                    { key: "out", action: "mixer_out",
                      label: "Mixer out Volume" }
                ]
                Row {
                    spacing: 12
                    opacity: root.cdpsMixerUsable() ? 1 : 0.45
                    Text { width: 210; height: 64
                           verticalAlignment: Text.AlignVCenter
                           text: modelData.label
                           font.pixelSize: 24; color: "white" }
                    Item {
                        width: 330; height: 64
                        Rectangle {
                            width: parent.width; height: 20
                            radius: 10
                            anchors.verticalCenter:
                                parent.verticalCenter
                            color: "#2a2e35"
                            Rectangle {
                                width: parent.width
                                       * (root.cdpsVal(modelData.key)
                                          === null ? 0
                                          : root.cdpsVal(
                                                modelData.key))
                                       / 100
                                height: parent.height; radius: 10
                                color: "#4caf7d"
                            }
                            Rectangle {
                                width: 30; height: 30; radius: 15
                                x: parent.width
                                   * (root.cdpsVal(modelData.key)
                                      === null ? 0
                                      : root.cdpsVal(modelData.key))
                                   / 100 - 15
                                anchors.verticalCenter:
                                    parent.verticalCenter
                                color: "white"
                            }
                        }
                        MouseArea {
                            anchors.fill: parent
                            preventStealing: true
                            enabled: root.cdpsMixerUsable()
                            onPressed: {
                                root.cdpsDrag = true;
                                root.cdpsSliderSet(
                                    modelData.key, modelData.action,
                                    mouse.x / width, false);
                            }
                            onPositionChanged: if (pressed)
                                root.cdpsSliderSet(
                                    modelData.key, modelData.action,
                                    mouse.x / width, false)
                            onReleased: {
                                root.cdpsDrag = false;
                                root.cdpsSliderSet(
                                    modelData.key, modelData.action,
                                    mouse.x / width, true);
                            }
                            onCanceled: root.cdpsDrag = false
                        }
                    }
                    Text { width: 56; height: 64
                           horizontalAlignment: Text.AlignRight
                           verticalAlignment: Text.AlignVCenter
                           text: root.cdpsVal(modelData.key)
                                 === null ? "--"
                                 : root.cdpsVal(modelData.key)
                           font.pixelSize: 28; color: "white" }
                }
            }
        }
        // Video Switch dropdown list, above the page
        // buttons (local z), below popup/image layers.
        Rectangle {
            z: 90
            anchors.fill: parent; color: "transparent"
            visible: root.cdpsDrop
            MouseArea { anchors.fill: parent
                        onClicked: root.cdpsDrop = false }
        }
        Rectangle {
            z: 101
            visible: root.cdpsDrop
            x: 366; y: 166; width: 304; height: 124
            radius: 12; color: "#23262d"
            border.color: "#5a6068"; border.width: 1
            Column {
                y: 6; spacing: 2
                Repeater {
                    model: [
                        { id: "input_hdmi", label: "HDMI" },
                        { id: "input_vga", label: "VGA" }
                    ]
                    Rectangle {
                        width: 304; height: 56; radius: 10
                        color: root.cdpsState
                               && root.cdpsState.input
                                  === modelData.label
                               ? "#2e7d4f" : "#23262d"
                        Text { anchors.centerIn: parent
                               text: modelData.label
                               font.pixelSize: 28; color: "white" }
                        MouseArea { anchors.fill: parent
                                    onClicked: {
                                        root.cdpsDrop = false;
                                        root.controlSend(
                                            "cdps", modelData.id);
                                    } }
                    }
                }
            }
        }
    }

    // Generic device page: lighting sync / recorder /
    // smart plug / soundbar. Buttons and state text come
    // from muse-button (/device-list, /device-state).
    Rectangle {
        z: 20
        x: (3 - root.pageIdx) * 720
        width: 720; height: 720; color: "#101216"; opacity: 0.97
        visible: root.deviceSel !== "aircon" && root.deviceSel !== "hue"
                 && root.deviceSel !== "cdps"
        Behavior on x { NumberAnimation { duration: 250 } }
        MouseArea { anchors.fill: parent }
        Column {
            anchors.horizontalCenter: parent.horizontalCenter
            // recorder: squeeze the empty space above and
            // around the state line so the 11 remote
            // rows can be taller (see appliances.py).
            // soundbar: tighter gaps for its many rows.
            y: root.deviceSel === "aquos" ? 86 : 96
            spacing: root.deviceSel === "aquos" ? 2
                     : (root.deviceSel === "yas109" ? 8 : 12)
            Item {
                anchors.horizontalCenter: parent.horizontalCenter
                width: 640
                // smart plug state is one status per
                // line (power / W / V / mA / minutes);
                // only ON/OFF buttons follow, so give it
                // the free vertical space. recorder gets a
                // short state line so its 11-row remote
                // fits above the page dots.
                // recorder: no state line (power shows on
                // the top-left power button color,
                // errors on the bottom strip), so the
                // gap above the first remote row is
                // the same 4px as between buttons:
                // dropdown bottom 84, column y 86,
                // spacing 2, first row at 88.
                height: root.deviceSel.indexOf("switchbot:") === 0
                        ? 230
                        : (root.deviceSel === "aquos" ? 0
                           : (root.deviceSel === "yas109"
                              ? 40 : 76))
                Text {
                    anchors.fill: parent
                    visible: root.deviceSel.indexOf(
                                 "switchbot:") !== 0
                             && root.deviceSel !== "aquos"
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                    wrapMode: Text.Wrap; elide: Text.ElideRight
                    // Errors go to the bottom strip, not
                    // here; the empty line keeps button
                    // positions.
                    text: root.deviceErrorText !== ""
                          ? "" : (root.deviceSel === "huesync"
                                  || root.deviceSel === "yas109"
                                  ? root.syncStateDisplay()
                                  : root.deviceStateText)
                    font.pixelSize: root.deviceSel === "aquos"
                                    ? 18 : 28
                    color: "#35d05a"
                }
                // smart plug: table-like rows with an
                // indented label column and an aligned
                // value column, instead of centered
                // lines whose colons wander. The first
                // state line is plain ON/OFF, shown as
                // the power row; the rest split at ": ".
                Column {
                    anchors.centerIn: parent
                    width: 520; spacing: 2
                    visible: root.deviceSel.indexOf(
                                 "switchbot:") === 0
                    Repeater {
                        model: root.deviceSel.indexOf(
                                   "switchbot:") === 0
                               && root.deviceErrorText === ""
                               && root.deviceStateText !== ""
                               ? root.deviceStateText.split("\n")
                               : []
                        Rectangle {
                            property string lineText: modelData
                            property int colonAt:
                                lineText.indexOf(": ")
                            width: 520; height: 36; radius: 6
                            color: "#1b1e24"
                            Text {
                                x: 24; width: 240; height: 36
                                verticalAlignment:
                                    Text.AlignVCenter
                                elide: Text.ElideRight
                                text: parent.colonAt >= 0
                                      ? parent.lineText.substring(
                                            0, parent.colonAt)
                                      : "\u96fb\u6e90"
                                font.pixelSize: 28
                                color: "#aeb6c2"
                            }
                            Text {
                                x: 288; width: 208; height: 36
                                verticalAlignment:
                                    Text.AlignVCenter
                                elide: Text.ElideRight
                                text: parent.colonAt >= 0
                                      ? parent.lineText.substring(
                                            parent.colonAt + 2)
                                      : parent.lineText
                                font.pixelSize: 28
                                color: parent.colonAt >= 0
                                       ? "white"
                                       : (parent.lineText === "ON"
                                          ? "#35d05a" : "#e05252")
                            }
                        }
                    }
                }
            }
            Flow {
                width: 620
                spacing: root.deviceSel === "aquos" ? 4
                         : (root.deviceSel === "yas109"
                            ? 8 : 12)
                anchors.horizontalCenter: parent.horizontalCenter
                Repeater {
                    model: root.deviceCurrent()
                           ? root.deviceCurrent().actions : []
                    Rectangle {
                        // lighting sync: while syncing (state text
                        // carries the syncing marker), the
                        // sync-start button reads sync-stop
                        // and sends sync_off instead.
                        property bool syncing:
                            root.deviceSel === "huesync"
                            && modelData.action === "sync_on"
                            && root.deviceStateText.indexOf(
                                   "\u540c\u671f\u4e2d") >= 0
                        // lighting sync: highlight the current
                        // HDMI input (state text carries
                        // input1..input4), same green +
                        // white frame as the aircon modes.
                        property bool hdmiSel:
                            root.deviceSel === "huesync"
                            && /^input[1-4]$/.test(
                                   modelData.action || "")
                            && (" " + root.deviceStateText + " ")
                                   .indexOf(" " + modelData.action
                                            + " ") >= 0
                        // soundbar: highlight the bass /
                        // clear voice / 3D surround
                        // toggles that are on and the
                        // current sound program (state
                        // text carries bass / clear / 3d
                        // markers and the program name).
                        property bool yasSel:
                            root.deviceSel === "yas109"
                            && (function() {
                                var a = modelData.action || "";
                                var t = " "
                                    + root.deviceStateText
                                    + " ";
                                if (a === "toggle_bass")
                                    return t.indexOf(
                                        " bass ") >= 0;
                                if (a === "toggle_clear")
                                    return t.indexOf(
                                        " clear ") >= 0;
                                if (a === "toggle_surround")
                                    return t.indexOf(
                                        " 3d ") >= 0;
                                var inp = {
                                    input_hdmi: "hdmi",
                                    input_optical: "optical",
                                    input_bluetooth: "bluetooth",
                                    input_wifi: "wifi"
                                }[a];
                                if (inp)
                                    return t.indexOf(
                                        " |in=" + inp + " ")
                                        >= 0;
                                var p = {
                                    mode_movie: "movie",
                                    mode_tv: "tv program",
                                    mode_music: "music",
                                    mode_sports: "sports",
                                    mode_game: "game",
                                    mode_stereo: "stereo"
                                }[a];
                                return !!p && t.indexOf(
                                    " " + p + " ") >= 0;
                            })()
                        width: modelData.w ? modelData.w : 196
                        height: modelData.h ? modelData.h : 76
                        radius: modelData.h ? 10 : 16
                        // Sync start button: normal panel
                        // color while off, green highlight
                        // with white frame while syncing
                        // (label then reads sync-stop).
                        color: modelData.spacer
                               || modelData.kind === "stepper"
                               ? "transparent"
                               : (hdmiSel || yasSel || syncing
                                  ? "#2e7d4f"
                                  : (modelData.color
                                     ? modelData.color
                                     : cfg.panelColor))
                        border.color: "white"
                        border.width: hdmiSel || yasSel
                                      || syncing ? 3 : 0
                        Text { anchors.centerIn: parent
                               visible: modelData.kind !== "stepper"
                               text: parent.syncing
                                     ? "\u540c\u671f\u505c\u6b62"
                                     : (parent.hdmiSel
                                        || (root.deviceSel
                                                === "huesync"
                                            && /^input[1-4]$/.test(
                                                   modelData.action
                                                   || ""))
                                        ? root.syncInputLabel(
                                              modelData)
                                        : modelData.label)
                               font.pixelSize: modelData.fs
                                               ? modelData.fs : 26
                               color: modelData.fg
                                      ? modelData.fg : "white"
                               width: parent.width - 12
                               wrapMode: Text.Wrap
                               lineHeight: 1.15
                               elide: Text.ElideRight
                               horizontalAlignment: Text.AlignHCenter }
                        MouseArea { anchors.fill: parent
                                    enabled: !modelData.spacer
                                             && modelData.kind !== "stepper"
                                    onClicked: root.controlSend(
                                        root.deviceSel,
                                        parent.syncing ? "sync_off"
                                                       : modelData.action) }
                        // Stepper row, aircon temperature /
                        // fan layout: label, -, value, +,
                        // send (100+88+120+88+176 + 4*12
                        // spacing = 620).
                        Row {
                            visible: modelData.kind === "stepper"
                                     && modelData.ui !== "slider"
                            anchors.fill: parent; spacing: 12
                            Text { width: 100; height: 76
                                   verticalAlignment: Text.AlignVCenter
                                   text: modelData.label
                                   font.pixelSize: 28
                                   color: "white" }
                            Rectangle {
                                width: 88; height: 76; radius: 16
                                color: cfg.panelColor
                                Text { anchors.centerIn: parent
                                       text: "-"
                                       font.pixelSize: 32
                                       color: "white" }
                                MouseArea { anchors.fill: parent
                                    onClicked: root.stepperStep(
                                        modelData, -1) }
                            }
                            Text { width: 120; height: 76
                                   horizontalAlignment:
                                       Text.AlignHCenter
                                   verticalAlignment: Text.AlignVCenter
                                   text: root.stepperText(modelData)
                                   // Level names ("moderate")
                                   // need a smaller size to
                                   // fit the 120px value box.
                                   font.pixelSize: modelData.levels
                                                   ? 24 : 30
                                   color: "white" }
                            Rectangle {
                                width: 88; height: 76; radius: 16
                                color: cfg.panelColor
                                Text { anchors.centerIn: parent
                                       text: "+"
                                       font.pixelSize: 32
                                       color: "white" }
                                MouseArea { anchors.fill: parent
                                    onClicked: root.stepperStep(
                                        modelData, 1) }
                            }
                            Rectangle {
                                width: 176; height: 76; radius: 16
                                color: "#2e7d4f"
                                Text { anchors.centerIn: parent
                                       text: "\u9001\u4fe1"
                                       font.pixelSize: 30
                                       color: "white" }
                                MouseArea { anchors.fill: parent
                                    onClicked: root.stepperSend(
                                        modelData) }
                            }
                        }
                        // Slider row: label, slider bar,
                        // value (100+372+124 + 2*12
                        // spacing = 620). Dragging
                        // changes the pending value,
                        // releasing sends it; no send
                        // button. Disabled until the
                        // current value is known.
                        Row {
                            visible: modelData.kind === "stepper"
                                     && modelData.ui === "slider"
                            anchors.fill: parent; spacing: 12
                            opacity: root.stepperValue(modelData)
                                     === null ? 0.45 : 1
                            Text { width: 100
                                   height: parent.height
                                   verticalAlignment: Text.AlignVCenter
                                   text: modelData.label
                                   font.pixelSize: 28
                                   color: "white" }
                            Item {
                                width: 372; height: parent.height
                                Rectangle {
                                    width: parent.width; height: 20
                                    radius: 10
                                    anchors.verticalCenter:
                                        parent.verticalCenter
                                    color: "#2a2e35"
                                    Rectangle {
                                        width: parent.width
                                               * root.sliderFrac(
                                                     modelData)
                                        height: parent.height
                                        radius: 10
                                        color: "#4caf7d"
                                    }
                                    // Tick marks for level
                                    // sliders (intensity).
                                    Repeater {
                                        model: modelData.levels
                                               ? modelData.levels
                                                     .length : 0
                                        Rectangle {
                                            width: 4; height: 28
                                            radius: 2
                                            x: parent.width * index
                                               / (modelData.levels
                                                      .length - 1)
                                               - 2
                                            anchors.verticalCenter:
                                                parent.verticalCenter
                                            color: "#5a6068"
                                        }
                                    }
                                    Rectangle {
                                        width: 30; height: 30
                                        radius: 15
                                        x: parent.width
                                           * root.sliderFrac(
                                                 modelData) - 15
                                        anchors.verticalCenter:
                                            parent.verticalCenter
                                        color: "white"
                                    }
                                }
                                MouseArea {
                                    anchors.fill: parent
                                    preventStealing: true
                                    enabled: root.stepperValue(
                                                 modelData) !== null
                                    onPressed: {
                                        root.sliderDrag = true;
                                        root.sliderSet(
                                            modelData,
                                            mouse.x / width, false);
                                    }
                                    onPositionChanged: if (pressed)
                                        root.sliderSet(
                                            modelData,
                                            mouse.x / width, false)
                                    onReleased: {
                                        root.sliderDrag = false;
                                        root.sliderSet(
                                            modelData,
                                            mouse.x / width, true);
                                    }
                                    onCanceled:
                                        root.sliderDrag = false
                                }
                            }
                            // soundbar volume: tapping the
                            // value toggles mute; while
                            // muted the value area is a
                            // red button reading mute
                            // instead of the number, and
                            // tapping again unmutes and
                            // brings the value back.
                            // Subwoofer: tapping the value
                            // sets it to 0 (sent at once,
                            // like releasing the slider).
                            Item { width: 124
                                   height: parent.height
                                Rectangle {
                                    anchors.fill: parent
                                    anchors.topMargin: 10
                                    anchors.bottomMargin: 10
                                    radius: 14
                                    color: modelData.action
                                               === "vol_set"
                                           && root.yasMuted()
                                           ? "#b02a30"
                                           : "transparent"
                                    border.color: "#5a6068"
                                    border.width: modelData.action
                                                      === "vol_set"
                                                  && root.yasMuted()
                                                  ? 1 : 0
                                    Text {
                                        anchors.centerIn: parent
                                        text: modelData.action
                                                  === "vol_set"
                                              && root.yasMuted()
                                              ? "\u30df\u30e5\u30fc\u30c8"
                                              : root.stepperText(
                                                    modelData)
                                        font.pixelSize:
                                            modelData.action
                                                === "vol_set"
                                            && root.yasMuted()
                                            ? 26
                                            : (modelData.levels
                                               ? 24 : 30)
                                        color: "white"
                                    }
                                }
                                MouseArea {
                                    anchors.fill: parent
                                    enabled: modelData.action
                                                 === "vol_set"
                                             || modelData.action
                                                 === "sub_set"
                                    onClicked: {
                                        if (modelData.action
                                                === "vol_set") {
                                            root.controlSend(
                                                root.deviceSel,
                                                "mute");
                                        } else {
                                            root.pendValues[
                                                root.stepperKey(
                                                    modelData)] = 0;
                                            root.pendRev++;
                                            root.controlSend(
                                                root.deviceSel,
                                                "sub_set_0");
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // Device title dropdown (top of the device page).
    // Tap blocker first, then the box and its list above
    // every device layout.
    Rectangle {
        z: 35
        x: (3 - root.pageIdx) * 720
        width: 720; height: 720; color: "transparent"
        visible: root.deviceDrop && root.controlOpen
        MouseArea { anchors.fill: parent
                    onClicked: root.deviceDrop = false }
    }
    Item {
        z: 40
        x: (3 - root.pageIdx) * 720 + 50; y: 20
        width: 620; height: 64
        visible: root.controlOpen
        Behavior on x { NumberAnimation { duration: 250 } }
        // Left button (width 120): power for every
        // device that has one, Pairing for smart lighting bridge.
        Rectangle {
            x: 0; width: 120; height: 64; radius: 14
            color: root.deviceSel === "hue" ? cfg.panelColor
                   : (root.devicePowerState() > 0 ? "#2e7d4f"
                      : (root.devicePowerState() < 0 ? "#6e3436"
                                                     : cfg.panelColor))
            border.color: "#5a6068"; border.width: 1
            Text { anchors.centerIn: parent
                   text: root.deviceSel === "hue" ? "Pairing"
                                                  : "\u96fb\u6e90"
                   font.pixelSize: 24; color: "white" }
            MouseArea { anchors.fill: parent
                        enabled: root.deviceSel !== "hue"
                                 || (!root.hueDrop1 && !root.hueDrop2)
                        onClicked: { root.deviceDrop = false;
                                     root.hueDrop1 = false;
                                     root.hueDrop2 = false;
                                     root.cdpsDrop = false;
                                     if (root.deviceSel === "hue")
                                         root.huePair();
                                     else
                                         root.devicePowerToggle(); } }
        }
        // Device dropdown: centered, uses all width left
        // between the equal-width side buttons
        // (120 + 10 + 360 + 10 + 120 = 620).
        Rectangle {
            x: 130; width: 360; height: 64
            radius: 14; color: cfg.panelColor
            border.color: "#5a6068"; border.width: 1
            Text { anchors.centerIn: parent
                   anchors.horizontalCenterOffset: -20
                   text: root.deviceLabel()
                   font.pixelSize: 26; font.bold: true; color: "white"
                   width: 300; elide: Text.ElideRight
                   horizontalAlignment: Text.AlignHCenter }
            Text { anchors.right: parent.right
                   anchors.rightMargin: 12
                   anchors.verticalCenter: parent.verticalCenter
                   text: "\u25bc"
                   font.pixelSize: 24; color: "white" }
            MouseArea { anchors.fill: parent
                        onClicked: { root.hueDrop1 = false;
                                     root.hueDrop2 = false;
                                     root.cdpsDrop = false;
                                     root.deviceDrop = !root.deviceDrop; } }
        }
        // Update button, top right (same width as the
        // left button so the dropdown stays centered).
        Rectangle {
            x: 500; width: 120; height: 64; radius: 14
            color: cfg.panelColor
            border.color: "#5a6068"; border.width: 1
            Text { anchors.centerIn: parent
                   text: "\u66f4\u65b0"
                   font.pixelSize: 26; color: "white" }
            MouseArea { anchors.fill: parent
                        onClicked: { root.deviceDrop = false;
                                     root.hueDrop1 = false;
                                     root.hueDrop2 = false;
                                     root.cdpsDrop = false;
                                     root.deviceRefresh(); } }
        }
        Rectangle {
            visible: root.deviceDrop
            x: 130; y: 58; z: 40; width: 360
            height: Math.min(deviceDropFlick.contentHeight + 12, 560)
            radius: 12; color: "#23262d"
            border.color: "#5a6068"; border.width: 1
            Flickable {
                id: deviceDropFlick
                anchors.fill: parent
                contentWidth: width
                contentHeight: deviceDropCol.height + 12
                clip: true
                Column {
                    id: deviceDropCol
                    y: 6; spacing: 2
                    Repeater {
                        model: root.deviceItems
                        Rectangle {
                            width: 360; height: 52; radius: 10
                            color: modelData.id === root.deviceSel
                                   ? "#2e7d4f" : "#23262d"
                            Text { anchors.centerIn: parent
                                   text: modelData.label
                                   font.pixelSize: 22; color: "white"
                                   width: 340; elide: Text.ElideRight
                                   horizontalAlignment: Text.AlignHCenter }
                            MouseArea { anchors.fill: parent
                                        onClicked: root.deviceSelect(
                                            modelData.id) }
                        }
                    }
                }
            }
        }
    }

    Rectangle {
        x: 24; y: 160
        width: 672; height: 536; radius: 24
        color: "#222222"; border.color: "#4caf7d"; border.width: 3
        visible: root.popupText !== ""
        z: 50
        // Reply text: upper 3/4 (402px). Font fits the actual
        // box area (Text.Fit), 40px max, 18px min.
        Text {
            anchors.left: parent.left; anchors.right: parent.right
            anchors.top: parent.top
            anchors.leftMargin: 24; anchors.rightMargin: 24
            anchors.topMargin: 24
            height: 354
            text: root.popupText; color: "white"
            font.pixelSize: 40; minimumPixelSize: 18
            fontSizeMode: Text.Fit
            wrapMode: Text.Wrap; horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
        }
        // Mic level / speaking: lower 1/4 (134px), updated by
        // micPoll() only while a call is on (museOn).
        Item {
            x: 0; y: 402; width: parent.width; height: 134
            Rectangle {
                x: 24; y: 0; width: 624; height: 2; color: "#3a3f47"
            }
            Column {
                anchors.centerIn: parent; spacing: 14
                Item {
                    width: 560; height: 34
                    Text {
                        anchors.horizontalCenter: parent.horizontalCenter
                        text: root.museSpeaking
                              ? ((root.aiOn ? "Gemini" : "Muse") + "\u5fdc\u7b54\u4e2d")
                              : (root.micSpeaking
                                 ? "\u805e\u304d\u53d6\u308a\u4e2d"
                                 : "\u30de\u30a4\u30af\u5f85\u6a5f\u4e2d")
                        font.pixelSize: 28; font.bold: root.micSpeaking || root.museSpeaking
                        color: root.museSpeaking ? "#4da3ff" : (root.micSpeaking ? "#35d05a" : "#9aa3ad")
                    }
                    Text {
                        anchors.right: parent.right
                        text: root.micDb + "dB"
                        font.pixelSize: 28; font.bold: root.micSpeaking
                        color: root.micSpeaking ? "#35d05a" : "#9aa3ad"
                    }
                }
                Rectangle {
                    anchors.horizontalCenter: parent.horizontalCenter
                    width: 560; height: 20; radius: 10; color: "#2a2e35"
                    Rectangle {
                        width: parent.width
                               * Math.max(0, Math.min(100, root.micLevel)) / 100
                        height: parent.height; radius: 10
                        color: root.micSpeaking ? "#35d05a" : "#5a6068"
                    }
                }
            }
        }
        Timer { id: popupTimer; interval: 10000; onTriggered: {
            if ((root.museOn || root.aiOn) && root.popupText.indexOf("call ended:") !== 0) { popupTimer.restart(); return; }
            root.popupText = "";
            var xhr = new XMLHttpRequest();
            xhr.open("GET", "http://127.0.0.1:8765/popup?text=");
            xhr.send();
        } }
        onVisibleChanged: if (visible) popupTimer.restart()
        Connections { target: root; onPopupTextChanged: if (root.popupText !== "") popupTimer.restart() }
        MouseArea { anchors.fill: parent; onClicked: {
            root.popupText = "";
            var xhr = new XMLHttpRequest();
            xhr.open("GET", "http://127.0.0.1:8765/popup?text=");
            xhr.send();
        } }
    }

    // Chat AI picker: weather-icon long press on the main
    // page. Selecting only saves the provider (same
    // ai-provider.txt); a weather
    // tap then starts/stops the call. Tap outside to close.
    Rectangle {
        anchors.fill: parent; color: "#aa101216"; z: 40
        visible: root.aiPickOpen
        MouseArea { anchors.fill: parent
                    onClicked: root.aiPickOpen = false }
        Rectangle {
            anchors.centerIn: parent
            width: 480; height: 392; radius: 24
            color: "#222222"; border.color: "#5a6068"; border.width: 2
            MouseArea { anchors.fill: parent }
            Column {
                anchors.centerIn: parent; spacing: 20
                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    text: "\u30c1\u30e3\u30c3\u30c8AI"
                    font.pixelSize: 40; font.bold: true; color: "white"
                }
                Repeater {
                    model: [
                        { id: "muse", label: "Muse" },
                        { id: "gemini", label: "Gemini" }
                    ]
                    Rectangle {
                        width: 400; height: 96; radius: 20
                        color: root.aiProvider === modelData.id
                               ? "#2e7d4f" : "#23262d"
                        border.color: root.aiProvider === modelData.id
                                      ? "white" : "#5a6068"
                        border.width: 2
                        Text { anchors.centerIn: parent
                               text: modelData.label
                               font.pixelSize: 40; color: "white" }
                        MouseArea {
                            anchors.fill: parent
                            onClicked: root.aiSelectSet(modelData.id)
                        }
                    }
                }
                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    text: "\u30bf\u30c3\u30d7\u3067\u901a\u8a71\u958b\u59cb/\u7d42\u4e86"
                    font.pixelSize: 24; color: "#9aa3ad"
                }
            }
        }
    }

    Rectangle {
        anchors.fill: parent; color: "black"; z: 60
        visible: root.imagePath !== ""
        Image {
            anchors.fill: parent
            source: root.imagePath !== "" ? "file://" + root.imagePath : ""
            fillMode: Image.PreserveAspectFit
            cache: false
        }
        MouseArea { anchors.fill: parent; onClicked: {
            root.imagePath = "";
            var xhr = new XMLHttpRequest();
            xhr.open("GET", "http://127.0.0.1:8765/image?path=");
            xhr.send();
        } }
    }
}
