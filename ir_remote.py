# IR remote blaster aircon control, ported from home control app
# Device/homelink (native/server.py, instance_session.py, aircon.py,
# an earlier prototype). Stdlib only. Credentials come from credentials.json on
# the device; nothing is sent anywhere except the vendor cloud API.
import base64
import gzip
import json
import os
import re
import ssl
import urllib.error
import urllib.request
import uuid
from collections import Counter
from functools import lru_cache

BASE = "https://elife-api.aiscloud.linkjapan.co.jp"
APP_NAME = "HomeLink"
LICENSE = "<set-your-own-app-license>"
PID_SEND = "000000000000000000000000c3050100"
STATE_PATH = "/userdata/qingping-home/aircon-state.json"
CAPTURES_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                             "ir-captures.json.gz")
CA_FILE = "/userdata/musegadget-bundle/qingping-ca-certificates.crt"

MODES = {"Cool": 3, "Dry": 5, "Heat": 6, "Auto": 14, "Fan": 1}
FANS = {"Min": 1, "Low": 2, "Mid": 3, "High": 4, "Max": 6, "Auto": 5}
TEMP_MIN = 16
TEMP_MAX = 32
BUTTON_CODES = {None: 0x13, "fan": 0x42, "temp_down": 0x43,
                "temp_up": 0x44, "swing": 0x81, "timer": 0x22,
                "timer_clear": 0x22}
BASE_FRAME = (
    0x01, 0x10, 0x00, 0x40, 0xBF, 0xFF, 0x00, 0xCC, 0x33, 0x92, 0x6D,
    0x44, 0xBB, 0x60, 0x9F, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF,
    0x00, 0xFF, 0x00, 0xFF, 0x53, 0xAC, 0xF1, 0x0E, 0x00, 0xFF,
    0x00, 0xFF, 0x80, 0x7F, 0x03, 0xFC, 0x01, 0xFE, 0x88, 0x77,
    0x00, 0xFF, 0x00, 0xFF, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF,
    0x00,
)
DEFAULT_STATE = {"power": False, "mode": "Cool", "temperature": 24,
                 "fan": "Auto", "saveMode": False,
                 "internalClean": False, "timer": None}

_token = [None]
_target = [None]


class IrRemoteError(Exception):
    pass


def _ssl_context():
    if os.path.exists(CA_FILE):
        return ssl.create_default_context(cafile=CA_FILE)
    return ssl.create_default_context()


def _http(method, path, body=None, token=None, timeout=25.0):
    data = None if body is None else json.dumps(body).encode("utf-8")
    headers = {"Accept": "application/json",
               "Content-Type": "application/json"}
    if token:
        headers["Authorization"] = "Bearer " + token
    req = urllib.request.Request(BASE + path, data=data, method=method,
                                 headers=headers)
    try:
        with urllib.request.urlopen(req, timeout=timeout,
                                    context=_ssl_context()) as resp:
            raw = resp.read().decode("utf-8", "replace")
    except urllib.error.HTTPError as exc:
        raise IrRemoteError("HTTP %d" % exc.code) from None
    except Exception as exc:
        raise IrRemoteError(type(exc).__name__) from None
    try:
        return json.loads(raw)
    except ValueError:
        return {"raw": raw}


def _login(cfg):
    res = _http("POST", "/api/elife/account/login",
                {"email": cfg["email"], "password": cfg["password"],
                 "app": APP_NAME})
    token = None
    if isinstance(res, dict):
        token = res.get("token") or res.get("accessToken")
    if not token:
        raise IrRemoteError("login failed")
    _token[0] = token
    return token


def _api(cfg, method, path, body=None, retry=True):
    token = _token[0] or _login(cfg)
    try:
        return _http(method, path, body, token)
    except IrRemoteError as exc:
        if retry and "HTTP 401" in str(exc):
            return _http(method, path, body, _login(cfg))
        raise


def _extra(row):
    value = row.get("extraInfo") or {}
    if isinstance(value, str):
        try:
            value = json.loads(value)
        except ValueError:
            value = {}
    return value if isinstance(value, dict) else {}


def _eligible(row):
    return isinstance(row, dict) and (
        "EZCON" in str(row.get("name") or "").upper()
        or str(row.get("devtype") or "").lower() in ("24712", "0x60e8"))


def _find_target(cfg):
    if _target[0]:
        return _target[0]
    family_id = str(cfg.get("familyId") or "").strip()
    if not family_id:
        families = []
        for path in ("/api/elife/family/", "/api/elife/family"):
            try:
                res = _api(cfg, "GET", path)
            except IrRemoteError:
                continue
            arr = res if isinstance(res, list) else (
                res.get("families") or res.get("familyList") or [])
            families = [f for f in arr
                        if isinstance(f, dict) and f.get("id")]
            if families:
                break
        if not families:
            raise IrRemoteError("family not found (check email/password)")
        family_id = families[0]["id"]
    res = _api(cfg, "GET", "/api/elife/device?familyId=" + str(family_id))
    rows = res if isinstance(res, list) else []
    if not rows and isinstance(res, dict):
        for key in ("devices", "data", "items", "list"):
            if isinstance(res.get(key), list):
                rows = res[key]
                break
    wanted_did = str(cfg.get("did") or "").strip()
    candidates = [r for r in rows if _eligible(r) and r.get("did")]
    if wanted_did:
        candidates = [r for r in candidates if r.get("did") == wanted_did]
    if not candidates:
        raise IrRemoteError("IR blaster not found")
    if len(candidates) != 1:
        raise IrRemoteError("multiple IR blasters found; set aircon.did")
    row = candidates[0]
    extra = _extra(row)
    key, mac, pid = extra.get("key"), extra.get("mac"), row.get("pid")
    if not all(isinstance(x, str) and x.strip() for x in (key, mac, pid)):
        raise IrRemoteError("IR blaster key/mac/pid not found")
    _target[0] = {"did": row["did"], "pid": pid, "mac": mac, "key": key,
                  "lanaddr": extra.get("lanaddr") or ""}
    return _target[0]


def _directive(target, code, function):
    dev = {"aeskey": target["key"], "did": target["did"],
           "mac": target["mac"], "id": 1, "key": target["key"],
           "lanaddr": target["lanaddr"], "pid": target["pid"]}
    ir = {"ircodeid": "",
          "ircodedata": {"functionList": [
              {"code": code, "function": function, "name": ""}]}}
    cookie = {"device": dev, "ircode": ir}
    encoded = base64.b64encode(
        json.dumps(cookie, separators=(",", ":")).encode()).decode()
    paired = {"did": target["did"], "pid": PID_SEND,
              "mac": target["mac"], "cookie": encoded}
    return {"directive": {
        "header": {"namespace": "DNA.CustomFunctionControl",
                   "name": "IrcodeFunction", "interfaceVersion": "2",
                   "messageId": str(uuid.uuid4())},
        "endpoint": {"devicePairedInfo": paired,
                     "endpointId": target["did"], "cookie": {}},
        "payload": {"function": function}}}


def _send(cfg, code, function="power"):
    target = _find_target(cfg)
    path = "/api/elife/broadlink/opencontrol?license=" + LICENSE
    res = _api(cfg, "POST", path, _directive(target, code, function))
    name = ""
    if isinstance(res, dict):
        event = res.get("event")
        if isinstance(event, dict):
            header = event.get("header")
            if isinstance(header, dict):
                name = header.get("name") or ""
    if name != "Response" and function != "power":
        res = _api(cfg, "POST", path, _directive(target, code, "power"))
        event = res.get("event") if isinstance(res, dict) else None
        header = event.get("header") if isinstance(event, dict) else None
        name = header.get("name") if isinstance(header, dict) else ""
    if name != "Response":
        raise IrRemoteError("cloud rejected IR send (%s)" % (name or "no reply"))


# --- IR frame generation ---

def _state_key(state):
    temp_key = None if state["mode"] == "Fan" else state["temperature"]
    timer = state.get("timer")
    timer_key = None if timer is None else (timer["kind"], timer["minutes"])
    return (state["power"], state["mode"], temp_key, state["fan"],
            state["saveMode"], state["internalClean"], timer_key)


def _packet_is_valid(code):
    if not isinstance(code, str) or len(code) != 1728:
        return False
    if not re.fullmatch(r"[0-9a-fA-F]+", code):
        return False
    packet = bytes.fromhex(code)
    if len(packet) != 864 or packet[0] != 0x26 or packet[-2:] != b"\x0d\x05":
        return False
    declared = packet[2] | (packet[3] << 8)
    return packet[1] == 0x00 and declared == len(packet) - 4


def _decode_ticks(encoded):
    values = []
    pos = 0
    while pos < len(encoded):
        value = encoded[pos]
        if value == 0:
            values.append((encoded[pos + 1] << 8) | encoded[pos + 2])
            pos += 3
        else:
            values.append(value)
            pos += 1
    return values


def _decode_frame(code):
    packet = bytes.fromhex(code)
    durations = _decode_ticks(packet[7:-3])
    pulses = durations[3:-1]
    frame = bytearray(53)
    for byte_index in range(53):
        for bit_index in range(8):
            if pulses[(byte_index * 8 + bit_index) * 2 + 1] > 25:
                frame[byte_index] |= 1 << bit_index
    return bytes(frame)


@lru_cache(maxsize=1)
def _captures():
    try:
        with gzip.open(CAPTURES_PATH, "rt", encoding="utf-8") as stream:
            payload = json.load(stream)
    except Exception:
        return {}, None
    records = payload.get("records") if payload.get("format") == 1 else None
    if not isinstance(records, list) or not records:
        return {}, None
    index = {}
    buckets = {"lead1": [], "lead2": [], "header_mark": [],
               "header_space": [], "bit_mark": [], "zero_space": [],
               "one_space": [], "stop": [], "gap": []}
    for record in records:
        code = record.get("code")
        if not _packet_is_valid(code):
            continue
        packet = bytes.fromhex(code)
        lead = _decode_ticks(packet[4:7])
        durations = _decode_ticks(packet[7:-3])
        gap = _decode_ticks(packet[-3:])
        if len(lead) != 1 or len(durations) != 852 or len(gap) != 1:
            continue
        frame = _decode_frame(code)
        buckets["lead1"].append(lead[0])
        buckets["lead2"].append(durations[0])
        buckets["header_mark"].append(durations[1])
        buckets["header_space"].append(durations[2])
        buckets["stop"].append(durations[-1])
        buckets["gap"].append(gap[0])
        pulses = durations[3:-1]
        for bit_number in range(424):
            bit = (frame[bit_number // 8] >> (bit_number % 8)) & 1
            buckets["bit_mark"].append(pulses[bit_number * 2])
            buckets["one_space" if bit else "zero_space"].append(
                pulses[bit_number * 2 + 1])
        try:
            state = record["state"]
            key = _state_key({
                "power": state["power"], "mode": state["mode"],
                "temperature": state.get("temperature") or 27,
                "fan": state["fan"],
                "saveMode": state.get("saveMode", False),
                "internalClean": state.get("internalClean", False),
                "timer": state.get("timer")})
            index.setdefault((key, record["event_code"]), code)
        except Exception:
            pass
    profile = None
    if buckets["lead1"]:
        profile = {k: Counter(v).most_common(1)[0][0]
                   for k, v in buckets.items()}
    return index, profile


# Measured-mode timing profile from the 234 captures (fallback when the
# captures file is missing).
TIMING = {"lead1": 979, "lead2": 1628, "header_mark": 111,
          "header_space": 54, "bit_mark": 14, "zero_space": 14,
          "one_space": 41, "stop": 14, "gap": 3333}


def _build_frame(state, oneshot):
    b = list(BASE_FRAME)

    def put(index, value):
        b[index] = value & 0xFF
        if 3 <= index <= 51 and index % 2 == 1:
            b[index + 1] = (~b[index]) & 0xFF

    put(11, BUTTON_CODES[oneshot])
    wire_temp = 27 if state["mode"] == "Fan" else state["temperature"]
    put(13, (b[13] & 0x03) | (wire_temp << 2))
    put(25, (FANS[state["fan"]] << 4) | MODES[state["mode"]])
    put(29, 0x30 if state["fan"] == "Max" else 0x00)
    if state["internalClean"]:
        b9 = 0xA3
    elif state["fan"] == "Min":
        b9 = 0x98
    elif state["fan"] == "Max":
        b9 = 0xA9
    else:
        b9 = 0x92
    put(9, b9)
    flags = b[27] & ~0x10
    if state["power"]:
        flags |= 0x10
    if not state["power"] or not state["saveMode"]:
        flags |= 0x01
    else:
        flags &= ~0x01
    put(27, flags)
    put(33, (b[33] | 0x08) if state["internalClean"] else (b[33] & ~0x08))
    timer = state.get("timer")
    if timer is not None:
        minutes = timer["minutes"]
        if timer["kind"] == "off":
            ticks = minutes * 16
            put(17, ticks & 0xFF)
            put(19, (ticks >> 8) & 0xFF)
            put(21, 0x00)
            put(23, 0x10)
        else:
            put(17, 0x00)
            put(19, 0x00)
            put(21, minutes & 0xFF)
            put(23, 0x20 | ((minutes >> 8) & 0x03))
    return bytes(b)


def _encode_tick(value):
    if value < 256:
        return bytes((value,))
    return bytes((0, (value >> 8) & 0xFF, value & 0xFF))


def code_for(state, oneshot=None):
    index, profile = _captures()
    exact = index.get((_state_key(state), BUTTON_CODES[oneshot]))
    if exact:
        return exact
    profile = profile or TIMING
    frame = _build_frame(state, oneshot)
    durations = [profile["lead1"], profile["lead2"],
                 profile["header_mark"], profile["header_space"]]
    for value in frame:
        for bit_index in range(8):
            bit = (value >> bit_index) & 1
            durations.append(profile["bit_mark"])
            durations.append(profile["one_space"] if bit
                             else profile["zero_space"])
    durations.extend((profile["stop"], profile["gap"]))
    body = b"".join(_encode_tick(v) for v in durations)
    packet = bytes((0x26, 0x00, len(body) & 0xFF,
                    (len(body) >> 8) & 0xFF)) + body
    code = packet.hex()
    if not _packet_is_valid(code) or _decode_frame(code) != frame:
        raise IrRemoteError("IR code generation failed")
    return code


# --- state + action entry point ---

def load_state():
    state = dict(DEFAULT_STATE)
    try:
        with open(STATE_PATH) as f:
            stored = json.load(f)
    except Exception:
        return state
    if isinstance(stored, dict):
        if isinstance(stored.get("power"), bool):
            state["power"] = stored["power"]
        if stored.get("mode") in MODES:
            state["mode"] = stored["mode"]
        temp = stored.get("temperature")
        if isinstance(temp, int) and TEMP_MIN <= temp <= TEMP_MAX:
            state["temperature"] = temp
        if stored.get("fan") in FANS:
            state["fan"] = stored["fan"]
        if isinstance(stored.get("saveMode"), bool):
            state["saveMode"] = stored["saveMode"]
        if isinstance(stored.get("internalClean"), bool):
            state["internalClean"] = stored["internalClean"]
        timer = stored.get("timer")
        if isinstance(timer, dict) and timer.get("kind") in ("off", "on"):
            minutes = timer.get("minutes")
            if isinstance(minutes, int) and 30 <= minutes <= 720 \
                    and minutes % 30 == 0:
                state["timer"] = {"kind": timer["kind"],
                                  "minutes": minutes}
    return state


def save_state(state):
    try:
        tmp = STATE_PATH + ".tmp"
        with open(tmp, "w") as f:
            json.dump(state, f)
        os.replace(tmp, STATE_PATH)
    except OSError:
        pass


FAN_ORDER = ["Auto", "Min", "Low", "Mid", "High", "Max"]
TIMER_MINUTES = {"off": (30, 540), "on": (30, 720)}


# Fan range per mode (home control app original FAN_RANGE):
# Dry Auto-2, Fan 1-5 (no Auto), Cool/Heat Auto-5.
FAN_RANGE = {"Dry": ("Auto", "Low"), "Fan": ("Min", "Max")}


def fan_bounds(mode):
    lo, hi = FAN_RANGE.get(mode, ("Auto", "Max"))
    return FAN_ORDER.index(lo), FAN_ORDER.index(hi)


def _clamp_fan(state):
    lo, hi = fan_bounds(state["mode"])
    idx = FAN_ORDER.index(state["fan"])
    state["fan"] = FAN_ORDER[min(max(idx, lo), hi)]


def state_json():
    return json.dumps(load_state())


FAN_LABELS = {"Auto": "\u81ea\u52d5", "Min": "1", "Low": "2",
              "Mid": "3", "High": "4", "Max": "5"}


def describe_state(state):
    """Short English one-line summary naming every
    attribute, including the ones that are off or
    unset (SaveOFF, CleanOFF, TimerNone). Shown in
    the narrow bottom strip after a button press,
    where the Japanese wording overflowed; the
    two-line state line at the top of the aircon
    page (Home.qml) keeps the Japanese wording."""
    timer = state.get("timer")
    if timer:
        timer_text = "%sTimer%gh" % (
            "Off" if timer["kind"] == "off" else "On",
            timer["minutes"] / 60.0)
    else:
        timer_text = "TimerNone"
    fan = FAN_LABELS.get(state["fan"], state["fan"])
    if fan == "\u81ea\u52d5":
        fan = "Auto"
    return "%s %s %dC Fan%s Save%s Clean%s %s" % (
        "ON" if state["power"] else "OFF",
        state["mode"],
        state["temperature"],
        fan,
        "ON" if state["saveMode"] else "OFF",
        "ON" if state["internalClean"] else "OFF",
        timer_text)


def control(cfg, action):
    """cfg is the credentials.json aircon section. Returns a short
    status string for the screen; never includes secrets."""
    if not isinstance(cfg, dict):
        return "credentials.json not set"
    email = str(cfg.get("email") or "").strip()
    password = str(cfg.get("password") or "")
    if not email or not password or email.startswith("<"):
        return "set aircon email/password in credentials.json"
    state = load_state()
    oneshot = None
    if action == "power_on":
        state["power"] = True
    elif action == "power_off":
        state["power"] = False
    elif action == "cool":
        state["power"] = True
        state["mode"] = "Cool"
    elif action == "heat":
        state["power"] = True
        state["mode"] = "Heat"
    elif action == "dry":
        state["power"] = True
        state["mode"] = "Dry"
        if state["fan"] not in ("Auto", "Min", "Low"):
            state["fan"] = "Low"
    elif action == "temp_up":
        state["temperature"] = min(TEMP_MAX, state["temperature"] + 1)
        oneshot = "temp_up"
    elif action == "temp_down":
        state["temperature"] = max(TEMP_MIN, state["temperature"] - 1)
        oneshot = "temp_down"
    elif action == "fan_mode":
        state["power"] = True
        state["mode"] = "Fan"
    elif action in ("fan_up", "fan_down"):
        idx = FAN_ORDER.index(state["fan"])
        idx += 1 if action == "fan_up" else -1
        lo, hi = fan_bounds(state["mode"])
        state["fan"] = FAN_ORDER[max(lo, min(hi, idx))]
        oneshot = "fan"
    elif action.startswith("apply_"):
        # apply_<temp>_<fan index>: set temperature and fan at once
        # (the screen edits both locally, then sends with one button).
        try:
            _, temp_s, fan_s = action.split("_")
            temp = int(temp_s); fan_idx = int(fan_s)
        except ValueError:
            return "error: bad apply"
        if not TEMP_MIN <= temp <= TEMP_MAX:
            return "error: temp %d-%d" % (TEMP_MIN, TEMP_MAX)
        lo, hi = fan_bounds(state["mode"])
        if not lo <= fan_idx <= hi:
            return "error: fan %d-%d for %s" % (lo, hi, state["mode"])
        state["temperature"] = temp
        state["fan"] = FAN_ORDER[fan_idx]
        oneshot = "fan"
    elif action == "save_toggle":
        state["saveMode"] = not state["saveMode"]
        oneshot = "fan"
    elif action == "clean_toggle":
        state["internalClean"] = not state["internalClean"]
        oneshot = "fan"
    elif action == "swing":
        oneshot = "swing"
    elif action == "timer_clear":
        state["timer"] = None
        oneshot = "timer_clear"
    elif action.startswith(("timer_off_", "timer_on_")):
        kind = "off" if action.startswith("timer_off_") else "on"
        try:
            minutes = int(action.rsplit("_", 1)[1])
        except ValueError:
            return "error: bad timer"
        low, high = TIMER_MINUTES[kind]
        if not low <= minutes <= high or minutes % 30 != 0:
            return "error: timer %s %d-%d min, 30 min steps" % (
                kind, low, high)
        state["timer"] = {"kind": kind, "minutes": minutes}
        if kind == "on":
            state["power"] = False
        oneshot = "timer"
    else:
        return "error: unknown action"
    _clamp_fan(state)
    try:
        code = code_for(state, oneshot)
        _send({"email": email, "password": password,
               "did": cfg.get("did"), "familyId": cfg.get("familyId")},
              code, "power")
    except IrRemoteError as exc:
        _target[0] = None
        return "error: " + str(exc)
    save_state(state)
    return describe_state(state)
