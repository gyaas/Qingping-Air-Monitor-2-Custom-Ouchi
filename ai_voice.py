#!/usr/bin/env python3
# Other-provider realtime voice call for Qingping.
# Provider: gemini (Live API).
# The API key arrives via environment (AI_API_KEY) from
# muse-button.py, which reads it from the device-only
# credentials.json. The key is never logged or put in argv.
# Audio: arecord raw S16_LE mono in, aplay raw S16_LE
# 24000 Hz mono out (same path as the Muse call).
import asyncio
import base64
import concurrent.futures
import json
import math
import os
import struct
import subprocess
import sys
import time
import urllib.parse
import urllib.request

PROVIDER = sys.argv[1] if len(sys.argv) > 1 else ""
API_KEY = os.environ.get("AI_API_KEY", "")
MODEL = os.environ.get("AI_MODEL", "")
STATUS_PATH = "/tmp/ai-voice-status"
MIC_LEVEL_PATH = "/tmp/muse-mic-level"
MIC_SPEAK_RMS = 350

DEFAULT_MODELS = {
    "gemini": "models/gemini-4-live",
}
LABELS = {"gemini": "Gemini"}


def set_status(text):
    try:
        tmp = STATUS_PATH + ".tmp"
        with open(tmp, "w") as f:
            f.write(text + "\n")
        os.replace(tmp, STATUS_PATH)
    except OSError:
        pass


def popup(text):
    try:
        url = "http://127.0.0.1:8765/popup?text=" + urllib.parse.quote(text)
        urllib.request.urlopen(url, timeout=2).read()
    except Exception:
        pass


def mic_gain():
    try:
        v = float(open("/userdata/qingping-home/mic-gain.txt").read().strip())
    except Exception:
        v = 1.0
    return max(0.5, min(3.0, v))


_vol_cache = [None, 0.0]


def speaker_volume():
    # Same pseudo volume as the Muse call: notification
    # (over_limit) slider in alarmx.ini, cached 1s so slider
    # changes during a call take effect.
    now = time.monotonic()
    if _vol_cache[0] is not None and now - _vol_cache[1] < 1.0:
        return _vol_cache[0]
    value = 0.8
    try:
        import re
        text = open("/userdata/etc/alarmx.ini", "rb").read().decode("latin1")
        m = re.search(r"over_limit=\"?@Variant\((.*?)\)", text)
        if m:
            s = m.group(1)
            out = bytearray()
            i = 0
            while i < len(s):
                if s[i] == "\\" and i + 1 < len(s):
                    if s[i + 1] == "0":
                        out.append(0)
                        i += 2
                        continue
                    if s[i + 1] == "x":
                        out.append(int(s[i + 2:i + 4], 16))
                        i += 4
                        continue
                out.append(ord(s[i]))
                i += 1
            if len(out) >= 8:
                value = max(0.0, min(1.0,
                                     struct.unpack(">f", bytes(out[4:8]))[0]))
    except Exception:
        value = 0.8
    _vol_cache[0] = value
    _vol_cache[1] = now
    return value


def apply_gain(pcm, gain):
    if gain == 1.0 or not pcm:
        return pcm
    n = len(pcm) // 2
    samples = struct.unpack("<%dh" % n, pcm[:n * 2])
    out = [max(-32768, min(32767, int(s * gain))) for s in samples]
    return struct.pack("<%dh" % n, *out)


class Audio:
    # Echo gate: while speaker audio is playing (plus a tail),
    # mic input is replaced with silence so the provider does
    # not hear its own voice and answer itself. Same idea as
    # the Muse call input-latency window, shorter tail here
    # so the user can speak sooner after an answer ends.
    GATE_TAIL = 1.0

    def __init__(self, in_rate):
        self.in_rate = in_rate
        self.rec = None
        self.play = None
        self.play_lock = asyncio.Lock()
        self.play_end = 0.0
        # Silence the mic until the first greeting turn has
        # finished (deadline set in run_gemini), so room audio
        # cannot interrupt the first voice before it starts.
        self.gate_until = 0.0

    def mic_pcm(self, pcm):
        if time.monotonic() < max(self.play_end + self.GATE_TAIL,
                                  self.gate_until):
            return bytes(len(pcm))
        return pcm

    def write_mic_level(self, pcm):
        # Same file/format as the Muse call (qingping_live.py):
        # "level speaking db ai_speaking", raw pre-gain level.
        # Home.qml polls it via muse-button GET /mic.
        try:
            n = len(pcm) // 2
            if n <= 0:
                return
            samples = struct.unpack("<%dh" % n, pcm[:n * 2])
            rms = math.sqrt(sum(x * x for x in samples) / n)
            if rms <= 1.0:
                level = 0
                db = -60.0
            else:
                db = max(-60.0, 20.0 * math.log10(rms / 32768.0))
                level = int(round((db + 60.0) * 100.0 / 60.0))
                level = max(0, min(100, level))
            speaking = 1 if rms >= MIC_SPEAK_RMS else 0
            ai_speaking = 1 if time.monotonic() < self.play_end else 0
            tmp = MIC_LEVEL_PATH + ".tmp"
            with open(tmp, "w") as f:
                f.write("%d %d %.1f %d\n" % (level, speaking, db, ai_speaking))
            os.replace(tmp, MIC_LEVEL_PATH)
        except Exception:
            pass

    def start_rec(self):
        self.rec = subprocess.Popen(
            ["arecord", "-q", "-t", "raw", "-f", "S16_LE",
             "-r", str(self.in_rate), "-c", "1"],
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)

    async def read_mic(self, nbytes):
        loop = asyncio.get_event_loop()
        data = await loop.run_in_executor(None, self.rec.stdout.read, nbytes)
        return data or b""

    def start_play(self):
        # Pre-open aplay before the greeting is requested so
        # the first audio chunk is not clipped by player
        # startup (speaker open can take a moment).
        if self.play is None or self.play.poll() is not None:
            self.play = subprocess.Popen(
                ["aplay", "-q", "-t", "raw", "-f", "S16_LE",
                 "-r", "24000", "-c", "1"],
                stdin=subprocess.PIPE, stderr=subprocess.DEVNULL)

    async def play_pcm(self, pcm):
        if not pcm:
            return
        # Schedule playback end from chunk duration (24kHz
        # S16 mono); chunks may arrive ahead of playback.
        dur = len(pcm) / 2.0 / 24000.0
        self.play_end = max(time.monotonic(), self.play_end) + dur
        gain = speaker_volume()
        if gain < 0.999:
            pcm = apply_gain(pcm, gain)
        async with self.play_lock:
            self.start_play()
            loop = asyncio.get_event_loop()
            try:
                await loop.run_in_executor(None, self._write, pcm)
            except (BrokenPipeError, OSError):
                self.play = None

    def _write(self, pcm):
        self.play.stdin.write(pcm)
        self.play.stdin.flush()

    def stop(self):
        for p in (self.rec, self.play):
            if p is not None and p.poll() is None:
                try:
                    p.terminate()
                except OSError:
                    pass


async def run_gemini(audio):
    import websockets
    model = MODEL or DEFAULT_MODELS["gemini"]
    if not model.startswith("models/"):
        model = "models/" + model
    url = ("wss://generativelanguage.googleapis.com/ws/"
           "google.ai.generativelanguage.v1beta."
           "GenerativeService.BidiGenerateContent?key="
           + urllib.parse.quote(API_KEY))
    async with websockets.connect(url, max_size=8 * 1024 * 1024) as ws:
        await ws.send(json.dumps({"setup": {
            "model": model,
            "generationConfig": {"responseModalities": ["AUDIO"]},
            "outputAudioTranscription": {},
            # Explicit end-of-call signal: Gemini has no
            # built-in "call ended" message, so declare an
            # end_call function. The device ends the call
            # only when Gemini itself sends this toolCall;
            # conversation content is never inspected.
            "tools": [{"functionDeclarations": [{
                "name": "end_call",
                "description": (
                    "End the voice call. Call this only when "
                    "the user asks to end the call or the "
                    "conversation is finished, after saying "
                    "a brief goodbye."),
            }]}],
            "systemInstruction": {"parts": [{"text": (
                "You are a voice assistant on a small home "
                "monitor. Speak Japanese unless the user "
                "speaks another language. When the user asks "
                "to end the call, or you decide the "
                "conversation is finished, say a brief "
                "goodbye in the user's language and then "
                "call the end_call function. Do not call "
                "end_call at any other time. After calling "
                "end_call, do not ask further questions.")}]},
        }}))
        # Wait for setupComplete before sending anything else.
        # A greeting (or mic audio) sent before it can be
        # dropped by the server, which lost the first voice.
        deadline = time.monotonic() + 15.0
        while True:
            left = deadline - time.monotonic()
            if left <= 0:
                raise TimeoutError("setupComplete not received")
            msg = await asyncio.wait_for(ws.recv(), left)
            try:
                ev = json.loads(msg)
            except ValueError:
                continue
            if "setupComplete" in ev:
                break
        # Pre-open the speaker and keep the mic silent until
        # the greeting turn finishes (15s fallback deadline).
        audio.start_play()
        audio.gate_until = time.monotonic() + 15.0
        # First greeting turn; without it Gemini waits silently.
        await ws.send(json.dumps({"clientContent": {
            "turns": [{"role": "user", "parts": [
                {"text": "Greet the user briefly in Japanese."}]}],
            "turnComplete": True,
        }}))
        set_status("gemini on")
        popup("Gemini connected")

        async def sender():
            gain = mic_gain()
            while True:
                pcm = await audio.read_mic(3200)  # 100ms at 16kHz
                if not pcm:
                    return
                audio.write_mic_level(pcm)
                await ws.send(json.dumps({"realtimeInput": {
                    "audio": {
                        "data": base64.b64encode(
                            apply_gain(audio.mic_pcm(pcm), gain)).decode(),
                        "mimeType": "audio/pcm;rate=16000",
                    }}}))

        async def receiver():
            # Reply transcript -> popup, like the Muse call.
            # outputTranscription arrives in chunks; accumulate
            # per turn and re-popup so every reply (not just the
            # greeting) shows, even after the popup auto-hid or
            # was tapped away. Popup HTTP runs in an executor so
            # it cannot stall audio; throttled to 300ms.
            loop = asyncio.get_event_loop()
            # Single worker: popup texts stay in order.
            popup_pool = concurrent.futures.ThreadPoolExecutor(1)
            text = ""
            saw_transcription = False
            last_popup = 0.0
            # End-of-call state. end_pending is set only by
            # an explicit end_call toolCall from Gemini or
            # by a server goAway notice, never by looking
            # at what was said. The call then ends after
            # the current turn completes and its audio has
            # finished playing, with a hard deadline so a
            # missing turnComplete cannot hang the call.
            end_pending = False
            end_turn_done = False
            end_deadline = 0.0
            end_call_ids = set()
            go_away = False
            in_turn = False

            def request_end(source):
                nonlocal end_pending, end_turn_done, end_deadline
                if not end_pending:
                    print("ai-voice end requested: " + source,
                          flush=True)
                    # Silence the mic so room audio cannot
                    # start a new turn during the goodbye.
                    audio.gate_until = time.monotonic() + 60.0
                end_pending = True
                end_deadline = time.monotonic() + 20.0
                if not in_turn:
                    end_turn_done = True

            while True:
                now = time.monotonic()
                if end_pending and end_turn_done \
                        and now >= audio.play_end + 0.2:
                    return
                if end_pending and now >= end_deadline \
                        and now >= audio.play_end + 0.2:
                    return
                wait = None
                if end_pending:
                    target = end_deadline
                    if end_turn_done:
                        target = min(target, audio.play_end + 0.2)
                    wait = max(0.05, target - now)
                try:
                    if wait is None:
                        msg = await ws.recv()
                    else:
                        msg = await asyncio.wait_for(ws.recv(), wait)
                except asyncio.TimeoutError:
                    continue
                except Exception as exc:
                    # Server closed the socket: natural end
                    # of the call, not a failure.
                    if type(exc).__name__.startswith(
                            "ConnectionClosed"):
                        return
                    raise
                try:
                    ev = json.loads(msg)
                except ValueError:
                    continue
                tool_call = ev.get("toolCall") or {}
                for call in tool_call.get("functionCalls") or []:
                    if call.get("name") == "end_call":
                        if call.get("id"):
                            end_call_ids.add(call["id"])
                        request_end("end_call")
                cancel = ev.get("toolCallCancellation") or {}
                for cid in cancel.get("ids") or []:
                    end_call_ids.discard(cid)
                if cancel and not end_call_ids and not go_away \
                        and end_pending:
                    # User barged in and the server dropped
                    # the end_call: conversation continues.
                    end_pending = False
                    end_turn_done = False
                    audio.gate_until = 0.0
                    print("ai-voice end_call cancelled",
                          flush=True)
                if "goAway" in ev:
                    go_away = True
                    request_end("goAway")
                content = ev.get("serverContent") or {}
                chunk = (content.get("outputTranscription") or {}).get("text") or ""
                if chunk:
                    saw_transcription = True
                    text += chunk
                    in_turn = True
                turn = content.get("modelTurn") or {}
                for part in turn.get("parts") or []:
                    in_turn = True
                    if not saw_transcription and part.get("text"):
                        text += part["text"]
                    inline = part.get("inlineData") or {}
                    data = inline.get("data", "")
                    if data:
                        await audio.play_pcm(base64.b64decode(data))
                done = bool(content.get("turnComplete")
                            or content.get("generationComplete")
                            or content.get("interrupted"))
                now = time.monotonic()
                if text and (done or now - last_popup >= 0.3):
                    last_popup = now
                    loop.run_in_executor(popup_pool, popup, text)
                if done:
                    text = ""
                    saw_transcription = False
                    in_turn = False
                    if end_pending:
                        end_turn_done = True
                    else:
                        # Greeting (or any turn) finished:
                        # mic live.
                        audio.gate_until = 0.0

        tasks = [asyncio.ensure_future(sender()),
                 asyncio.ensure_future(receiver())]
        done, pending = await asyncio.wait(
            tasks, return_when=asyncio.FIRST_COMPLETED)
        for task in pending:
            task.cancel()
        for task in done:
            exc = task.exception()
            if exc is not None:
                raise exc


async def main():
    if PROVIDER not in LABELS or not API_KEY:
        set_status("off")
        return 2
    in_rate = 16000
    audio = Audio(in_rate)
    audio.start_rec()
    set_status(PROVIDER + " connecting")
    try:
        await run_gemini(audio)
    except Exception as exc:
        # Close reason / status only; strip anything key-like.
        detail = type(exc).__name__
        rcvd = getattr(exc, "rcvd", None)
        if rcvd is not None:
            detail += " %s %s" % (rcvd.code, rcvd.reason)
        elif getattr(exc, "response", None) is not None:
            detail += " HTTP %s" % exc.response.status_code
        detail = detail.replace(API_KEY, "***")[:180] if API_KEY else detail[:180]
        popup(LABELS[PROVIDER] + " call failed: " + detail)
        print("ai-voice %s failed: %s" % (PROVIDER, detail), flush=True)
        return 1
    finally:
        audio.stop()
        set_status("off")
    return 0


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
