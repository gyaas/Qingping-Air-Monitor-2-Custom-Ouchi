import http.server
import json
import os
import re
import signal
import math
import ssl
import struct
import subprocess
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import wave

CONTROL_PATH = "/userdata/qingping-home/credentials.json"
CONTROL_FALLBACK = "/userdata/qingping-home/control.json"
SETTINGS_PATH = "/userdata/qingping-home/settings.json"
MIC_LEVEL_PATH = "/tmp/muse-mic-level"
VIDEO_VOLUME_PATH = "/tmp/qingping-video-volume"
# Muse device-control free flag (experiment screen
# toggle). Persisted so it survives reboot; Muse
# checks this file before operating appliances.
# Default on (free) when the file is absent.
DEVICE_CONTROL_PATH = ("/userdata/qingping-home/"
                       "muse-device-control.txt")

proc = None
ai_proc = None
ai_provider = ""
manual_stop = False
wake_proc = None
in_call = False
# Muse resident = musegadget daemon + wake listener
# running. Toggled from the experiment screen;
# start_wake() must not resurrect Muse after an
# evict (call-end / retry timers call it).
muse_resident = True
video_on = False
popup_text = ""
locked = False
# KVM-over-IP device session tokens, RAM only, keyed by scheme://host:port.
# Never written to a file, never logged.
pikvm_tokens = {}
pikvm_token_lock = threading.Lock()

def pikvm_diag(msg):
    # Diagnostic log for KVM-over-IP device auth. Callers must only pass
    # non-secret facts: host, HTTP status, token length.
    # Never pass user, password, token, or full URLs here.
    print("pikvm-auth: " + msg, flush=True)

def vm_id():
    try:
        text = open("/tmp/musegadget.log").read()
    except OSError:
        return None
    found = re.findall(r"connecting to ([0-9a-f-]{36})", text)
    return found[-1] if found else None

def running():
    return in_call or (proc is not None and proc.poll() is None)

def noise_pids():
    pids = []
    for pid in os.listdir("/proc"):
        if not pid.isdigit() or int(pid) == os.getpid():
            continue
        try:
            cmd = open("/proc/" + pid + "/cmdline", "rb").read()
        except OSError:
            continue
        if b"analyze_noise.sh" in cmd:
            pids.append(int(pid))
    return pids

def pause_noise():
    for pid in noise_pids():
        try:
            os.kill(pid, signal.SIGSTOP)
        except OSError:
            pass

def resume_noise():
    # Keep analyze_noise.sh paused while the video
    # page is open. Its 1 s arecord + sox fork cycle is a
    # once-a-second CPU spike that visibly stalls RTSP
    # playback. Call-end paths calling resume_noise()
    # must not undo the video pause; the video-state
    # endpoint resumes when the page closes.
    if video_on:
        return
    for pid in noise_pids():
        try:
            os.kill(pid, signal.SIGCONT)
        except OSError:
            pass

# Screen heartbeat watchdog. Home.qml polls /status
# every 500 ms from its GUI thread, so a stale /status means
# the GUI thread is blocked. That happened on device when
# switching away from a stalled RTSP pipeline: destroying
# the pipeline blocked the GUI permanently, the screen froze
# and qmlscene ignored SIGTERM (SIGKILL was needed), so the
# next channel never started. If no /status arrives for
# 12 s while a qmlscene process exists, SIGKILL it; the
# run-home wrapper restarts the screen in 2 s. No kill
# before the first /status (startup / back-to-stock), and
# a 20 s grace period after each kill for the restart.
last_status_at = None
status_grace_until = 0.0

def aquos_disconnect():
    # The recorder screen is no longer shown (back to
    # stock, or the screen was restarted on the main
    # page): FIN-close the recorder session so other
    # controllers can connect.
    try:
        import appliances
        appliances.aquos_session(False)
    except Exception:
        pass

def screen_watchdog():
    global last_status_at, status_grace_until, video_on
    while True:
        time.sleep(2.0)
        now = time.time()
        if last_status_at is None or now < status_grace_until:
            continue
        if now - last_status_at < 12.0:
            continue
        pids = []
        for pid in os.listdir("/proc"):
            if not pid.isdigit() or int(pid) == os.getpid():
                continue
            try:
                cmd = open("/proc/" + pid + "/cmdline", "rb").read()
            except OSError:
                continue
            # argv0 exactly: the run-home wrapper shell also
            # contains "qmlscene -platform eglfs" in its
            # cmdline, and killing the wrapper instead of
            # qmlscene leaves the frozen screen in place
            # with nothing to restart it (measured).
            if cmd.split(b"\0")[0] == b"qmlscene":
                pids.append(int(pid))
        if not pids:
            # Back to stock screen; nothing to restart.
            aquos_disconnect()
            last_status_at = None
            continue
        print("screen watchdog: no /status for %.0f s, "
              "killing qmlscene %s" % (now - last_status_at, pids),
              flush=True)
        for pid in pids:
            try:
                os.kill(pid, signal.SIGKILL)
            except OSError:
                pass
        last_status_at = None
        status_grace_until = now + 20.0
        # The restarted screen starts on the main page, so
        # the video noise pause no longer applies, and
        # the recorder session is no longer on screen.
        aquos_disconnect()
        video_on = False
        if not running() and not ai_running():
            resume_noise()

def mic_level():
    try:
        text = open(MIC_LEVEL_PATH).read().strip()
    except OSError:
        return "0 0"
    return text if text else "0 0"

def norm_aspect(val):
    a = str(val or "").strip()
    if a in ("4:3", "16:9", "default"):
        return a
    return "16:9"

def norm_codec(val, url=""):
    # settings.json urlN.stream-type: explicit route selection
    # ("RTSP" / "MJPEG" / "Direct H.264" / "WebRTC" / "WHEP" /
    # "HLS" / "DASH" / "SRT" / "RTMP"), priority over URL
    # guessing. Empty or unknown falls back to guessing from
    # the URL shape.
    c = str(val or "").strip()
    for name in ("RTSP", "MJPEG", "Direct H.264", "WebRTC",
                 "WHEP", "HLS", "DASH", "SRT", "RTMP"):
        if c.lower() == name.lower():
            return name
    low = url.lower()
    path = low.split("?", 1)[0].split("#", 1)[0]
    if low.startswith("rtsp://"):
        return "RTSP"
    if low.startswith("srt://"):
        return "SRT"
    if low.startswith("rtmp://") or low.startswith("rtmps://"):
        return "RTMP"
    if path.endswith(".m3u8"):
        return "HLS"
    if path.endswith(".mpd"):
        return "DASH"
    if low.startswith("http://") or low.startswith("https://"):
        if "whep" in low:
            return "WHEP"
        return "MJPEG"
    if "/janus/ws" in url:
        return "WebRTC"
    if low.startswith("ws://") or low.startswith("wss://"):
        return "Direct H.264"
    return "RTSP"

def norm_max_bitrate_kbps(val):
    # settings.json urlN.max-bitrate-kbps: optional cap in
    # kbit/s for HLS/DASH variant choice and WebRTC/WHEP
    # b=AS + REMB. Missing/invalid/<=0 means unset (0).
    try:
        kbps = int(round(float(val)))
    except (TypeError, ValueError):
        return 0
    return max(0, min(100000, kbps))

def norm_volume(val):
    # settings.json urlN.volume: per-channel percent 0-100.
    # Missing/empty/invalid means unset (None): the caller
    # falls back to video.default-volume.
    if val is None or (isinstance(val, str) and not val.strip()):
        return None
    try:
        return max(0, min(100, int(round(float(val)))))
    except (TypeError, ValueError):
        return None

def load_settings():
    # Display settings only (no credentials). Missing or invalid
    # file means defaults, not an error.
    try:
        with open(SETTINGS_PATH) as f:
            data = json.load(f)
    except (OSError, ValueError):
        return {}
    return data if isinstance(data, dict) else {}

def _settings_section(name):
    sec = load_settings().get(name)
    return sec if isinstance(sec, dict) else {}

def video_entries():
    # All video settings live in settings.json: video.url1..url12
    # are objects with url/label/aspect. credentials.json is the
    # home control app file; only the pikvm user/pass is read from it,
    # injected at /video-url serve time (see pikvm_auth_url).
    settings = _settings_section("video")
    entries = []
    for n in range(1, 13):
        item = settings.get("url%d" % n)
        if not isinstance(item, dict):
            continue
        url = str(item.get("url") or "").strip()
        if not url:
            continue
        label = str(item.get("label") or "").strip()
        if not label:
            m = re.search(r"/(ch\d+)(?:/|$)", url)
            if m:
                label = m.group(1)
            else:
                # Short label without credentials: strip any
                # user:pass@ userinfo before display.
                label = re.sub(r"://[^/@]*@", "://", url)
                if len(label) > 30:
                    label = label[:27] + "..."
        entries.append({"label": label, "url": url, "n": n,
                        "aspect": norm_aspect(item.get("aspect")),
                        "auth": str(item.get("auth") or "").strip(),
                        "maxBitrateKbps": norm_max_bitrate_kbps(
                            item.get("max-bitrate-kbps")),
                        "volume": norm_volume(item.get("volume")),
                        "codec": norm_codec(item.get("stream-type"), url)})
    return entries

def video_settings(entries):
    # settings.json video: default-channel is "url1".."url12",
    # default-volume is initial percent 0-100. Defaults: url4 if
    # present else first entry, 1 percent. tv-channel is also
    # "url1".."url12" and picks the TV page stream entry.
    volume = 1
    default = "url4"
    v = _settings_section("video")
    if v.get("default-channel") is not None:
        default = str(v["default-channel"]).strip()
    try:
        volume = int(round(float(v.get("default-volume"))))
    except (TypeError, ValueError):
        pass
    volume = max(0, min(100, volume))
    index = 0
    m = re.fullmatch(r"url(\d+)", default)
    if m:
        for i, e in enumerate(entries):
            if e.get("n") == int(m.group(1)):
                index = i
                break
    # TV page stream: video.tv-channel ("url1".."url12")
    # in settings.json picks the entry, so the TV page
    # connection can be changed there (e.g. channel 2 in
    # url12). When tv-channel is missing or points at no
    # entry, fall back to:
    # Channel 4 entry, found by its /live/ch4/ path
    # or label. -1 when neither is configured.
    tv_index = -1
    tv_chan = str(v.get("tv-channel") or "").strip()
    m = re.fullmatch(r"url(\d+)", tv_chan)
    if m:
        for i, e in enumerate(entries):
            if e.get("n") == int(m.group(1)):
                tv_index = i
                break
    if tv_index < 0:
        for i, e in enumerate(entries):
            if "/live/ch4/" in e.get("url", "") or (
                    "Channel" in e.get("label", "")
                    and "4" in e.get("label", "")):
                tv_index = i
                break
    aspects = [e.get("aspect", "16:9") for e in entries]
    volumes = [e["volume"] if e.get("volume") is not None else volume
               for e in entries]
    return {"items": [e["label"] for e in entries],
            "volumes": volumes,
            "codecs": [e.get("codec", "") for e in entries],
            "maxBitrates": [e.get("maxBitrateKbps", 0)
                            for e in entries],
            "aspects": aspects,
            "aspect": aspects[index] if aspects else "16:9",
            "defaultIndex": index,
            "tvIndex": tv_index,
            "volume": volume}

def save_video_volume(entry_n, percent):
    # Record the volume bar value as urlN.volume in
    # settings.json (atomic replace, other keys preserved).
    # Empty/unset urlN.volume means default-volume applies.
    try:
        with open(SETTINGS_PATH) as f:
            data = json.load(f)
    except (OSError, ValueError):
        return False
    if not isinstance(data, dict):
        return False
    video = data.get("video")
    if not isinstance(video, dict):
        return False
    item = video.get("url%d" % entry_n)
    if not isinstance(item, dict):
        return False
    item["volume"] = max(0, min(100, int(round(percent))))
    tmp = SETTINGS_PATH + ".tmp"
    try:
        with open(tmp, "w") as f:
            json.dump(data, f, indent=2, ensure_ascii=True)
            f.write("\n")
        os.replace(tmp, SETTINGS_PATH)
    except OSError:
        return False
    return True

def load_control():
    # Returns (config, error). Missing file means not configured, not an error.
    try:
        try:
            f = open(CONTROL_PATH)
        except OSError:
            f = open(CONTROL_FALLBACK)
        with f:
            config = json.load(f)
    except OSError:
        return None, None
    except ValueError:
        return None, "error: invalid credentials.json"
    if not isinstance(config, dict):
        return None, "error: invalid credentials.json"
    return config, None

def _pikvm_base(parts):
    # https base for the auth API of the KVM-over-IP device in this URL.
    scheme = "https" if parts.scheme in ("https", "wss") else "http"
    host = parts.hostname or ""
    if ":" in host and not host.startswith("["):
        host = "[%s]" % host
    try:
        port = parts.port
    except ValueError:
        port = None
    netloc = host + (":%d" % port if port else "")
    return scheme, netloc, scheme + "://" + netloc

def _pikvm_request(method, url, body=None, headers=None):
    # KVM-over-IP device uses a self-signed certificate; same LAN trust level
    # as souphttpsrc ssl-strict=false / qpkvmdsrc TLS. Returns
    # (status, headers) or (0, None). Never log url/headers/body:
    # they may carry the password or the session token.
    req = urllib.request.Request(url, data=body, method=method,
                                 headers=headers or {})
    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    try:
        with urllib.request.urlopen(req, timeout=4,
                                    context=ctx) as resp:
            resp.read(4096)
            return resp.status, resp.headers
    except urllib.error.HTTPError as e:
        return e.code, e.headers
    except Exception as e:
        pikvm_diag("request error type=%s" % type(e).__name__)
        return 0, None

def pikvm_token(parts, user, passwd):
    # Session login: POST /api/auth/login (form user/passwd)
    # returns Set-Cookie: auth_token=... (kvmd docs, api.md).
    # Basic auth and X-KVMD-* headers alone did not open
    # /streamer/stream on this device (401, no challenge), so
    # the cookie is the primary path. The token is cached in
    # RAM only; before reuse it is validated with
    # GET /api/auth/check, and an expired/revoked token
    # (401/403) triggers a fresh login. That covers the
    # roughly one-day session lifetime: reopening the video
    # page revalidates and re-logs in when needed.
    _scheme, netloc, base = _pikvm_base(parts)
    with pikvm_token_lock:
        token = pikvm_tokens.get(base)
        pikvm_diag("host=%s cached_token=%s" % (
            netloc, "yes len=%d" % len(token) if token else "no"))
        if token:
            status, _h = _pikvm_request(
                "GET", base + "/api/auth/check",
                headers={"Cookie": "auth_token=" + token})
            pikvm_diag("host=%s check_status=%d" % (netloc, status))
            if status == 200:
                return token
            pikvm_tokens.pop(base, None)
        body = urllib.parse.urlencode(
            {"user": user, "passwd": passwd,
             "expire": "0"}).encode()
        pikvm_diag("host=%s login_try=1" % netloc)
        status, headers = _pikvm_request(
            "POST", base + "/api/auth/login", body=body,
            headers={"Content-Type":
                     "application/x-www-form-urlencoded"})
        pikvm_diag("host=%s login_status=%d" % (netloc, status))
        if status != 200 or headers is None:
            return None
        token = None
        for cookie in headers.get_all("Set-Cookie") or []:
            m = re.search(r"(?:^|[,;]\s*)auth_token=([^;,\s]+)",
                          cookie)
            if m:
                token = m.group(1)
                break
        pikvm_diag("host=%s token=%s" % (
            netloc, "yes len=%d" % len(token) if token else "no"))
        if token:
            pikvm_tokens[base] = token
        return token

def pikvm_auth_url(url, auth=""):
    # Only entries with an auth reference in settings.json
    # (e.g. "auth": "pikvm") get credentials; no auth means
    # no authentication, whatever the URL shape. The auth
    # value names a credentials.json section with user/pass.
    # Logs in with that user/pass and appends the session
    # token as a URL fragment (#auth_token=...); VideoLayer /
    # qpkvmdsrc strip the fragment and send it as a Cookie
    # header, so the token never reaches the KVM-over-IP device as a query
    # string. If login fails, fall back to userinfo injection
    # (Basic / X-KVMD-* headers). Existing userinfo
    # in settings.json wins and skips login. Never log the
    # result: it contains a secret. Localhost /video-url only.
    if not auth:
        return url
    try:
        parts = urllib.parse.urlsplit(url)
    except ValueError:
        return url
    if not parts.hostname:
        pikvm_diag("skip reason=no-host path=%s" % parts.path)
        return url
    if parts.hostname in ("127.0.0.1", "localhost", "::1"):
        pikvm_diag("host=%s skip reason=localhost" % parts.hostname)
        return url
    if parts.username or parts.password:
        pikvm_diag("host=%s skip reason=url-userinfo" % parts.hostname)
        return url
    config, err = load_control()
    pikvm = config.get(auth) if isinstance(config, dict) else None
    pikvm_diag("host=%s path=%s auth=%s config=%s auth_key=%s" % (
        parts.hostname, parts.path, auth,
        "error" if err else ("yes" if isinstance(config, dict)
                             else "no"),
        "yes" if isinstance(pikvm, dict) else "no"))
    if not isinstance(pikvm, dict):
        pikvm_diag("host=%s fallback=none reason=no-auth-key"
                   % parts.hostname)
        return url
    user = str(pikvm.get("user") or pikvm.get("username") or "")
    passwd = str(pikvm.get("pass") or pikvm.get("password") or "")
    pikvm_diag("host=%s user_set=%s pass_set=%s" % (
        parts.hostname, "yes" if user else "no",
        "yes" if passwd else "no"))
    if not user:
        pikvm_diag("host=%s fallback=none reason=no-user"
                   % parts.hostname)
        return url
    token = pikvm_token(parts, user, passwd)
    if token:
        pikvm_diag("host=%s result=token-fragment" % parts.hostname)
        return url + "#auth_token=" + urllib.parse.quote(
            token, safe="")
    host = parts.hostname
    if ":" in host and not host.startswith("["):
        host = "[%s]" % host
    try:
        port = parts.port
    except ValueError:
        return url
    pikvm_diag("host=%s fallback=userinfo" % parts.hostname)
    netloc = urllib.parse.quote(user, safe="")
    if passwd:
        netloc += ":" + urllib.parse.quote(passwd, safe="")
    netloc += "@" + host
    if port:
        netloc += ":%d" % port
    return urllib.parse.urlunsplit(
        (parts.scheme, netloc, parts.path, parts.query,
         parts.fragment))

def http_send(method, url, body, headers):
    # Never include the URL, headers, or body in the result: they may
    # contain credentials (lighting bridge username, aircon auth token).
    req = urllib.request.Request(url, data=body, method=method, headers=headers)
    try:
        with urllib.request.urlopen(req, timeout=3) as resp:
            return resp.read(4096)
    except urllib.error.HTTPError as e:
        return ("error: HTTP %d" % e.code).encode()
    except Exception as e:
        return ("error: " + type(e).__name__).encode()

def hue_normalized(config):
    # Returns a dict with bridge/username/group/scenes, or {}.
    # home control app format: "hue" is a list of devices; the bridge
    # entry has type "bridge" (sync box entries are skipped).
    # Legacy Qingping format: "hue" is a dict. Group/scenes are
    # display settings: settings.json hue wins over legacy values.
    out = {}
    hue = config.get("hue") if isinstance(config, dict) else None
    if isinstance(hue, list):
        pick = None
        for dev in hue:
            if not isinstance(dev, dict):
                continue
            if str(dev.get("type") or "") == "bridge":
                pick = dev
                break
            if pick is None and dev.get("username"):
                pick = dev
        if pick is not None:
            bridge = str(pick.get("ip") or pick.get("host")
                         or "").strip()
            port = pick.get("port")
            if bridge and port and str(port) not in ("", "80", "443"):
                if "://" not in bridge and ":" not in bridge:
                    bridge = "%s:%s" % (bridge, port)
            out["bridge"] = bridge
            out["username"] = str(pick.get("username") or "").strip()
    elif isinstance(hue, dict):
        out["bridge"] = str(hue.get("bridge") or "").strip()
        out["username"] = str(hue.get("username") or "").strip()
        if hue.get("group") is not None:
            out["group"] = str(hue["group"])
        if isinstance(hue.get("scenes"), dict):
            out["scenes"] = hue["scenes"]
    settings = _settings_section("hue")
    if settings.get("group") is not None:
        out["group"] = str(settings["group"])
    if isinstance(settings.get("scenes"), dict):
        out["scenes"] = settings["scenes"]
    out.setdefault("group", "0")
    return out

def hue_cfg_base(config):
    cfg = hue_normalized(config)
    bridge = cfg.get("bridge") or ""
    username = cfg.get("username") or ""
    if not bridge or not username or bridge.startswith("<") or username.startswith("<"):
        return None, None, None
    base = bridge.rstrip("/")
    if not base.startswith(("http://", "https://")):
        base = "http://" + base
    return cfg, base, username

def hue_get(base, username, path):
    url = "%s/api/%s/%s" % (base, urllib.parse.quote(username, safe=""), path)
    req = urllib.request.Request(url)
    with urllib.request.urlopen(req, timeout=5) as resp:
        return json.loads(resp.read().decode())

def hue_data():
    # Fresh groups/scenes from the bridge every call, so user-defined
    # rooms/zones/scenes always reflect the current lighting app setup.
    # Returns JSON text, or an error string. Never includes credentials.
    config, error = load_control()
    if error:
        return error
    if config is None:
        return "credentials.json not set"
    _cfg, base, username = hue_cfg_base(config)
    if base is None:
        return "error: hue not paired"
    try:
        groups = hue_get(base, username, "groups")
        scenes = hue_get(base, username, "scenes")
    except Exception as e:
        return "error: hue fetch " + type(e).__name__
    if not isinstance(groups, dict) or not isinstance(scenes, dict):
        return "error: hue fetch invalid"
    scene_list = []
    for sid, scene in scenes.items():
        if not isinstance(scene, dict):
            continue
        scene_list.append({
            "id": str(sid),
            "name": str(scene.get("name", "")),
            "group": str(scene.get("group", "") or ""),
        })
    def scenes_for(gid):
        return [{"id": s["id"], "name": s["name"]}
                for s in sorted(scene_list, key=lambda s: s["name"])
                if s["group"] == gid]
    out = {"room": [], "zone": [], "all": []}
    for gid, group in groups.items():
        if not isinstance(group, dict):
            continue
        gtype = str(group.get("type", ""))
        entry = {"id": str(gid), "name": str(group.get("name", "")),
                 "scenes": scenes_for(str(gid))}
        if gtype == "Room":
            out["room"].append(entry)
        elif gtype == "Zone":
            out["zone"].append(entry)
    for key in ("room", "zone"):
        out[key].sort(key=lambda g: g["name"])
    all_scenes = scenes_for("0") + scenes_for("")
    if not all_scenes:
        all_scenes = [{"id": s["id"], "name": s["name"]}
                      for s in sorted(scene_list, key=lambda s: s["name"])]
    out["all"] = [{"id": "0", "name": "", "scenes": all_scenes}]
    settings = _settings_section("hue")
    out["initial"] = {
        "category": str(settings.get("initial-category") or "zone"),
        "group": str(settings.get("initial-group") or "\u30e9\u30a4\u30c8"),
    }
    return json.dumps(out)

def control_hue(config, action, group="", scene=""):
    if action not in ("relax", "focus", "off", "all_off", "scene"):
        return "error: unknown action"
    cfg = hue_normalized(config)
    bridge = cfg.get("bridge") or ""
    username = cfg.get("username") or ""
    group = str(group or cfg.get("group", "0")).strip()
    if action == "all_off":
        # Group 0 is every light on the bridge,
        # regardless of the selected room/zone.
        group = "0"
    if not bridge or not username or not group:
        return "credentials.json not set"
    if action in ("off", "all_off"):
        payload = {"on": False}
    elif action == "scene":
        if not scene:
            return "error: no scene"
        payload = {"scene": str(scene)}
    else:
        scenes = cfg.get("scenes")
        scene = scenes.get(action) if isinstance(scenes, dict) else None
        if not scene:
            return "credentials.json not set"
        payload = {"scene": str(scene)}
    base = bridge.rstrip("/")
    if not base.startswith(("http://", "https://")):
        base = "http://" + base
    url = "%s/api/%s/groups/%s/action" % (
        base,
        urllib.parse.quote(username, safe=""),
        urllib.parse.quote(group, safe=""),
    )
    result = http_send("PUT", url, json.dumps(payload).encode(),
                       {"Content-Type": "application/json"})
    if result.startswith(b"error:"):
        return result.decode()
    # lighting reports failures with HTTP 200 and an error object in the body.
    if b'"error"' in result:
        try:
            err = json.loads(result.decode())[0]["error"]
            return "error: hue %s %s" % (err.get("type"), err.get("description", ""))
        except Exception:
            return "error: hue api error"
    return "ok"

def device_instances(config, dev_type=None):
    # home control app device_instances: [{id, type, identity, name,
    # connection}, ...]. Returns normalized copies, optionally
    # filtered by type. Internal only: connection may hold secrets.
    out = []
    if not isinstance(config, dict):
        return out
    items = config.get("device_instances")
    if not isinstance(items, list):
        return out
    for item in items:
        if not isinstance(item, dict):
            continue
        kind = str(item.get("type") or "")
        if dev_type is not None and kind != dev_type:
            continue
        conn = item.get("connection")
        out.append({
            "id": str(item.get("id") or ""),
            "type": kind,
            "identity": str(item.get("identity") or ""),
            "name": str(item.get("name") or ""),
            "connection": dict(conn) if isinstance(conn, dict) else {},
        })
    return out

def instance_connections(config, dev_type):
    # Connection info for every registered instance of one type
    # (aquos/cdps/yas109/switchbot/hue/homelink/...), for future
    # appliance pages. Each entry merges instance metadata with
    # its connection dict; shared top-level credentials are added
    # where home control app keeps them outside the instance:
    # switchbot token/secret, and hue entries resolved by hue_id.
    # Internal only: entries may hold secrets, never display them.
    out = []
    for inst in device_instances(config, dev_type):
        entry = dict(inst["connection"])
        entry["_id"] = inst["id"]
        entry["_type"] = inst["type"]
        entry["_identity"] = inst["identity"]
        entry["_name"] = inst["name"]
        if dev_type == "switchbot":
            shared = config.get("switchbot")
            if isinstance(shared, dict):
                for key in ("token", "secret"):
                    if shared.get(key):
                        entry.setdefault(key, shared[key])
        elif dev_type == "hue":
            hue = config.get("hue")
            if isinstance(hue, list):
                for dev in hue:
                    if (isinstance(dev, dict)
                            and str(dev.get("id") or "")
                            == str(entry.get("hue_id") or "")):
                        for key in ("ip", "host", "port", "username",
                                    "token", "type", "name"):
                            if dev.get(key) not in (None, ""):
                                entry.setdefault(key, dev[key])
                        break
        out.append(entry)
    return out

def aircon_normalized(config):
    # home control app format: homelink."config.json" holds only
    # email/password; the IR blaster device id lives in device_instances
    # (type "homelink", connection.did). familyId/device_did in
    # config.json are still accepted if present. Legacy Qingping
    # format: "aircon" dict. home control app wins.
    if isinstance(config, dict):
        homelink = config.get("homelink")
        if isinstance(homelink, dict):
            inner = homelink.get("config.json")
            if isinstance(inner, dict) and inner.get("email"):
                did = inner.get("device_did") or inner.get("did") or ""
                if not did:
                    for conn in instance_connections(config, "homelink"):
                        if conn.get("did"):
                            did = conn["did"]
                            break
                return {"email": inner.get("email"),
                        "password": inner.get("password"),
                        "did": did,
                        "familyId": inner.get("familyId") or ""}
        aircon = config.get("aircon")
        if isinstance(aircon, dict):
            return aircon
    return None

def control_aircon(config, action):
    # IR remote blaster direct control (ir_remote.py). Credentials stay in
    # credentials.json on the device.
    try:
        import ir_remote as ezcon
    except Exception:
        return "error: ir_remote module missing"
    return ezcon.control(aircon_normalized(config), action)

def hue_pair():
    # Discover bridge, then create a username. The user must press the
    # bridge link button; until then the bridge returns error 101.
    # The username is written back in whichever credentials format
    # is present (home control app hue list, or legacy hue dict);
    # auto-matched scenes go to settings.json.
    config, _ = load_control()
    if config is None:
        config = {}
    bridge = hue_normalized(config).get("bridge") or ""
    if not bridge or bridge.startswith("<"):
        try:
            req = urllib.request.Request("https://discovery.meethue.com/")
            with urllib.request.urlopen(req, timeout=5) as resp:
                found = json.loads(resp.read().decode())
            bridge = found[0]["internalipaddress"]
        except Exception:
            return "error: bridge not found, set hue bridge ip in credentials.json"
    base = bridge.rstrip("/")
    if not base.startswith(("http://", "https://")):
        base = "http://" + base
    body = json.dumps({"devicetype": "qingping-home#monitor"}).encode()
    result = http_send("POST", base + "/api", body,
                       {"Content-Type": "application/json"})
    if result.startswith(b"error:"):
        return result.decode()
    try:
        data = json.loads(result.decode())
        if isinstance(data, list) and data and "error" in data[0]:
            if data[0]["error"].get("type") == 101:
                return "Push hue bridge button, then tap pairing again"
            return "error: hue pairing failed"
        username = data[0]["success"]["username"]
    except Exception:
        return "error: hue pairing failed"
    # Auto-match scenes by name keywords.
    picked = {}
    names = []
    try:
        req = urllib.request.Request(base + "/api/" + username + "/scenes")
        with urllib.request.urlopen(req, timeout=5) as resp:
            scenes = json.loads(resp.read().decode())
        for sid, scene in scenes.items():
            name = str(scene.get("name", "")).lower()
            if "relax" in name or "\u304f\u3064\u308d" in name or "\u30ea\u30e9\u30c3\u30af\u30b9" in name:
                picked["relax"] = sid
            if "focus" in name or "concentrate" in name or "\u96c6\u4e2d" in name:
                picked["focus"] = sid
        names = sorted(str(sc.get("name", "")) for sc in scenes.values())
    except Exception:
        pass
    hue = config.get("hue")
    if isinstance(hue, list):
        entry = None
        for dev in hue:
            if isinstance(dev, dict) and str(dev.get("type") or "") == "bridge":
                entry = dev
                break
        if entry is None:
            entry = {"id": "hue-bridge", "type": "bridge",
                     "name": "smart lighting bridge"}
            hue.append(entry)
        entry["ip"] = bridge
        entry["username"] = username
    else:
        if not isinstance(hue, dict):
            hue = {}
        hue["bridge"] = bridge
        hue["username"] = username
        hue.setdefault("group", "0")
        config["hue"] = hue
    try:
        with open(CONTROL_PATH, "w") as f:
            json.dump(config, f, indent=2)
    except OSError:
        return "error: cannot write credentials.json"
    if picked:
        settings = load_settings()
        sec = settings.get("hue")
        if not isinstance(sec, dict):
            sec = {}
        sec["scenes"] = picked
        settings["hue"] = sec
        try:
            with open(SETTINGS_PATH, "w") as f:
                json.dump(settings, f, indent=2)
        except OSError:
            pass
    return "paired ok scenes: " + ", ".join(names)

def sync_poll_seconds():
    # lighting sync periodic state fetch interval, seconds.
    # settings.json hue.sync-poll-seconds (top-level
    # hue_poll, the home control app key, also accepted).
    # Same rule as home control app Device/hue/polling.py:
    # default 4.0, 0..60, decimals allowed, 0 = no
    # periodic fetch, invalid/out of range = default.
    settings = load_settings()
    hue = settings.get("hue")
    val = hue.get("sync-poll-seconds") if isinstance(hue, dict) else None
    if val is None:
        val = settings.get("hue_poll", 4.0)
    try:
        val = float(val)
    except (TypeError, ValueError):
        return 4.0
    return val if 0 <= val <= 60 else 4.0

def side_page_timeout_hours():
    # Side pages (experiment / video / device) return
    # to the main page after this long on one page, so
    # falling asleep on the video page cannot hold the
    # speaker and silence the alarm. settings.json
    # side-page-timeout-hours: default 3, decimals
    # allowed, 0 = never return, invalid/out of range
    # (over 720) = default.
    val = load_settings().get("side-page-timeout-hours", 3.0)
    try:
        val = float(val)
    except (TypeError, ValueError):
        return 3.0
    return val if 0 <= val <= 720 else 3.0

def device_list():
    # Device page title dropdown: labels and buttons
    # only, never hosts or secrets (appliances.py).
    config, error = load_control()
    if error:
        return error
    try:
        import appliances
        items = appliances.list_devices(config or {})
        for item in items:
            if item.get("id") == "huesync":
                item["pollSeconds"] = sync_poll_seconds()
        return json.dumps(items)
    except Exception as exc:
        return "error: " + type(exc).__name__

def device_state(device):
    config, error = load_control()
    if error:
        return error
    if config is None:
        return "credentials.json not set"
    try:
        import appliances
        return appliances.state(config, device)
    except Exception as exc:
        return "error: " + type(exc).__name__

def control(device, action, group="", scene=""):
    config, error = load_control()
    if error:
        return error
    if config is None:
        return "credentials.json not set"
    if device == "hue":
        result = control_hue(config, action, group, scene)
    elif device == "aircon":
        result = control_aircon(config, action)
    else:
        try:
            import appliances
            result = appliances.control(config, device, action)
        except Exception as exc:
            result = "error: " + type(exc).__name__
    try:
        with open("/tmp/muse-control.log", "a") as f:
            f.write("%s %s %s\n" % (device, action, result))
    except OSError:
        pass
    return result

def call_env():
    env = dict(os.environ)
    env.update({
        "LD_LIBRARY_PATH": "/userdata/musegadget-bundle/musegadget-voice/lib",
        "MUSE_WAKEWORD_LIBRARY": "/userdata/musegadget-bundle/libmuse_wakeword.so",
        "SSL_CERT_DIR": "/nonexistent",
        "SSL_CERT_FILE": "/userdata/musegadget-bundle/qingping-ca-certificates.crt",
        "MUSEGADGET_STATE_DIR": "/userdata/musegadget-state",
        "PYTHONUNBUFFERED": "1",
    })
    return env

def ai_running():
    return ai_proc is not None and ai_proc.poll() is None

def start_wake():
    global wake_proc, locked
    if not muse_resident:
        return
    # Exclusive selection: never start the wake listener
    # while a Muse or Gemini call owns mic/speaker. The
    # call that ends last schedules start_wake again.
    if running() or ai_running():
        return
    locked = False
    resume_noise()
    if wake_proc is not None and wake_proc.poll() is None:
        return
    vm = vm_id()
    if not vm or not os.path.exists("/userdata/musegadget-bundle/libmuse_wakeword.so"):
        threading.Timer(10, start_wake).start()
        return
    log = open("/tmp/muse-wake.log", "wb")
    wake_proc = subprocess.Popen([
        "/userdata/musegadget-bundle/python/bin/python3.12",
        "/userdata/musegadget-bundle/qingping_live.py",
        "voice-call", "--vm-id", vm, "--live", "--wake-word", "--idle-timeout", "60", "--overall-timeout", "86400",
    ], env=call_env(), stdout=log, stderr=log, start_new_session=True)
    threading.Thread(target=watch_wake_log, args=(wake_proc,), daemon=True).start()

def daemon_pids():
    pids = []
    for pid in os.listdir("/proc"):
        if not pid.isdigit() or int(pid) == os.getpid():
            continue
        try:
            cmd = open("/proc/" + pid + "/cmdline", "rb").read()
        except OSError:
            continue
        if b"musegadget" in cmd and b"\x00run\x00" in cmd:
            pids.append(int(pid))
    return pids

def muse_residing():
    return bool(daemon_pids()) or (
        wake_proc is not None and wake_proc.poll() is None)

def muse_reside_toggle():
    # Experiment-screen toggle: residing -> evict
    # (stop wake listener and musegadget daemon),
    # not residing -> reside (start daemon like
    # run-home.sh, then the wake listener).
    global wake_proc, in_call, locked, muse_resident
    if muse_residing():
        muse_resident = False
        if wake_proc is not None and wake_proc.poll() is None:
            try:
                os.killpg(wake_proc.pid, signal.SIGTERM)
            except OSError:
                pass
        wake_proc = None
        in_call = False
        locked = False
        resume_noise()
        for pid in daemon_pids():
            try:
                os.kill(pid, signal.SIGTERM)
            except OSError:
                pass
        return "off"
    muse_resident = True
    if not daemon_pids():
        try:
            os.remove("/run/musegadget/musegadget.sock")
        except OSError:
            pass
        env = call_env()
        log = open("/tmp/musegadget.log", "wb")
        subprocess.Popen([
            "/userdata/musegadget-bundle/python/bin/python3.12",
            "-m", "musegadget", "run", "--run-as", "root",
        ], env=env, stdout=log, stderr=log,
            stdin=subprocess.DEVNULL, start_new_session=True)
    # Daemon needs a moment before the wake listener
    # can read the vm id from its log; start_wake
    # retries on its own if it is not there yet.
    threading.Timer(3.0, start_wake).start()
    return "on"

def muse_device_free():
    try:
        return open(DEVICE_CONTROL_PATH).read().strip() != "off"
    except OSError:
        return True

def muse_device_control_toggle():
    new = not muse_device_free()
    try:
        with open(DEVICE_CONTROL_PATH, "w") as f:
            f.write("on\n" if new else "off\n")
    except OSError:
        pass
    return "on" if new else "off"

def watch_wake_log(proc_ref):
    global in_call
    pos = 0
    while proc_ref.poll() is None:
        if wake_proc is not proc_ref:
            return
        try:
            size = os.path.getsize("/tmp/muse-wake.log")
            if size < pos:
                pos = 0
            with open("/tmp/muse-wake.log", "rb") as f:
                f.seek(pos)
                data = f.read()
                pos = f.tell()
        except OSError:
            data = b""
        if b"Hey Muse detected" in data:
            in_call = True
            threading.Thread(target=beep, args=(1320,), daemon=True).start()
            pause_noise()
        if b"returning to wake-word listening" in data:
            in_call = False
            resume_noise()
            threading.Timer(2.0, beep, args=(660,)).start()
            m = re.search(rb"Voice call (?:ended|failed) \(?([^);]+)", data)
            if m:
                globals()["popup_text"] = "call ended: " + m.group(1).decode(errors="replace")
        time.sleep(0.1)
    if wake_proc is proc_ref:
        in_call = False
        resume_noise()

def beep(freq, count=1):
    t0 = time.time()
    path = "/tmp/muse-beep.wav"
    amp = 1125 * read_volume()["alarm_clock"]
    frames = b"".join(
        struct.pack("<h", int(amp * math.sin(2 * math.pi * freq * i / 24000)))
        for i in range(3600))
    with wave.open(path, "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(24000)
        w.writeframes(frames)
    t1 = time.time()
    for _ in range(count):
        try:
            # Timeout so a busy speaker (call/video holding
            # ALSA) cannot wedge the beep thread forever.
            subprocess.run(["aplay", "-q", path], timeout=3,
                           stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL)
        except subprocess.TimeoutExpired:
            pass
    try:
        with open("/tmp/muse-beep.log", "a") as f:
            f.write("%.3f beep %d took %.3fs gen %.3fs\n" % (t0, freq, time.time() - t0, t1 - t0))
    except OSError:
        pass

def watch(p):
    global locked
    p.wait()
    resume_noise()
    try:
        tail = open("/tmp/muse-live.log", "rb").read()[-2000:]
        m = re.search(rb"Voice call (?:ended|failed) \(?([^).;]+)", tail)
        if m:
            globals()["popup_text"] = "call ended: " + m.group(1).decode(errors="replace")
    except OSError:
        pass
    if not manual_stop:
        locked = True
        time.sleep(1.0)
        beep(660)
        threading.Timer(2.0, start_wake).start()

def _unescape(s):
    out = bytearray(); i = 0
    while i < len(s):
        if s[i] == "\\" and i + 1 < len(s):
            if s[i+1] == "0":
                out.append(0); i += 2; continue
            if s[i+1] == "x":
                out.append(int(s[i+2:i+4], 16)); i += 4; continue
            out.append(ord(s[i+1])); i += 2; continue
        out.append(ord(s[i])); i += 1
    return bytes(out)

def read_volume():
    vals = {"alarm_clock": 0.8, "over_limit": 0.8}
    try:
        text = open("/userdata/etc/alarmx.ini", "rb").read().decode("latin1")
    except OSError:
        return vals
    for key in vals:
        m = re.search(key + r"=\"?@Variant\((.*?)\)", text)
        if m:
            raw = _unescape(m.group(1))
            if len(raw) >= 8:
                vals[key] = struct.unpack(">f", raw[4:8])[0]
    return vals

def write_volume(key, value):
    value = max(0.0, min(1.0, round(value * 10) / 10))
    path = "/userdata/etc/alarmx.ini"
    text = open(path, "rb").read().decode("latin1")
    raw = struct.pack(">f", value)
    esc = "".join(chr(b) if 32 <= b < 127 and chr(b) not in "\\()" else "\\x%02x" % b for b in raw)
    line = key + "=@Variant(\\0\\0\\0\\x87" + esc + ")"
    text = re.sub(key + r"=\"?@Variant\(.*?\)\"?", lambda m: line, text, count=1)
    open(path, "wb").write(text.encode("latin1"))
    return value

def alarm_stop():
    def run():
        # kill offscreen stock (stops alarm sound)
        for pid in os.listdir("/proc"):
            if not pid.isdigit():
                continue
            try:
                cmd = open("/proc/" + pid + "/cmdline", "rb").read()
            except OSError:
                continue
            if b"QingSnow2App" in cmd and b"offscreen" in cmd:
                try:
                    os.kill(int(pid), 15)
                except OSError:
                    pass
        # feed hardware watchdog until stock is back
        def feed(seconds):
            end = time.time() + seconds
            while time.time() < end:
                try:
                    with open("/dev/watchdog", "w") as f:
                        f.write("meat")
                except OSError:
                    pass
                time.sleep(3)
        # wait past the alarm minute so it does not re-fire
        feed(65 - (time.time() % 60))
        subprocess.Popen(["sh", "-c", "cd /qingping/bin && setsid ./QingSnow2App -platform offscreen > /tmp/qingping-home-stock.log 2>&1 < /dev/null"])
        feed(50)
    threading.Thread(target=run, daemon=True).start()

AI_LABELS = {"gemini": "Gemini"}
AI_SELECT_PATH = "/userdata/qingping-home/ai-provider.txt"

def ai_selected():
    # Chat AI chosen on the experiment page dropdown:
    # "muse" (default) or "gemini". Weather-icon tap
    # connects to this AI. Persisted like mic-gain.txt.
    try:
        v = open(AI_SELECT_PATH).read().strip()
    except OSError:
        v = "muse"
    return v if v in ("muse", "gemini") else "muse"

def ai_select(provider):
    if provider not in ("muse", "gemini"):
        return ai_selected()
    try:
        tmp = AI_SELECT_PATH + ".tmp"
        with open(tmp, "w") as f:
            f.write(provider + "\n")
        os.replace(tmp, AI_SELECT_PATH)
    except OSError:
        pass
    return provider

def ai_status():
    if ai_running() and ai_provider:
        return ai_provider + " on"
    return "off"

def _kill_group(p, wait=False):
    if p is None or p.poll() is not None:
        return
    try:
        os.killpg(p.pid, signal.SIGTERM)
    except OSError:
        try:
            p.terminate()
        except OSError:
            pass
    if wait:
        # Wait until mic/speaker are actually released so the
        # next call (exclusive switch) can open them.
        try:
            p.wait(timeout=3)
        except subprocess.TimeoutExpired:
            try:
                os.killpg(p.pid, signal.SIGKILL)
            except OSError:
                pass
            try:
                p.wait(timeout=2)
            except subprocess.TimeoutExpired:
                pass

def ai_stop(restart_wake=True, wait=False):
    global ai_proc, ai_provider
    p = ai_proc
    # Clear first: watch_ai then does not schedule wake,
    # which matters when switching straight to Muse.
    ai_proc = None
    ai_provider = ""
    _kill_group(p, wait=wait)
    if restart_wake:
        resume_noise()
        threading.Timer(1.0, beep, args=(660,)).start()
        threading.Timer(3.0, start_wake).start()

def muse_stop(restart_wake=True, wait=False):
    # Stop a Muse call (manual proc or wake-word in_call).
    # Returns True if a call was running. With
    # restart_wake=False this is an exclusive switch to
    # Gemini: no wake/beep timers, no lock.
    global proc, manual_stop, wake_proc, in_call, locked
    if in_call and wake_proc is not None:
        p = wake_proc
        wake_proc = None
        in_call = False
        _kill_group(p, wait=wait)
    elif proc is not None and proc.poll() is None:
        manual_stop = True
        p = proc
        proc = None
        _kill_group(p, wait=wait)
    else:
        return False
    if restart_wake:
        resume_noise()
        locked = True
        threading.Timer(1.0, beep, args=(660,)).start()
        threading.Timer(3.0, beep, args=(660,)).start()
        threading.Timer(3.0, start_wake).start()
    else:
        locked = False
    return True

def ai_toggle(provider):
    # Other-provider voice call (experiment page). The API key
    # comes from the provider section of credentials.json
    # (e.g. "gemini": {"api_key": "..."}), same reference style
    # as the video auth sections. The key is passed to the
    # child via environment only, never logged or in argv.
    global ai_proc, ai_provider, wake_proc
    threading.Thread(target=beep, args=(1320,), daemon=True).start()
    if provider not in AI_LABELS:
        return "error: unknown provider"
    if ai_running():
        same = ai_provider == provider
        ai_stop()
        if same:
            return "off"
    # Exclusive selection: starting Gemini stops a Muse
    # call, but only after the API key check below passes,
    # so a missing key does not kill the Muse call.
    config, error = load_control()
    section = {}
    if isinstance(config, dict) and isinstance(config.get(provider), dict):
        section = config[provider]
    api_key = ""
    for key_name in ("api_key", "apiKey", "key", "token"):
        if section.get(key_name):
            api_key = str(section[key_name])
            break
    if api_key.startswith("<") and api_key.endswith(">"):
        api_key = ""
    if not api_key:
        msg = (AI_LABELS[provider]
               + " API key not set in credentials.json")
        globals()["popup_text"] = msg
        return "error: " + msg
    # Exclusive: stop any Muse call and wait for it to
    # release mic/speaker before starting Gemini.
    muse_stop(restart_wake=False, wait=True)
    # Stop wake listener first (mic conflict), like toggle().
    if wake_proc is not None and wake_proc.poll() is None:
        try:
            os.killpg(wake_proc.pid, signal.SIGTERM)
        except OSError:
            pass
        wake_proc = None
        time.sleep(1)
    env = call_env()
    env["AI_API_KEY"] = api_key
    if section.get("model"):
        env["AI_MODEL"] = str(section["model"])
    pause_noise()
    log = open("/tmp/ai-voice.log", "ab")
    try:
        ai_proc = subprocess.Popen([
            "/userdata/musegadget-bundle/python/bin/python3.12",
            "/userdata/qingping-home/ai_voice.py", provider,
        ], env=env, stdout=log, stderr=log, start_new_session=True)
    except OSError:
        ai_proc = None
        resume_noise()
        start_wake()
        return "error: cannot start ai_voice.py"
    ai_provider = provider

    def watch_ai(p):
        p.wait()
        global ai_proc, ai_provider
        if ai_proc is p:
            ai_proc = None
            ai_provider = ""
            resume_noise()
            # Natural end (end_call / goAway / server close
            # / failure): low beep like a manual stop.
            # Manual stops clear ai_proc first, so this
            # does not double-beep.
            threading.Timer(1.0, beep, args=(660,)).start()
            threading.Timer(3.0, start_wake).start()
    threading.Thread(target=watch_ai, args=(ai_proc,),
                     daemon=True).start()
    return provider + " on"

def toggle():
    global proc, manual_stop, wake_proc, in_call, locked
    threading.Thread(target=beep, args=(1320,), daemon=True).start()
    # Exclusive selection: pressing Muse while Gemini is
    # on stops Gemini (waiting for mic/speaker release)
    # and starts Muse. This also clears any stale lock
    # left by an earlier overlapping stop, which had left
    # the wake listener and Gemini fighting over the
    # speaker so even the beep button stopped working.
    if ai_running():
        ai_stop(restart_wake=False, wait=True)
        locked = False
    elif locked:
        return "on" if running() else "off"
    elif muse_stop(restart_wake=True):
        return "off"
    # manual start: stop wake listener first (mic conflict)
    if wake_proc is not None and wake_proc.poll() is None:
        try:
            os.killpg(wake_proc.pid, signal.SIGTERM)
        except OSError:
            pass
        wake_proc = None
        time.sleep(1)
    vm = vm_id()
    if not vm:
        start_wake()
        return "error"
    env = call_env()
    pause_noise()
    log = open("/tmp/muse-live.log", "wb")
    try:
        proc = subprocess.Popen([
            "/userdata/musegadget-bundle/python/bin/python3.12",
            "/userdata/musegadget-bundle/qingping_live.py",
            "voice-call", "--vm-id", vm, "--live", "--idle-timeout", "60", "--overall-timeout", "86400",
        ], env=env, stdout=log, stderr=log, start_new_session=True)
    except OSError:
        resume_noise()
        start_wake()
        return "error"
    manual_stop = False
    threading.Thread(target=watch, args=(proc,), daemon=True).start()
    return "on"


def call_toggle():
    # Weather-icon tap: connect to the selected chat AI.
    # Exclusive: if the other AI is on, it is stopped and
    # the selected one starts; if the selected one is on,
    # it stops. Returns "on"/"off" for the weather panel.
    if ai_selected() == "gemini":
        ai_toggle("gemini")
        return "on" if (ai_running() or running()) else "off"
    return toggle()

MIC_GAIN_FILE = "/userdata/qingping-home/mic-gain.txt"
def read_mic_gain():
    try:
        v = float(open(MIC_GAIN_FILE).read().strip())
    except Exception:
        v = 1.0
    return max(0.5, min(3.0, v))
def write_mic_gain(v):
    v = max(0.5, min(3.0, round(v, 1)))
    try:
        open(MIC_GAIN_FILE, "w").write("%.1f" % v)
    except OSError:
        pass
    return v


_last_cpu = [[]]
_wifi_cache = [0.0, '']
_last_net = [0.0, 0, 0]
def _fmt_rate(bps):
    if bps >= 1048576:
        return "%.2f MB/s" % (bps / 1048576.0)
    return "%.0f KB/s" % (bps / 1024.0)
def sysinfo():
    d = {}
    try:
        cores = []
        for line in open("/proc/stat"):
            parts = line.split()
            if len(parts) > 5 and parts[0].startswith("cpu") and parts[0] != "cpu":
                f = [int(x) for x in parts[1:]]
                cores.append((sum(f), f[3] + f[4]))
        prev = _last_cpu[0]; _last_cpu[0] = cores
        lines = []
        for i, (total, idle) in enumerate(cores):
            if prev and i < len(prev) and total > prev[i][0]:
                used = 100.0 * (1.0 - (idle - prev[i][1]) / (total - prev[i][0]))
            else:
                used = 0.0
            lines.append("cpu%d %.0f%%" % (i + 1, used))
        d["cpu"] = "\n".join(lines)
    except Exception:
        d["cpu"] = "cpu -"
    try:
        mem = {}
        for line in open("/proc/meminfo"):
            k, v = line.split(":", 1)
            mem[k] = int(v.split()[0])
        tot = mem["MemTotal"] // 1024
        d["mem"] = "mem %d\n    /%dMB" % (tot - mem["MemAvailable"] // 1024, tot)
    except Exception:
        d["mem"] = "mem -"
    try:
        d["temp"] = "temp %.0fC" % (int(open("/sys/class/thermal/thermal_zone0/temp").read()) / 1000.0)
    except Exception:
        pass
    try:
        s = os.statvfs("/userdata")
        d["free"] = "free %dMB" % (s.f_bavail * s.f_frsize // 1048576)
    except Exception:
        pass
    try:
        d["batt"] = "batt %s%%" % open("/sys/class/power_supply/battery/capacity").read().strip()
        d["btemp"] = "btemp %.0fC" % (int(open("/sys/class/power_supply/battery/temp").read()) / 10.0)
        d["volt"] = "bvol %.2fV" % (int(open("/sys/class/power_supply/battery/voltage_now").read()) / 1000000.0)
        d["ma"] = "curr %dmA" % (int(open("/sys/class/power_supply/battery/current_now").read()) // 1000)
    except Exception:
        d["batt"] = "batt -"
    try:
        now = time.time()
        if now >= _wifi_cache[0]:
            _wifi_cache[0] = now + 5.0
            out = subprocess.check_output(["iw", "dev", "wlan0", "link"], timeout=2).decode()
            for line in out.splitlines():
                if "signal:" in line:
                    _wifi_cache[1] = line.split("signal:")[1].strip().replace(" ", "")
        if _wifi_cache[1]:
            d["wifi"] = "wifi %s" % _wifi_cache[1]
    except Exception:
        pass
    try:
        rx = tx = None
        for line in open("/proc/net/dev"):
            if line.strip().startswith("wlan0:"):
                f = line.split(":", 1)[1].split()
                rx, tx = int(f[0]), int(f[8])
        if rx is not None:
            now = time.time()
            pt, prx, ptx = _last_net
            _last_net[0], _last_net[1], _last_net[2] = now, rx, tx
            if pt and now > pt and rx >= prx and tx >= ptx:
                dt = now - pt
                d["net"] = "rx %s\ntx %s" % (_fmt_rate((rx - prx) / dt),
                                              _fmt_rate((tx - ptx) / dt))
            else:
                d["net"] = "rx -\ntx -"
    except Exception:
        pass
    try:
        up = float(open("/proc/uptime").read().split()[0])
        if up >= 86400:
            d["up"] = "up %dd%dh" % (up // 86400, up % 86400 // 3600)
        else:
            d["up"] = "up %dh%02dm" % (up // 3600, up % 3600 // 60)
    except Exception:
        pass
    order = ["cpu", "mem", "temp", "free", "batt", "btemp", "volt", "ma", "wifi", "net", "up"]
    return "\n".join(d[k] for k in order if k in d)


class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path == "/aircon-state":
            try:
                import ir_remote as ezcon
                body = ezcon.state_json().encode()
            except Exception:
                body = b"{}"
        elif self.path == "/hue-data":
            body = hue_data().encode()
        elif self.path == "/hue-pair":
            body = hue_pair().encode()
        elif self.path == "/device-list":
            body = device_list().encode()
        elif self.path == "/device-state" or self.path.startswith("/device-state?"):
            q = urllib.parse.parse_qs(self.path.partition("?")[2])
            body = device_state(q.get("device", [""])[0]).encode()
        elif self.path.startswith("/aquos-session?"):
            # Home.qml reports recorder screen moves: on=1
            # when the recorder screen appears (the state
            # load after it connects), on=0 when it is
            # left (FIN-close, never RST).
            q = urllib.parse.parse_qs(self.path.partition("?")[2])
            try:
                import appliances
                body = appliances.aquos_session(
                    q.get("on", ["0"])[0] == "1").encode()
            except Exception as exc:
                body = ("error: " + type(exc).__name__).encode()
        elif self.path == "/muse-reside":
            body = (b"on" if muse_residing() else b"off")
        elif self.path.startswith("/muse-reside?"):
            q = urllib.parse.parse_qs(self.path.partition("?")[2])
            if q.get("toggle", ["0"])[0] == "1":
                body = muse_reside_toggle().encode()
            else:
                body = (b"on" if muse_residing() else b"off")
        elif self.path == "/muse-device-control":
            body = (b"on" if muse_device_free() else b"off")
        elif self.path.startswith("/muse-device-control?"):
            q = urllib.parse.parse_qs(self.path.partition("?")[2])
            if q.get("toggle", ["0"])[0] == "1":
                body = muse_device_control_toggle().encode()
            else:
                body = (b"on" if muse_device_free() else b"off")
        elif self.path == "/beep":
            threading.Thread(target=beep, args=(1320,), daemon=True).start()
            body = b"ok"
        elif self.path == "/toggle":
            body = call_toggle().encode()
        elif self.path == "/ai-select" or self.path.startswith("/ai-select?"):
            q = urllib.parse.parse_qs(self.path.partition("?")[2])
            if "provider" in q:
                body = ai_select(q["provider"][0]).encode()
            else:
                body = ai_selected().encode()
        elif self.path.startswith("/ai?"):
            q = urllib.parse.parse_qs(self.path[4:])
            body = ai_toggle(q.get("provider", [""])[0]).encode()
        elif self.path == "/ai-status":
            body = ai_status().encode()
        elif self.path == "/volume":
            v = read_volume()
            body = ("%.1f %.1f" % (v["alarm_clock"], v["over_limit"])).encode()
        elif self.path.startswith("/volume?"):
            q = dict(part.split("=") for part in self.path[8:].split("&"))
            for key in ("alarm_clock", "over_limit"):
                if key in q:
                    write_volume(key, float(q[key]))
            v = read_volume()
            body = ("%.1f %.1f" % (v["alarm_clock"], v["over_limit"])).encode()
        elif self.path == "/alarm-stop":
            alarm_stop()
            body = b"stopping"
        elif self.path.startswith("/popup?"):
            q = urllib.parse.parse_qs(self.path[7:])
            globals()["popup_text"] = q.get("text", [""])[0]
            body = b"ok"
        elif self.path == "/popup":
            body = popup_text.encode()
        elif self.path == "/daemons":
            cmds = []
            for d in os.listdir("/proc"):
                if d.isdigit():
                    try:
                        cmds.append(open("/proc/" + d + "/cmdline", "rb").read().decode(errors="replace"))
                    except OSError:
                        pass
            def has(s):
                return any(s in c for c in cmds)
            lines = [
                "stock " + ("on" if has("QingSnow2App") else "OFF"),
                "screen " + ("on" if has("qmlscene") else "OFF"),
                "updater " + ("on" if has("state-updater") else "OFF"),
                "button on",
                "daemon " + ("on" if has("musegadget") and has("run") else "OFF"),
                "wake " + ("on" if wake_proc is not None and wake_proc.poll() is None else "OFF"),
                "call " + ("on" if running() else "off"),
            ]
            body = "\n".join(lines).encode()
        elif self.path == "/page-timeout":
            body = ("%g" % side_page_timeout_hours()).encode()
        elif self.path == "/status":
            # Also the screen heartbeat (see screen_watchdog).
            globals()["last_status_at"] = time.time()
            body = b"on" if (running() or ai_running()) else b"off"
        elif self.path == "/video-volume" or self.path.startswith("/video-volume?"):
            q = urllib.parse.parse_qs(self.path.partition("?")[2])
            if "v" in q:
                try:
                    v = max(0.0, min(1.0, float(q["v"][0])))
                except ValueError:
                    v = 0.3
                tmp = VIDEO_VOLUME_PATH + ".tmp"
                with open(tmp, "w") as f:
                    f.write("%.3f\n" % v)
                os.replace(tmp, VIDEO_VOLUME_PATH)
                if q.get("save", ["0"])[0] == "1":
                    # Bar released: persist as urlN.volume.
                    try:
                        idx = int(q.get("i", ["-1"])[0])
                    except ValueError:
                        idx = -1
                    entries = video_entries()
                    if 0 <= idx < len(entries):
                        save_video_volume(entries[idx]["n"],
                                          v * 100)
                body = ("%.3f" % v).encode()
            else:
                try:
                    body = open(VIDEO_VOLUME_PATH).read().strip().encode()
                except OSError:
                    body = b"0.300"
        elif self.path.startswith("/video-state"):
            # QML notifies video page open/close.
            # Pause the stock noise analysis while video
            # plays (1 s arecord/sox cycle stalls RTSP);
            # resume on close unless a call owns the mic.
            global video_on
            q = urllib.parse.parse_qs(self.path.partition("?")[2])
            video_on = q.get("on", ["0"])[0] == "1"
            if video_on:
                pause_noise()
            elif not running() and not ai_running():
                resume_noise()
            body = b"on" if video_on else b"off"
        elif self.path == "/log-state" or self.path.startswith("/log-state?"):
            # Diagnostic log saving toggle. The flag
            # file in RAM gates the qp*.log writes in the
            # GStreamer plugins; absent = not saving (the
            # default, so log writes cannot stall video).
            # Clock tap on the video page toggles it.
            q = urllib.parse.parse_qs(self.path.partition("?")[2])
            flag = "/tmp/qingping-log-enabled"
            on = os.path.exists(flag)
            if "toggle" in q:
                on = not on
            elif "on" in q:
                on = q["on"][0] == "1"
            if "toggle" in q or "on" in q:
                try:
                    if on:
                        open(flag, "w").close()
                    elif os.path.exists(flag):
                        os.remove(flag)
                except OSError:
                    pass
                on = os.path.exists(flag)
            body = b"on" if on else b"off"
        elif self.path == "/video-list":
            body = json.dumps(video_settings(video_entries())).encode()
        elif self.path == "/video-url" or self.path.startswith("/video-url?"):
            entries = video_entries()
            q = urllib.parse.parse_qs(self.path.partition("?")[2])
            try:
                idx = int(q.get("i", ["0"])[0])
            except ValueError:
                idx = 0
            entry = entries[idx] if 0 <= idx < len(entries) else {}
            body = pikvm_auth_url(entry.get("url", ""),
                                  entry.get("auth", "")).encode()
        elif self.path.startswith("/image?"):
            q = urllib.parse.parse_qs(self.path[7:])
            path = q.get("path", [""])[0]
            globals()["image_path"] = path if path.startswith("/tmp/") else ""
            body = b"ok"
        elif self.path == "/image":
            body = globals().get("image_path", "").encode()
        elif self.path == "/sysinfo":
            body = sysinfo().encode()
        elif self.path == "/micgain":
            body = ("%.1f" % read_mic_gain()).encode()
        elif self.path.startswith("/micgain?"):
            q = dict(part.split("=") for part in self.path[9:].split("&"))
            v = write_mic_gain(float(q.get("v", "1.0")))
            body = ("%.1f" % v).encode()
        elif self.path == "/mic":
            body = mic_level().encode()
        elif self.path == "/control" or self.path.startswith("/control?"):
            q = urllib.parse.parse_qs(urllib.parse.urlparse(self.path).query)
            body = control(q.get("device", [""])[0],
                           q.get("action", [""])[0],
                           q.get("group", [""])[0],
                           q.get("scene", [""])[0]).encode()
        else:
            self.send_response(404); self.end_headers(); return
        self.send_response(200)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)
    def log_message(self, *args):
        pass

# recorder: the recorder session is kept open in appliances;
# on SIGTERM (run-home.sh stopping this process) close it
# with FIN first. An RST makes the recorder refuse
# reconnects. Graceful close takes ~0.5s, inside the 1s
# before run-home.sh escalates to SIGKILL.
def _fin_exit(signum, frame):
    try:
        import appliances
        appliances.aquos_close()
    except Exception:
        pass
    os._exit(0)


signal.signal(signal.SIGTERM, _fin_exit)
signal.signal(signal.SIGINT, _fin_exit)
resume_noise()
threading.Thread(target=screen_watchdog, daemon=True).start()
threading.Timer(5.0, start_wake).start()
http.server.ThreadingHTTPServer(("127.0.0.1", 8765), Handler).serve_forever()
