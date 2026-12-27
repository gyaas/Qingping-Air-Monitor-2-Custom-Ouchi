import asyncio
import collections
import math
import os
import struct
import subprocess
import sys
import traceback
import threading
import time

FRAME_BYTES = 1920
DIAG_LOG = "/tmp/muse-audio-diag.log"
DIAG_MAX_BYTES = 256 * 1024
DIAG_GAP_SECONDS = 0.120
MIC_LEVEL_PATH = "/tmp/muse-mic-level"
MIC_SPEAK_RMS = 350

def _volume(key):
    import re
    try:
        text = open("/userdata/etc/alarmx.ini", "rb").read().decode("latin1")
    except OSError:
        return 0.8
    m = re.search(key + r"=\"?@Variant\((.*?)\)", text)
    if not m:
        return 0.8
    s = m.group(1); out = bytearray(); i = 0
    while i < len(s):
        if s[i] == "\\" and i + 1 < len(s):
            if s[i+1] == "0":
                out.append(0); i += 2; continue
            if s[i+1] == "x":
                out.append(int(s[i+2:i+4], 16)); i += 4; continue
        out.append(ord(s[i])); i += 1
    if len(out) >= 8:
        return max(0.0, min(1.0, struct.unpack(">f", bytes(out[4:8]))[0]))
    return 0.8

_vol_cache = {}
_vol_lock = threading.Lock()

def _volume_cached(key):
    now = time.monotonic()
    with _vol_lock:
        hit = _vol_cache.get(key)
        if hit is not None and now - hit[1] < 1.0:
            return hit[0]
    value = _volume(key)
    with _vol_lock:
        _vol_cache[key] = (value, now)
    return value


class AlsaLiveAudio:
    def __init__(self):
        self.queue_bytes = 128 * FRAME_BYTES
        self.output_latency = 0.2
        self.input_latency = 2.0
        self._capture = collections.deque(maxlen=8)
        self._capture_lock = threading.Lock()
        self._playback = collections.deque()
        self._staging = collections.deque()
        self._playback_bytes = 0
        self._staging_bytes = 0
        self._playback_lock = threading.Lock()
        self._closed = False
        self._mic_next = 0.0
        self._diag_init()
        self._rec = subprocess.Popen(
            ["arecord", "-q", "-t", "raw", "-f", "S16_LE", "-r", "24000", "-c", "1"],
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        # Do not hold the speaker while only listening for the wake word:
        # aplay is opened lazily by the playback loop and closed after
        # 2s of silence, so button beeps can use the speaker meanwhile.
        self._play = None
        self._play_idle_since = None
        self._muse_until = 0.0
        self._play_end = 0.0
        threading.Thread(target=self._capture_loop, daemon=True).start()
        threading.Thread(target=self._playback_loop, daemon=True).start()

    def _beep(self, freq):
        amp = 1125 * _volume("alarm_clock")
        pcm = b"".join(struct.pack("<h", int(amp * math.sin(2 * math.pi * freq * i / 24000))) for i in range(3600))
        with self._playback_lock:
            self._playback.append(pcm)
            self._playback_bytes += len(pcm)

    def call_started(self):
        # LiveAudio is created once before wake-word listening and reused for
        # every call, so the start beep cannot go in __init__ (it would sound
        # when listening starts). VoiceCall.run() calls this per call instead:
        # drop stale queued audio, then the beep is at the head of playback.
        discarded = self.flush()
        self._diag_init()
        self._beep(1320)
        self._diag_write(["%s call_start flushed=%d" % (self._diag_stamp(), discarded)])

    def _diag_init(self):
        self._diag_last = None
        self._diag_frames_total = 0
        self._diag_dropped_total = 0
        self._diag_frames_win = 0
        self._diag_dropped_win = 0
        self._diag_summary_at = None
        self._diag_drop_pending = 0
        self._diag_drop_logged_at = 0.0

    def _diag_stamp(self):
        now = time.time()
        return time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(now)) + ".%03d" % int(now * 1000 % 1000)

    def _diag_write(self, lines):
        try:
            try:
                size = os.path.getsize(DIAG_LOG)
            except OSError:
                size = 0
            with open(DIAG_LOG, "w" if size > DIAG_MAX_BYTES else "a") as f:
                f.write("\n".join(lines) + "\n")
        except OSError:
            pass

    def _diag_frame(self, now, chunk, prev_queue, queue, dropped):
        gap = None if self._diag_last is None else now - self._diag_last
        self._diag_last = now
        self._diag_frames_total += 1
        self._diag_frames_win += 1
        if dropped:
            self._diag_dropped_total += dropped
            self._diag_dropped_win += dropped
            self._diag_drop_pending += dropped
        lines = []
        if gap is not None and gap > DIAG_GAP_SECONDS:
            # underrun_ms: silence beyond what the queued audio could cover
            # (queue bytes / 48 = queued milliseconds at 24000 Hz mono s16).
            underrun = max(0.0, gap * 1000.0 - prev_queue / 48.0)
            lines.append("%s gap gap_ms=%d chunk=%d queue=%d prev_queue=%d underrun_ms=%d frames=%d dropped_total=%d" % (
                self._diag_stamp(), gap * 1000, chunk, queue, prev_queue,
                underrun, self._diag_frames_total, self._diag_dropped_total))
        if self._diag_drop_pending and now - self._diag_drop_logged_at >= 1.0:
            lines.append("%s drop dropped=%d dropped_total=%d queue=%d frames=%d" % (
                self._diag_stamp(), self._diag_drop_pending,
                self._diag_dropped_total, queue, self._diag_frames_total))
            self._diag_drop_pending = 0
            self._diag_drop_logged_at = now
        if self._diag_summary_at is None:
            self._diag_summary_at = now
        else:
            elapsed = now - self._diag_summary_at
            if elapsed >= 1.0:
                if elapsed <= 2.0:
                    try:
                        load = open("/proc/loadavg").read().split()[0]
                    except (OSError, IndexError):
                        load = "?"
                    lines.append("%s sum fps=%.1f win_ms=%d queue=%d frames=%d dropped_win=%d dropped_total=%d load=%s" % (
                        self._diag_stamp(), self._diag_frames_win / elapsed,
                        elapsed * 1000, queue, self._diag_frames_total,
                        self._diag_dropped_win, self._diag_dropped_total, load))
                self._diag_summary_at = now
                self._diag_frames_win = 0
                self._diag_dropped_win = 0
        if lines:
            self._diag_write(lines)

    def _write_mic_level(self, data):
        try:
            n = len(data) // 2
            if n <= 0:
                return
            samples = struct.unpack("<%dh" % n, data[:n * 2])
            rms = math.sqrt(sum(s * s for s in samples) / n)
            if rms <= 1.0:
                level = 0
            else:
                level = int(round((20.0 * math.log10(rms / 32768.0) + 60.0) * 100.0 / 60.0))
                level = max(0, min(100, level))
            speaking = 1 if rms >= MIC_SPEAK_RMS else 0
            tmp = MIC_LEVEL_PATH + ".tmp"
            with open(tmp, "w") as f:
                db = 20.0 * math.log10(rms / 32768.0) if rms > 1.0 else -60.0
                now_m = time.monotonic()
                # Speaking only while audio is queued or still playing
                # out (plus the 2s input-latency window). A stale
                # _muse_until alone must not keep the label on after
                # playback has actually finished.
                muse_speaking = 1 if (now_m < self._muse_until and
                                      (self.queued_bytes > 0 or now_m < self._play_end + 2.0)) else 0
                f.write("%d %d %.1f %d\n" % (level, speaking, max(-60.0, db), muse_speaking))
            os.replace(tmp, MIC_LEVEL_PATH)
        except Exception:
            pass

    def _mic_gain(self):
        now = time.monotonic()
        if now >= getattr(self, "_gain_next", 0.0):
            self._gain_next = now + 1.0
            try:
                v = float(open("/userdata/qingping-home/mic-gain.txt").read().strip())
                self._gain = max(0.5, min(3.0, v))
            except Exception:
                self._gain = 1.0
        return getattr(self, "_gain", 1.0)

    def _capture_loop(self):
        while not self._closed:
            data = self._rec.stdout.read(FRAME_BYTES)
            if not data:
                if self._closed:
                    return
                threading.Event().wait(0.5)
                self._rec = subprocess.Popen(
                    ["arecord", "-q", "-t", "raw", "-f", "S16_LE", "-r", "24000", "-c", "1"],
                    stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
                continue
            if len(data) < FRAME_BYTES:
                data += b"\0" * (FRAME_BYTES - len(data))
            now0 = time.monotonic()
            if now0 >= self._mic_next:
                self._mic_next = now0 + 0.1
                self._write_mic_level(data)
            gain = self._mic_gain()
            if gain != 1.0:
                import struct as _st
                n = len(data) // 2
                samples = _st.unpack("<%dh" % n, data[:n * 2])
                data = _st.pack("<%dh" % n, *[max(-32768, min(32767, int(x * gain))) for x in samples])
            with self._capture_lock:
                self._capture.append(data)

    def _playback_loop(self):
        while not self._closed:
            pcm = None
            with self._playback_lock:
                if self._playback_bytes < self.queue_bytes // 4:
                    while self._staging and self._playback_bytes < self.queue_bytes // 2:
                        chunk = self._staging.popleft()
                        self._staging_bytes -= len(chunk)
                        self._playback.append(chunk)
                        self._playback_bytes += len(chunk)
                if self._playback:
                    pcm = self._playback.popleft()
                    self._playback_bytes -= len(pcm)
            if pcm is None:
                if self._play is not None:
                    if self._play_idle_since is None:
                        self._play_idle_since = time.monotonic()
                    elif time.monotonic() - self._play_idle_since > 2.0:
                        try:
                            self._play.stdin.close()
                        except OSError:
                            pass
                        self._play = None
                        self._play_idle_since = None
                threading.Event().wait(0.005)
                continue
            self._play_idle_since = None
            if self._play is None:
                self._play = subprocess.Popen(
                    ["aplay", "-q", "-t", "raw", "-f", "S16_LE", "-r", "24000", "-c", "1"],
                    stdin=subprocess.PIPE, stderr=subprocess.DEVNULL)
            try:
                self._play.stdin.write(pcm)
                self._play.stdin.flush()
                # Estimated time this chunk finishes playing. The pipe
                # accepts audio faster than realtime, so accumulate
                # from the previous end instead of using now alone.
                self._play_end = max(time.monotonic(), self._play_end) + len(pcm) / 48000.0
            except (BrokenPipeError, OSError):
                if self._closed:
                    return
                threading.Event().wait(0.5)
                self._play = subprocess.Popen(
                    ["aplay", "-q", "-t", "raw", "-f", "S16_LE", "-r", "24000", "-c", "1"],
                    stdin=subprocess.PIPE, stderr=subprocess.DEVNULL)
                continue

    async def frames(self):
        with self._capture_lock:
            self._capture.clear()
        while True:
            if self._closed:
                raise OSError("audio device stopped")
            with self._capture_lock:
                data = self._capture.popleft() if self._capture else None
            if data is None:
                await asyncio.sleep(0.005)
            else:
                yield data

    @property
    def queued_bytes(self):
        with self._playback_lock:
            return self._playback_bytes + self._staging_bytes

    def write(self, pcm):
        if not pcm:
            return
        if len(pcm) % 2:
            pcm = pcm[:-1]
        while len(pcm) > FRAME_BYTES:
            self.write(pcm[:FRAME_BYTES])
            pcm = pcm[FRAME_BYTES:]
        if not pcm:
            return
        now = time.monotonic()
        gain = _volume_cached("over_limit")
        if gain < 0.999:
            samples = struct.unpack("<%dh" % (len(pcm)//2), pcm)
            pcm = struct.pack("<%dh" % len(samples), *[int(s*gain) for s in samples])
        dropped = 0
        with self._playback_lock:
            prev_queue = self._playback_bytes + self._staging_bytes
            while self._staging and self._staging_bytes + len(pcm) > self.queue_bytes * 3 // 4:
                old = self._staging.popleft()
                self._staging_bytes -= len(old)
                dropped += 1
            self._staging.append(bytes(pcm))
            self._staging_bytes += len(pcm)
            queue = self._playback_bytes + self._staging_bytes
        # Muse is speaking until queued audio plays out, plus the
        # 2s input-latency window after it. Near-silent frames (the
        # server may keep sending them after speech ends) must not
        # extend the window, or the label stays on forever.
        samples = struct.unpack("<%dh" % (len(pcm) // 2), pcm)
        rms = math.sqrt(sum(x * x for x in samples) / max(1, len(samples)))
        if rms >= 200.0:
            self._muse_until = now + queue / 48000.0 + 2.0
        try:
            self._diag_frame(now, len(pcm), prev_queue, queue, dropped)
        except Exception:
            pass
        return queue

    def flush(self):
        with self._playback_lock:
            discarded = self._playback_bytes + self._staging_bytes
            self._playback.clear()
            self._staging.clear()
            self._playback_bytes = 0
            self._staging_bytes = 0
            self._muse_until = 0.0
            self._play_end = 0.0
            return discarded

    def close(self):
        try:
            amp = 1125 * _volume("alarm_clock")
            pcm = b"".join(struct.pack("<h", int(amp * math.sin(2 * math.pi * 660 * i / 24000))) for i in range(7200))
            self._play.stdin.write(pcm)
            self._play.stdin.flush()
            time.sleep(1.2)
        except Exception:
            pass
        self._closed = True
        for proc in (self._rec, self._play):
            try:
                proc.terminate()
            except (OSError, AttributeError):
                pass

def main():
    import musegadget.voice_audio as voice_audio
    voice_audio.LiveAudio = AlsaLiveAudio
    from musegadget.voice_call import VoiceCall
    orig_event = VoiceCall._event
    async def event(self, ev):
        if ev.get("type") == "hatch.voice.call.start":
            ev = dict(ev, proactive_greeting_enabled=True)
        return await orig_event(self, ev)
    VoiceCall._event = event
    orig_init = VoiceCall.__init__
    state = {"text": ""}
    def popup_event(ev):
        name = type(ev).__name__
        if name == "TranscriptDelta":
            state["text"] += getattr(ev, "text", "") or ""
            text = state["text"]
        elif name == "TranscriptDone":
            text = getattr(ev, "text", None)
            state["text"] = ""
        else:
            return
        if text:
            import urllib.parse, urllib.request
            try:
                urllib.request.urlopen("http://127.0.0.1:8765/popup?text=" + urllib.parse.quote(text), timeout=2).read()
            except Exception:
                pass
    def init(self, *args, **kwargs):
        kwargs.setdefault("on_event", popup_event)
        kwargs["speech_timeout"] = None
        return orig_init(self, *args, **kwargs)
    VoiceCall.__init__ = init
    import musegadget.voice_call as _vc
    _vc.MAX_AUDIO_BYTES = _vc.SAMPLE_RATE * 2 * 120
    _vc.MAX_PLAYBACK_BYTES = _vc.SAMPLE_RATE * 2 * 120
    _orig_run = VoiceCall.run
    async def _run(self, *a, **k):
        try:
            output = a[1] if len(a) > 1 else k.get("output")
            if isinstance(output, AlsaLiveAudio):
                output.call_started()
        except Exception:
            pass
        try:
            return await _orig_run(self, *a, **k)
        except Exception:
            with open("/tmp/muse-trace.log", "a") as f:
                traceback.print_exc(file=f)
            raise
    VoiceCall.run = _run
    from musegadget.cli import main as cli_main
    try:
        return cli_main(sys.argv[1:])
    except Exception:
        traceback.print_exc()
        raise

if __name__ == "__main__":
    raise SystemExit(main())
