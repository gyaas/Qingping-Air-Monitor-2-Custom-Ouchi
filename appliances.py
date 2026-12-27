# Appliance control for the device page: lighting sync box,
# recorder, video switcher, smart plug and
# soundbar. Protocols ported from the user's
# home control app implementations. Credentials come from
# credentials.json (home control app format, read by
# muse-button and passed in as config); nothing secret
# is returned, logged, or included in error text.
# ASCII only; Japanese UI labels use unicode escapes.
import atexit
import base64
import hashlib
import hmac
import http.client
import json
import os
import re
import socket
import ssl
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import uuid

ON = "\u96fb\u6e90ON"
OFF = "\u96fb\u6e90OFF"
GREEN = "#2e7d4f"
RED = "#6e3436"


def _instances(config, dev_type):
    out = []
    if not isinstance(config, dict):
        return out
    items = config.get("device_instances")
    if not isinstance(items, list):
        return out
    for item in items:
        if not isinstance(item, dict):
            continue
        if str(item.get("type") or "") != dev_type:
            continue
        conn = item.get("connection")
        entry = dict(conn) if isinstance(conn, dict) else {}
        entry["_name"] = str(item.get("name") or "")
        entry["_identity"] = str(item.get("identity") or "")
        out.append(entry)
    return out


def _first(config, dev_type):
    items = _instances(config, dev_type)
    return items[0] if items else {}


def _label(entry, fallback):
    for key in ("_name", "name", "model"):
        val = str(entry.get(key) or "").strip()
        if val and not val.startswith("<"):
            return val
    return fallback


def _actions(pairs):
    out = []
    for pair in pairs:
        action, label = pair[0], pair[1]
        item = {"action": action, "label": label}
        if len(pair) > 2:
            item["w"] = pair[2]
        elif action.startswith("input") and action[-1:].isdigit():
            item["w"] = 146
        if not action:
            item["spacer"] = True
        if action in ("power_on", "on", "record_on",
                      "broadcast_on", "mixer_on"):
            item["color"] = GREEN
        elif action in ("power_off", "off", "sync_off",
                        "record_off", "broadcast_off",
                        "mixer_off"):
            item["color"] = RED
        out.append(item)
    return out


def _stepper(action, label, lo, hi, step, parse,
             levels=None, slider=False, h=None):
    # Aircon-style stepper row (Home.qml generic grid):
    # label, -, pending value, +, send, all in one row.
    # -/+ only change the pending value on screen; the
    # value is sent as "<action>_<value>" on send.
    # "parse" is the state-text token before the current
    # value (e.g. "vol 7"), used as the initial value.
    # With "levels" the value is an index into the level
    # names: the row shows the name, the state text
    # carries "<parse> <name>", and send transmits
    # "<action>_<name>".
    item = {"action": action, "label": label,
            "kind": "stepper", "w": 620,
            "min": lo, "max": hi, "step": step,
            "parse": parse}
    if levels:
        item["levels"] = levels
    if slider:
        # Slider row instead of -/value/+/send: drag
        # changes the pending value, releasing sends
        # "<action>_<value>" (video switcher mixer style).
        item["ui"] = "slider"
    if h:
        # Shorter row than the default 76, to squeeze
        # the gap to the next row (Sync intensity).
        item["h"] = h
    return item


def _aquos_actions():
    # Recorder remote layout from the user's
    # home control app screen: 11 rows, 35 buttons.
    # Four-column rows are 152 wide each, three-
    # column rows 204 each, with the 4px Flow
    # spacing Home.qml uses for recorder (620 total).
    # Buttons are 49 high: Home.qml drops the state
    # line for recorder so the space above the first
    # row equals the 4px button gap, and 11 rows
    # end at 667, above the bottom strip at 680.
    # Power stays top left (its color shows the
    # power state); errors go to the bottom strip.
    rows = [
        [("ch_digi", "\u5730\u4e0aD", "", ""),
         ("ch_bs", "BS", "", ""),
         ("ch_cs", "CS", "", ""),
         ("ch_skp", "\u30b9\u30ab\u30d1\u30fc!", "", "")],
        [("info", "\u756a\u7d44\u60c5\u5831", "", ""),
         ("guide", "\u756a\u7d44\u8868", "", ""),
         ("list", "\u9332\u753b\u30ea\u30b9\u30c8", "", "")],
        [("data", "d", "", ""),
         ("up", "\u25b2", "", ""),
         ("exit", "\u7d42\u4e86", "", "")],
        [("left", "\u25c0", "", ""),
         ("enter", "\u6c7a\u5b9a", "#7aa7e8", "#101216"),
         ("right", "\u25b6", "", "")],
        [("disp", "\u753b\u9762\u8868\u793a", "", ""),
         ("down", "\u25bc", "", ""),
         ("back", "\u623b\u308b", "", "")],
        [("blue", "\u9752", "#146b9c", ""),
         ("red", "\u8d64", "#b02a30", ""),
         ("green", "\u7dd1", "#1e7a46", ""),
         ("yellow", "\u9ec4", "#e07b00", "#101216")],
        [("popup",
          "\u30dd\u30c3\u30d7\u30a2\u30c3\u30d7"
          "\u30e1\u30cb\u30e5\u30fc", "", ""),
         ("home", "\u30db\u30fc\u30e0", "", ""),
         ("media", "HDD/BD", "", "")],
        [("rew", "\u65e9\u623b\u3057", "", ""),
         ("play", "\u518d\u751f", "", ""),
         ("ff", "\u65e9\u9001\u308a", "", "")],
        [("prev", "\u524d", "", ""),
         ("pause", "\u4e00\u6642\u505c\u6b62", "", ""),
         ("next", "\u6b21", "", "")],
        [("back10", "10\u79d2\u623b\u3057", "", ""),
         ("stop", "\u505c\u6b62", "", ""),
         ("fwd30", "30\u79d2\u9001\u308a", "", "")],
        [("audio", "\u97f3\u58f0\u5207\u66ff", "", ""),
         ("rec", "\u25cf \u9332\u753b", "#c1272d", ""),
         ("recstop", "\u9332\u753b\u505c\u6b62", "", "")],
    ]
    out = []
    for row in rows:
        widths = ([152, 152, 152, 152] if len(row) == 4
                  else [204, 204, 204])
        for (action, label, color, fg), width in zip(row, widths):
            item = {"action": action, "label": label,
                    "w": width, "h": 49, "fs": 23}
            if action == "popup":
                item["fs"] = 20
            if color:
                item["color"] = color
            if fg:
                item["fg"] = fg
            out.append(item)
    return out


def _yas_actions():
    # soundbar layout, top to bottom:
    #   volume slider (value tap = mute toggle)
    #   small gap
    #   subwoofer slider (no send button)
    #   bass extension, one wide row
    #   small gap
    #   sound programs 3x2: movie / tv / music /
    #     sports / game / stereo (selected is
    #     highlighted in Home.qml)
    #   clear voice / 3D surround, 1 row x 2
    #   inputs 4x1: HDMI / optical / Bluetooth /
    #     Wi-Fi
    # Flow spacing for the soundbar is 8 (Home.qml), so
    # 3-column rows are 201/201/202, 2-column rows
    # 306 each and 4-column rows 149 each (620
    # total). Rows end at 658, above the bottom
    # strip at 680.
    def btn(action, label, width):
        return {"action": action, "label": label,
                "w": width, "h": 52, "fs": 24}

    def gap(h=10):
        return {"action": "", "label": "", "w": 620,
                "h": h, "spacer": True}

    return [
        _stepper("vol_set", "\u97f3\u91cf",
                 0, 100, 5, "vol", slider=True),
        gap(2),
        _stepper("sub_set", "\u30b5\u30d6",
                 -4, 4, 1, "sub", slider=True),
        btn("toggle_bass",
            "\u30d0\u30b9\u30a8\u30af\u30b9"
            "\u30c6\u30f3\u30b7\u30e7\u30f3", 620),
        gap(),
        btn("mode_movie", "\u30e0\u30fc\u30d3\u30fc", 201),
        btn("mode_tv", "\u30c6\u30ec\u30d3", 201),
        btn("mode_music",
            "\u30df\u30e5\u30fc\u30b8\u30c3\u30af", 202),
        btn("mode_sports", "\u30b9\u30dd\u30fc\u30c4", 201),
        btn("mode_game", "\u30b2\u30fc\u30e0", 201),
        btn("mode_stereo", "\u30b9\u30c6\u30ec\u30aa", 202),
        btn("toggle_clear",
            "\u30af\u30ea\u30a2\u30dc\u30a4\u30b9", 306),
        btn("toggle_surround",
            "3D\u30b5\u30e9\u30a6\u30f3\u30c9", 306),
        btn("input_hdmi", "HDMI", 149),
        btn("input_optical", "\u5149", 149),
        btn("input_bluetooth", "Bluetooth", 149),
        btn("input_wifi", "Wi-Fi", 149),
    ]

def list_devices(config):
    # Labels and buttons only; never hosts or secrets.
    devices = [
        {"id": "aircon",
         "label": "\u30a8\u30a2\u30b3\u30f3 \u8d64\u5916\u7dda\u30ea\u30e2\u30b3\u30f3",
         "actions": []},
        {"id": "hue", "label": "smart lighting bridge", "actions": []},
        {"id": "huesync",
         "label": _label(_hue_sync_entry(config), "lighting sync box"),
         # Power toggle is at the top left (Home.qml).
         # Layout, top to bottom (state text in green
        # above the grid): HDMI input buttons (name
        # and connection status inside each button,
        # from the state text), sync start/stop wide
        # button, mode buttons, intensity slider,
        # brightness slider.
        "actions": [
             {"action": "input%d" % n, "label": "HDMI%d" % n,
              "w": 146, "h": 92, "fs": 20}
             for n in (1, 2, 3, 4)
         ] + _actions([
             ("sync_on", "\u540c\u671f\u958b\u59cb", 620),
             ("mode_video", "\u6620\u50cf", 146),
             ("mode_game", "\u30b2\u30fc\u30e0", 146),
             ("mode_music", "\u97f3\u697d", 146),
             ("mode_passthrough", "\u30d1\u30b9\u30b9\u30eb\u30fc", 146),
         ]) + [_stepper("intensity_set", "\u5f37\u3055",
                        0, 3, 1, "intensity",
                        levels=["subtle", "moderate",
                                "high", "intense"],
                        slider=True, h=60),
               _stepper("brightness_set", "\u660e\u308b\u3055",
                        0, 200, 5, "brightness",
                        slider=True)]},
        {"id": "aquos",
         "label": _label(_first(config, "aquos"),
                         "\u30ec\u30b3\u30fc\u30c0\u30fc"),
         # Power is a single toggle button at the top
         # left of the device dropdown (Home.qml), not
         # in this grid; the grid is the full remote.
         "actions": _aquos_actions()},
        {"id": "cdps",
         "label": _label(_first(config, "cdps"), "video switcher"),
         # Power is a single toggle button at the top
         # left of the device dropdown (Home.qml).
         # The video switcher has its own layout in Home.qml (Video
         # Switch dropdown, outputs, record/broadcast
         # toggles, mixer sliders), so no grid actions.
         "actions": []},
    ]
    plugs = _instances(config, "switchbot")
    if not plugs:
        plugs = [{}]
    for i, plug in enumerate(plugs):
        devices.append({
            "id": "switchbot:%d" % i,
            "label": _label(plug, "\u30b9\u30de\u30fc\u30c8\u30d7\u30e9\u30b0"),
            # Power toggle is at the top left (Home.qml).
            "actions": [],
        })
    devices.append({
        "id": "yas109",
        "label": _label(_first(config, "yas109"), "soundbar"),
        # Power toggle lives at the top left of the
        # device dropdown (Home.qml), not in this grid.
        "actions": _yas_actions(),
    })
    return devices


def _err(exc):
    return "error: " + type(exc).__name__


# ---------------- lighting sync box ----------------

CA_SYNC = """-----BEGIN CERTIFICATE-----
MIIBwDCCAWagAwIBAgIBATAKBggqhkjOPQQDAjA2MQswCQYDVQQGEwJOTDEUMBIG
A1UECgwLUGhpbGlwcyBIdWUxETAPBgNVBAMMCHJvb3QtaHNiMCAXDTE3MDEwMTAw
MDAwMFoYDzk5OTkxMjMxMjM1OTU5WjA2MQswCQYDVQQGEwJOTDEUMBIGA1UECgwL
UGhpbGlwcyBIdWUxETAPBgNVBAMMCHJvb3QtaHNiMFkwEwYHKoZIzj0CAQYIKoZI
zj0DAQcDQgAEr9FgOxnsonsrnUZr3C4ggST7YCR9wISvDuwlNdZcAz4HiVCNmAAP
tAnAFDG0U19Rmc4MfRYBMO8GrOHrOkZ7sKNjMGEwHQYDVR0OBBYEFCK+VIWZqp++
DHqmGLWEZHYdH9v7MB8GA1UdIwQYMBaAFCK+VIWZqp++DHqmGLWEZHYdH9v7MA8G
A1UdEwEB/wQFMAMBAf8wDgYDVR0PAQH/BAQDAgGGMAoGCCqGSM49BAMCA0gAMEUC
IAFDI0Q4IOPxV7cY4wSVOJAn4y5AdZwrItJ1XuNpmCltAiEA5c6wcu6qmF596uyA
r7xLnr3/F5zJxrE3AyLD4t+5oKs=
-----END CERTIFICATE-----
"""


def _hue_sync_entry(config):
    # home control app hue list entry type "sync", resolved
    # through the device_instances hue entry when present.
    hue = config.get("hue") if isinstance(config, dict) else None
    entries = []
    if isinstance(hue, list):
        entries = [d for d in hue if isinstance(d, dict)
                   and str(d.get("type") or "") == "sync"]
    if not entries:
        return {}
    for inst in _instances(config, "hue"):
        for dev in entries:
            if str(dev.get("id") or "") == str(inst.get("hue_id") or ""):
                merged = dict(dev)
                merged["_name"] = inst.get("_name") or dev.get("name") or ""
                return merged
    return entries[0]


def _sync_ctx():
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_REQUIRED
    strict = getattr(ssl, "VERIFY_X509_STRICT", 0)
    if strict:
        ctx.verify_flags &= ~strict
    ctx.load_verify_locations(cadata=CA_SYNC)
    return ctx


def _sync_request(config, method, path, payload=None):
    entry = _hue_sync_entry(config)
    ip = str(entry.get("ip") or entry.get("host") or "").strip()
    token = str(entry.get("token") or "").strip()
    if not ip or not token or ip.startswith("<") or token.startswith("<"):
        raise ValueError("not set")
    conn = http.client.HTTPSConnection(ip, 443, timeout=6,
                                       context=_sync_ctx())
    try:
        conn.connect()
        identity = str(entry.get("identity") or "").upper()
        match = re.search(r"[0-9A-F]{12}$", identity)
        if match:
            cn = ""
            for rdn in conn.sock.getpeercert().get("subject", ()):
                for k, v in rdn:
                    if k == "commonName":
                        cn = str(v).upper()
            if cn != match.group(0):
                raise ValueError("identity mismatch")
        body = None if payload is None else json.dumps(payload).encode()
        headers = {"Accept": "application/json",
                   "Authorization": "Bearer " + token}
        if body is not None:
            headers["Content-Type"] = "application/json"
        conn.request(method, path, body=body, headers=headers)
        resp = conn.getresponse()
        raw = resp.read(1048576)
        if resp.status >= 400:
            raise ValueError("HTTP %d" % resp.status)
        return json.loads(raw.decode()) if raw else {}
    finally:
        conn.close()


_SYNC_LEVELS = ["subtle", "moderate", "high", "intense"]


def _sync_state(config):
    data = _sync_request(config, "GET", "/api/v1")
    ex = data.get("execution") or {}
    mode = str(ex.get("mode") or "?")
    text = mode
    if ex.get("syncActive"):
        text += " \u540c\u671f\u4e2d"
    if ex.get("hdmiSource"):
        text += " " + str(ex["hdmiSource"])
    # Intensity of the current sync mode, or of the
    # last sync mode while passthrough/powersave, so
    # the stepper row always has a starting value.
    imode = mode
    if imode not in ("video", "game", "music"):
        imode = str(ex.get("lastSyncMode") or "")
    sub = ex.get(imode) if isinstance(ex.get(imode), dict) else {}
    if sub.get("intensity") in _SYNC_LEVELS:
        text += " intensity " + str(sub["intensity"])
    if isinstance(ex.get("brightness"), (int, float)):
        text += " brightness %d" % int(ex["brightness"])
    # Input user names and connection status for the
    # input buttons, as "|inputN=name|status" tokens
    # after the display part (Home.qml hides them
    # from the green state line and puts them inside
    # each HDMI button). Names are sanitized so the
    # token delimiters cannot appear inside them.
    hdmi = data.get("hdmi") or {}
    for n in (1, 2, 3, 4):
        info = hdmi.get("input%d" % n)
        info = info if isinstance(info, dict) else {}
        name = str(info.get("name") or "").strip()
        name = name.replace("|", " ").replace("\n", " ")
        status = str(info.get("status") or "").strip()
        status = status.replace("|", " ").replace("\n", " ")
        text += " |input%d=%s|%s" % (n, name, status)
    return text


def _sync_control(config, action):
    if action == "power_off":
        payload = {"mode": "powersave"}
    elif action == "power_on":
        # Power on only: passthrough, do not start sync.
        # Sync starts only from sync_on / mode buttons.
        payload = {"mode": "passthrough"}
    elif action == "sync_on":
        payload = {"syncActive": True}
    elif action == "sync_off":
        # Stop syncing but keep power/input: passthrough.
        # sync_on resumes the last sync mode afterwards.
        payload = {"mode": "passthrough"}
    elif action.startswith("mode_"):
        payload = {"mode": action[5:]}
    elif action.startswith("input"):
        payload = {"hdmiSource": action}
    elif action.startswith("brightness_set_"):
        # Brightness slider release: 0..200 on the
        # wire (home control app range).
        try:
            value = int(float(action[len("brightness_set_"):]))
        except (TypeError, ValueError):
            return "error: bad brightness"
        payload = {"brightness": max(0, min(200, value))}
    elif action.startswith("intensity_set_"):
        # Stepper row send: -/+ only changed the
        # pending value on screen; this transmits it.
        cur = action[len("intensity_set_"):]
        if cur not in _SYNC_LEVELS:
            return "error: unknown action"
        data = _sync_request(config, "GET", "/api/v1")
        ex = data.get("execution") or {}
        mode = str(ex.get("mode") or "")
        if mode not in ("video", "game", "music"):
            return "error: not syncing"
        payload = {mode: {"intensity": cur}}
    else:
        return "error: unknown action"
    _sync_request(config, "PUT", "/api/v1/execution", payload)
    return "ok"


# ---------------- recorder ----------------
# Raw TCP, fixed 8-byte commands + CR. The recorder
# allows one session, so the socket is held only
# while the recorder screen is shown: Home.qml reports
# screen moves via aquos_session(), connecting when
# the recorder screen appears and FIN-closing when it
# is left (another device selected, or the device
# page closed), so other controllers can connect in
# between. Reconnects after a failed connect are at
# least 45s apart. Close with FIN, never RST.

_aquos_lock = threading.Lock()
_aquos_sock = None
_aquos_host = ""
_aquos_last_fail = 0.0
_aquos_power = None
# True while the recorder screen is shown. Defaults to
# True so a state load that arrives without a prior
# session report still connects;
# aquos_session(False) on leaving the screen stops
# late state/control requests from reconnecting.
_aquos_wanted = True

# Command codes ported from the user's home control app
# recorder protocol table (native/protocol.py there).
_recorder_COMMANDS = {
    "power_on": "POWR1   ",
    "power_off": "POWR0   ",
    "ch_digi": "RCKY5D  ",
    "ch_bs": "RCKYDD  ",
    "ch_cs": "RCKY3D  ",
    "ch_skp": "RCKY7C  ",
    "info": "RCKYB9  ",
    "guide": "RCKY2B  ",
    "list": "RCKY1C  ",
    "data": "RCKYF9  ",
    "exit": "DEXT    ",
    "disp": "DDSP    ",
    "blue": "RCKY55  ",
    "red": "RCKYD5  ",
    "green": "RCKY35  ",
    "yellow": "RCKYB5  ",
    "popup": "DPMN    ",
    "home": "RCKYA5  ",
    "media": "RCKYFE  ",
    "rew": "DREV    ",
    "ff": "DFWD    ",
    "prev": "DSKB    ",
    "next": "DSKF    ",
    "back10": "DRPL    ",
    "stop": "DSTP    ",
    "fwd30": "DSKS    ",
    "audio": "DAUD    ",
    "rec": "RCKYC1  ",
    "recstop": "RCKY03  ",
    "back": "DRET    ",
    "enter": "DENT    ",
    "up": "DUPK    ",
    "down": "DDWN    ",
    "left": "DLFT    ",
    "right": "DRGT    ",
    "play": "DPLY    ",
    "pause": "DPUS    ",
}


def _burst_read(sock, idle, maximum):
    sock.settimeout(idle)
    data = b""
    deadline = time.time() + maximum
    while time.time() < deadline:
        try:
            chunk = sock.recv(4096)
        except socket.timeout:
            break
        if not chunk:
            break
        data += chunk
    return data


def _fin_close(sock, drain=0.25, after_drain=0.2):
    # Close without ever sending RST (ported from the
    # user's home control app _graceful_close). Closing with
    # unread received data makes the OS send RST instead
    # of FIN, and the recorder then refuses reconnects.
    # So: drain unread data, shutdown(SHUT_WR) to send
    # FIN, drain the rest, only then close.
    if sock is None:
        return
    try:
        sock.setblocking(False)
    except OSError:
        pass
    deadline = time.monotonic() + drain
    while True:
        try:
            if not sock.recv(4096):
                break
        except (BlockingIOError, socket.timeout):
            if time.monotonic() >= deadline:
                break
            time.sleep(min(0.02,
                           max(0.0, deadline - time.monotonic())))
        except OSError:
            break
        if time.monotonic() >= deadline:
            break
    try:
        sock.shutdown(socket.SHUT_WR)
    except OSError:
        pass
    try:
        sock.settimeout(after_drain)
    except OSError:
        pass
    deadline = time.monotonic() + after_drain
    while True:
        try:
            if not sock.recv(4096):
                break
        except (socket.timeout, BlockingIOError):
            break
        except OSError:
            break
        if time.monotonic() >= deadline:
            break
    try:
        sock.close()
    except OSError:
        pass


def _aquos_close():
    global _aquos_sock
    sock, _aquos_sock = _aquos_sock, None
    _fin_close(sock)


atexit.register(_aquos_close)


def aquos_close():
    # Public: muse-button calls this on SIGTERM so the
    # recorder session ends with FIN, not RST, when
    # run-home.sh stops the old process.
    global _aquos_wanted
    _aquos_wanted = False
    with _aquos_lock:
        _aquos_close()


def aquos_session(on):
    # Public: Home.qml reports screen moves. on=True
    # when the recorder screen appears (the state load
    # right after it makes the actual connection);
    # on=False when it is left, which FIN-closes the
    # session. _aquos_wanted is cleared before taking
    # the lock so an in-progress power poll stops and
    # queued state/control requests do not reconnect
    # after the close.
    global _aquos_wanted
    _aquos_wanted = bool(on)
    if not on:
        with _aquos_lock:
            _aquos_close()
    return "ok"


def _aquos_connect(config):
    global _aquos_sock, _aquos_host, _aquos_last_fail
    entry = _first(config, "aquos")
    if not entry and isinstance(config.get("aquos"), dict):
        entry = config["aquos"]
    host = str(entry.get("host") or entry.get("ip") or "").strip()
    if not host or host.startswith("<"):
        raise ValueError("not set")
    if _aquos_sock is not None and _aquos_host == host:
        return _aquos_sock
    _aquos_close()
    if time.time() - _aquos_last_fail < 45 and _aquos_last_fail:
        raise ValueError("reconnect wait")
    try:
        port = int(entry.get("port") or 10002)
    except (TypeError, ValueError):
        port = 10002
    sock = socket.create_connection((host, port), timeout=5)
    try:
        if not _burst_read(sock, 0.35, 1.5):
            raise ValueError("no prompt")
        sock.sendall((str(entry.get("user") or "") + "\n").encode())
        _burst_read(sock, 0.35, 1.5)
        sock.sendall((str(entry.get("pass") or "") + "\n").encode())
        resp = _burst_read(sock, 0.45, 2.0).decode(
            "ascii", "replace").upper()
        if resp and ("NG" in resp or "ERR" in resp):
            raise ValueError("login failed")
    except Exception:
        _aquos_last_fail = time.time()
        _fin_close(sock)
        raise
    _aquos_sock, _aquos_host = sock, host
    return sock


def _aquos_send(config, command):
    sock = _aquos_connect(config)
    try:
        sock.sendall(command.encode("ascii") + b"\r")
        return _burst_read(sock, 0.22, 1.5)
    except Exception:
        _aquos_close()
        raise


def _parse_power(raw):
    text = raw.decode("ascii", "replace").strip()
    if text[:1] == "1":
        return True
    if text[:1] == "0":
        return False
    low = text.lower()
    if "off" in low or "standby" in low:
        return False
    if "on" in low:
        return True
    return None


def _aquos_state(config):
    global _aquos_power
    with _aquos_lock:
        if not _aquos_wanted:
            # Screen already left; do not reconnect.
            # Report it as an error (not "") so a
            # screen that is still shown (TV page)
            # can tell disconnected from connected
            # and retry; late loads on screens
            # already left are discarded by Home.qml.
            return "error: disconnected"
        power = _parse_power(_aquos_send(config, "POWR2   "))
        if power is not None:
            _aquos_power = power
        if _aquos_power is None:
            return "\u96fb\u6e90\u72b6\u614b\u4e0d\u660e"
        return ON if _aquos_power else OFF


def _aquos_control(config, action):
    global _aquos_power
    command = _recorder_COMMANDS.get(action)
    if not command:
        return "error: unknown action"
    with _aquos_lock:
        if not _aquos_wanted:
            return "error: disconnected"
        _aquos_send(config, command)
        if action in ("power_on", "power_off"):
            want = action == "power_on"
            for _ in range(8):
                if not _aquos_wanted:
                    break
                time.sleep(2)
                power = _parse_power(_aquos_send(config, "POWR2   "))
                if power is not None:
                    _aquos_power = power
                if _aquos_power == want:
                    break
    return "ok"


# ---------------- video switcher ----------------

_cdps_login_at = {}


def _cdps_entry(config):
    entry = _first(config, "cdps")
    host = str(entry.get("host") or "").strip()
    if not host or host.startswith("<"):
        raise ValueError("not set")
    return entry, host


def _cdps_call(config, path, payload, write=False):
    entry, host = _cdps_entry(config)
    auth = base64.b64encode(
        ("%s:%s" % (entry.get("user") or "",
                    entry.get("pass") or "")).encode()).decode()
    headers = {
        "Content-Type": "application/json;" if write
                        else "application/json",
        "Authorization": "Basic " + auth,
        "Cookie": "auth=" + auth,
        "X-Requested-With": "XMLHttpRequest",
        "Connection": "close",
    }
    try:
        port = int(entry.get("port") or 80)
    except (TypeError, ValueError):
        port = 80
    base = "http://%s:%d" % (host, port)
    if time.time() - _cdps_login_at.get(host, 0) > 120:
        req = urllib.request.Request(
            base + "/cgi-bin/login.cgi?ssid=" + auth,
            data=b"", method="POST", headers=headers)
        with urllib.request.urlopen(req, timeout=5) as resp:
            data = json.loads(resp.read().decode())
        if data.get("status") != 0:
            raise ValueError("login failed")
        _cdps_login_at[host] = time.time()
    body = json.dumps(payload).encode()
    req = urllib.request.Request(base + path, data=body,
                                 method="POST", headers=headers)
    with urllib.request.urlopen(req, timeout=5) as resp:
        return json.loads(resp.read().decode())


def _cdps_config(config):
    data = _cdps_call(config, "/cgi-bin/config.cgi", {"getConfig": {}})
    cfg = data.get("config") if isinstance(data.get("config"), dict) \
        else data
    return cfg if isinstance(cfg, dict) else {}


def _cdps_set(config, patch):
    data = _cdps_call(config, "/cgi-bin/config.cgi",
                      {"setConfig": patch}, write=True)
    if data.get("status") not in (200, 0, None):
        raise ValueError("HTTP %s" % data.get("status"))
    return "ok"


def _dig(obj, *keys):
    for key in keys:
        if not isinstance(obj, dict):
            return None
        obj = obj.get(key)
    return obj


def _cdps_mixer(cfg):
    # Ported from home control app cdps_protocol.mixer():
    # gains are -80..20 on the wire, shown as 0..100.
    mx = _dig(cfg, "audio", "audProcess", "audioMixer1")
    if not isinstance(mx, dict):
        return None
    src = mx.get("mixerSource")
    if not isinstance(src, list) or len(src) < 2:
        return None
    hdmi = next((x for x in src if isinstance(x, dict)
                 and x.get("interface") == "hdmiIn1"), src[0])
    line = next((x for x in src if isinstance(x, dict)
                 and x.get("interface") == "analogIn1"), src[1])
    gains = [hdmi.get("gain") if isinstance(hdmi, dict) else None,
             line.get("gain") if isinstance(line, dict) else None,
             mx.get("mixerGain")]
    if not all(isinstance(v, (int, float)) for v in gains):
        return None
    if not isinstance(mx.get("enabled"), bool):
        return None
    return {"enabled": mx["enabled"],
            "lineIn": int(round(gains[1] + 80)),
            "hdmiIn": int(round(gains[0] + 80)),
            "out": int(round(gains[2] + 80))}


def _cdps_state(config):
    # JSON for the dedicated video switcher layout in Home.qml.
    # Output lines match home control app: output name plus
    # Connected/Unconnected from the status connect flag.
    cfg = _cdps_config(config)
    st = _cdps_call(config, "/cgi-bin/status.cgi",
                    {"getStatus": {}})
    if isinstance(st.get("status"), dict):
        st = st["status"]
    if not isinstance(st, dict):
        st = {}
    out_a = _dig(cfg, "video", "vidOut", "hdmiOut",
                 "hdmiOutA") or {}
    out_b = _dig(cfg, "video", "vidOut", "hdmiOut",
                 "hdmiOutB") or {}
    src = out_b.get("videoSrc")
    if src is None:
        src = out_a.get("videoSrc")

    def output(cfg_out, key):
        name = str(cfg_out.get("name") or "").strip()
        conn = _dig(st, "video", "vidOut", "hdmiOut", key,
                    "connect")
        text = name
        if isinstance(conn, bool):
            text = (text + " " if text else "") + \
                ("(Connected)" if conn else "(Unconnected)")
        return text or "?"

    record_state = _dig(st, "record", "recordState")
    if record_state in ("on", "off"):
        record = record_state == "on"
    elif isinstance(_dig(cfg, "record", "enabled"), bool):
        record = _dig(cfg, "record", "enabled")
    else:
        record = None
    broadcast = _dig(st, "network", "live", "isBroadcast")
    mixer = _cdps_mixer(cfg)
    return json.dumps({
        "power": _dig(cfg, "system", "powerStatus") or "?",
        "input": {1: "HDMI", 2: "VGA"}.get(src, "?"),
        "hdmiOutput": output(out_a, "hdmiOutA"),
        "ethernetOutput": output(out_b, "hdmiOutB"),
        "record": record,
        "broadcast": broadcast if isinstance(broadcast, bool)
                     else None,
        "mixer": mixer,
        "mixerAvailable": src == 1,
    }, ensure_ascii=True)


def _cdps_control(config, action):
    if action in ("power_on", "power_off"):
        return _cdps_set(config, {"system": {"powerStatus":
                          "On" if action == "power_on" else "Standby"}})
    if action in ("input_hdmi", "input_vga"):
        src = 1 if action == "input_hdmi" else 2
        out = {"videoSrc": src, "pattern": {"enabled": False}}
        return _cdps_set(config, {"video": {"vidOut": {"hdmiOut": {
            "hdmiOutA": out, "hdmiOutB": dict(out)}}}})
    if action in ("record_on", "record_off"):
        return _cdps_set(config, {"record": {
            "enabled": action == "record_on"}})
    if action in ("broadcast_on", "broadcast_off"):
        _cdps_call(config, "/cgi-bin/status.cgi",
                   {"setStatus": {"network": {"live": {
                       "isBroadcast":
                           action == "broadcast_on"}}}},
                   write=True)
        return "ok"
    if action in ("mixer_on", "mixer_off"):
        return _cdps_set(config, {"audio": {"audProcess": {
            "audioMixer1": {"enabled": action == "mixer_on"}}}})
    for prefix, key in (("mixer_line_", "lineIn"),
                        ("mixer_hdmi_", "hdmiIn"),
                        ("mixer_out_", "out")):
        if action.startswith(prefix):
            try:
                value = int(float(action[len(prefix):]))
            except (TypeError, ValueError):
                return "error: bad volume"
            value = max(0, min(100, value))
            if key == "out":
                patch = {"mixerGain": value - 80}
            else:
                # mixerSource carries both gains; keep
                # the other one as currently set.
                mixer = _cdps_mixer(_cdps_config(config))
                if mixer is None:
                    return "error: mixer unavailable"
                line = value if key == "lineIn" else mixer["lineIn"]
                hdmi = value if key == "hdmiIn" else mixer["hdmiIn"]
                patch = {"mixerSource": [
                    {"interface": "hdmiIn1", "gain": hdmi - 80},
                    {"interface": "analogIn1", "gain": line - 80}]}
            return _cdps_set(config, {"audio": {"audProcess": {
                "audioMixer1": patch}}})
    return "error: unknown action"

# ---------------- smart plug ----------------

def _switchbot_call(config, method, path, payload=None):
    shared = config.get("switchbot") if isinstance(config, dict) else None
    shared = shared if isinstance(shared, dict) else {}
    token = str(shared.get("token") or "").strip()
    secret = str(shared.get("secret") or "").strip()
    if not token or not secret or token.startswith("<"):
        raise ValueError("not set")
    stamp = str(int(time.time() * 1000))
    nonce = str(uuid.uuid4())
    sign = base64.b64encode(hmac.new(
        secret.encode(), (token + stamp + nonce).encode(),
        hashlib.sha256).digest()).decode()
    headers = {
        "Authorization": token,
        "sign": sign,
        "t": stamp,
        "nonce": nonce,
        "Content-Type": "application/json; charset=utf8",
        "Accept": "application/json",
    }
    body = None if payload is None else json.dumps(payload).encode()
    req = urllib.request.Request(
        "https://api.switch-bot.com" + path, data=body,
        method=method, headers=headers)
    ctx = None
    ca = "/userdata/musegadget-bundle/qingping-ca-certificates.crt"
    if os.path.exists(ca):
        ctx = ssl.create_default_context(cafile=ca)
    with urllib.request.urlopen(req, timeout=15, context=ctx) as resp:
        data = json.loads(resp.read().decode())
    if data.get("statusCode") not in (100, 0, None):
        raise ValueError("statusCode %s" % data.get("statusCode"))
    return data.get("body") or {}


def _plug(config, index):
    plugs = _instances(config, "switchbot")
    if not 0 <= index < len(plugs):
        raise ValueError("not set")
    device_id = str(plugs[index].get("device_id") or "").strip()
    if not device_id or device_id.startswith("<"):
        raise ValueError("not set")
    return device_id


def _switchbot_state(config, index):
    device_id = _plug(config, index)
    body = _switchbot_call(
        config, "GET",
        "/v1.1/devices/%s/status" % urllib.parse.quote(device_id, safe=""))
    # One status per line: the plug page has only the
    # ON/OFF buttons, so vertical space is free. First
    # line stays plain ON/OFF (control confirm checks
    # startswith). electricCurrent is mA and
    # electricityOfDay is minutes of use today.
    lines = [str(body.get("power") or "?").upper()]
    if body.get("weight") is not None:
        lines.append("\u6d88\u8cbb\u96fb\u529b: %s W"
                     % body["weight"])
    if body.get("voltage") is not None:
        lines.append("\u96fb\u5727: %s V" % body["voltage"])
    if body.get("electricCurrent") is not None:
        lines.append("\u6d88\u8cbb\u96fb\u6d41: %s mA"
                     % body["electricCurrent"])
    if body.get("electricityOfDay") is not None:
        lines.append(
            "\u672c\u65e5\u4f7f\u7528\u6642\u9593: %s \u5206"
            % body["electricityOfDay"])
    if body.get("version"):
        lines.append("version: %s" % body["version"])
    return "\n".join(lines)


def _switchbot_control(config, index, action):
    if action not in ("on", "off"):
        return "error: unknown action"
    device_id = _plug(config, index)
    _switchbot_call(
        config, "POST",
        "/v1.1/devices/%s/commands" % urllib.parse.quote(device_id,
                                                          safe=""),
        {"command": "turnOn" if action == "on" else "turnOff",
         "parameter": "default", "commandType": "command"})
    for _ in range(3):
        time.sleep(1)
        try:
            if _switchbot_state(config, index).startswith(action.upper()):
                return "ok"
        except Exception:
            pass
    return "ok (unconfirmed)"


# ---------------- soundbar ----------------
# HTTPS with a client certificate. The cert file is a
# credential: it lives only on the device at
# /userdata/qingping-home/yas-client.pem and is never
# bundled in the distribution zip.

YAS_CERT = "/userdata/qingping-home/yas-client.pem"


def _yas_call(config, command):
    entry = _first(config, "yas109")
    host = str(entry.get("host") or "").strip()
    if not host or host.startswith("<"):
        raise ValueError("not set")
    if not os.path.exists(YAS_CERT):
        raise ValueError("client cert missing")
    try:
        port = int(entry.get("port") or 443)
    except (TypeError, ValueError):
        port = 443
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    ctx.load_cert_chain(YAS_CERT)
    url = "https://%s:%d/httpapi.asp?command=%s" % (
        host, port, urllib.parse.quote(command, safe=":%,{}[]"))
    req = urllib.request.Request(url, headers={"Connection": "close"})
    with urllib.request.urlopen(req, timeout=6, context=ctx) as resp:
        raw = resp.read(65536).decode("utf-8", "replace").strip()
    if not raw or raw == "OK":
        return {}
    try:
        return json.loads(raw)
    except ValueError:
        return {"_text": raw}


def _yas_set(config, key, value):
    payload = json.dumps({key: str(value)})
    return _yas_call(config, "YAMAHA_DATA_SET:"
                     + urllib.parse.quote(payload, safe=""))


def _truth(value):
    return str(value).lower() in ("1", "true")


def _yas_state(config):
    ex = _yas_call(config, "getStatusEx")
    try:
        snd = _yas_call(config, "YAMAHA_DATA_GET")
    except Exception:
        snd = {}
    try:
        player = _yas_call(config, "getPlayerStatus")
    except Exception:
        player = {}
    modes = {"-1": "Idle", "0": "Idle", "99": "Idle", "4": "Optical",
             "10": "Network", "31": "Spotify", "40": "AUX",
             "41": "Bluetooth", "43": "Optical", "49": "HDMI"}
    # home control app prefers getPlayerStatus mode; the
    # getStatusEx mode can read Idle while an input is
    # still selected, which lost the input highlight.
    raw_mode = player.get("mode")
    if raw_mode is None or str(raw_mode) in ("", "-1", "0", "99"):
        raw_mode = ex.get("mode")
    mode = str(raw_mode if raw_mode is not None else "?")
    vol = ex.get("vol")
    if vol is None:
        vol = snd.get("Master volume", "?")
    power = snd.get("power saving")
    text = ON if _truth(power) else OFF
    if mode != "?":
        text += " " + modes.get(mode, "Mode " + mode)
    text += " vol %s" % vol
    if snd.get("subwoofer volume") is not None:
        text += " sub %s" % snd["subwoofer volume"]
    if _truth(snd.get("mute")) or _truth(ex.get("mute")):
        text += " mute"
    if snd.get("sound program"):
        text += " " + str(snd["sound program"])
    # Toggle markers Home.qml highlights from.
    if _truth(snd.get("bass extension")):
        text += " bass"
    if _truth(snd.get("clear voice")):
        text += " clear"
    if _truth(snd.get("3D surround")):
        text += " 3d"
    # Explicit selected-input marker Home.qml highlights
    # from (stripped from the state line there), so the
    # highlight does not depend on the display label.
    in_key = {"49": "hdmi", "43": "optical", "4": "optical",
              "41": "bluetooth", "10": "wifi"}.get(mode)
    if in_key:
        text += " |in=" + in_key
    return text


def _yas_control(config, action):
    if action in ("power_on", "power_off"):
        # home control app executable code: "1" = on, "0" = standby.
        _yas_set(config, "power saving",
                 "1" if action == "power_on" else "0")
    elif action.startswith("vol_set_"):
        # Stepper row send: absolute volume value.
        try:
            vol = int(float(action[len("vol_set_"):]))
        except (TypeError, ValueError):
            return "error: bad volume"
        vol = max(0, min(100, vol))
        _yas_call(config, "setPlayerCmd:vol:%d" % vol)
    elif action.startswith("sub_set_"):
        # Stepper row send: absolute subwoofer value.
        try:
            sub = int(float(action[len("sub_set_"):]))
        except (TypeError, ValueError):
            return "error: bad subwoofer"
        sub = max(-4, min(4, sub))
        _yas_set(config, "subwoofer volume", sub)
    elif action == "mute":
        snd = _yas_call(config, "YAMAHA_DATA_GET")
        _yas_set(config, "mute", "0" if _truth(snd.get("mute")) else "1")
    elif action.startswith("input_"):
        wire = {"input_hdmi": "HDMI", "input_optical": "optical",
                "input_bluetooth": "bluetooth",
                "input_wifi": "wifi"}[action]
        _yas_call(config, "setPlayerCmd:switchmode:" + wire)
    elif action in ("toggle_bass", "toggle_clear",
                    "toggle_surround"):
        key = {"toggle_bass": "bass extension",
               "toggle_clear": "clear voice",
               "toggle_surround": "3D surround"}[action]
        snd = _yas_call(config, "YAMAHA_DATA_GET")
        _yas_set(config, key,
                 "0" if _truth(snd.get(key)) else "1")
    elif action.startswith("mode_"):
        program = {"mode_movie": "movie",
                   "mode_tv": "tv program",
                   "mode_music": "music",
                   "mode_sports": "sports",
                   "mode_game": "game",
                   "mode_stereo": "stereo"}.get(action)
        if program is None:
            return "error: unknown action"
        _yas_set(config, "sound program", program)
    else:
        return "error: unknown action"
    return "ok"


# ---------------- dispatch ----------------

def state(config, device_id):
    try:
        if device_id == "huesync":
            return _sync_state(config)
        if device_id == "aquos":
            return _aquos_state(config)
        if device_id == "cdps":
            return _cdps_state(config)
        if device_id.startswith("switchbot:"):
            return _switchbot_state(config, int(device_id.split(":")[1]))
        if device_id == "yas109":
            return _yas_state(config)
        return ""
    except ValueError as exc:
        return "error: " + str(exc)
    except Exception as exc:
        return _err(exc)


def control(config, device_id, action):
    try:
        if device_id == "huesync":
            return _sync_control(config, action)
        if device_id == "aquos":
            return _aquos_control(config, action)
        if device_id == "cdps":
            return _cdps_control(config, action)
        if device_id.startswith("switchbot:"):
            return _switchbot_control(
                config, int(device_id.split(":")[1]), action)
        if device_id == "yas109":
            return _yas_control(config, action)
        return "error: unknown device"
    except ValueError as exc:
        return "error: " + str(exc)
    except Exception as exc:
        return _err(exc)
