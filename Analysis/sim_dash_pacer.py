#!/usr/bin/env python3
"""End to end simulation of the qpdashsrc producer/consumer.

Models the real code paths of Analysis/gstqpabrsrc.c:

  producer : fetches a DASH segment pair (video + audio) every
             FETCH_MS milliseconds of wall clock and puts the
             batch in a queue of at most Q_MAX batches (6 before
             the patch, 12 after).
  consumer : pops a batch, walks its access units and pushes them
             to the sink.

Two consumer algorithms are compared:

  old : the old absolute schedule.
        target = start_mono + rel - 750 ms, and past 6 s of lag
        everything up to the next key frame is dropped.
  new : the wall clock pacer (qppace.h).
        - the buffers go out at the rate of the media timeline,
          a late buffer is absorbed and nothing is dropped;
        - the drift between the media that was handed over and
          the wall clock is measured separately;
        - when the drift passes PACE_HARD_LAG_US and there is a
          backlog of unplayed segments, the media is moved
          forward to the next key frame (the audio in between is
          skipped as well) and the clock is re-anchored there.

The numbers printed are the ones that matter for the bug:
  video fps     - frames that reach the screen per second
  dropped       - video frames never shown ("the frames skip")
  fast forward  - frames shown less than 20 ms apart (a burst)
  freezes       - gaps of more than 200 ms with no frame
"""
import sys

FRAME_US = 1000000 // 30
KEY_EVERY = 60          # a key frame every 2 s, like the BBB DASH
LEAD_US = 750000
HARD_LAG_US = 6000000       # the old 6 s drop
PACE_HARD_LAG_US = 2000000  # the pacer drift limit
END_US = 60 * 1000000


def make_batch(media_start, seg_us):
    """One DASH segment: 120 video AUs (4 s) plus the audio AUs.

    All times are microseconds."""
    batch = []
    nframes = int(seg_us / FRAME_US)
    for i in range(nframes):
        batch.append((media_start + i * FRAME_US, True,
                      (i % KEY_EVERY) == 0))
    for i in range(nframes // 4):
        batch.append((media_start + i * (FRAME_US * 4), False, True))
    batch.sort(key=lambda a: a[0])
    return batch


class Pacer:
    """The pacer of Analysis/qppace.c, in Python."""

    def __init__(self, max_lag_us):
        self.max_lag_us = max_lag_us
        self.have_anchor = False
        self.last_media = 0
        self.last_push = 0
        self.have_drift = False
        self.drift_media = 0
        self.drift_wall = 0
        self.drift = 0
        self.catching_up = False
        self.resyncs = 0
        self.skips = 0

    def target(self, media, now):
        if not self.have_anchor:
            self.have_anchor = True
            self.last_media = media
            self.last_push = now
            self.have_drift = True
            self.drift_media = media
            self.drift_wall = now
            self.drift = 0
            return now
        target = self.last_push + (media - self.last_media)
        effective = now if now > target else target
        self.last_media = media
        self.last_push = effective
        self.drift = ((effective - self.drift_wall) -
                      (media - self.drift_media))
        return target

    def resync(self, media, now):
        self.have_anchor = True
        self.last_media = media
        self.last_push = now
        self.have_drift = True
        self.drift_media = media
        self.drift_wall = now
        self.drift = 0
        self.resyncs += 1

    def accept(self, media, now, is_key, can_skip):
        if self.catching_up:
            if not is_key:
                self.skips += 1
                return 0
            self.catching_up = False
            self.resync(media, now)
            return 2
        if can_skip and self.max_lag_us > 0 and \
                self.drift > self.max_lag_us:
            if not is_key:
                self.catching_up = True
                self.skips += 1
                return 0
            self.catching_up = False
            return 1
        return 1


class Sim:
    def __init__(self, fetch_ms, q_max, seg_s=4.0, spike=None,
                 cost_us=0):
        self.fetch_ms = fetch_ms
        self.q_max = q_max
        self.seg_us = int(seg_s * 1000000)
        # spike = (every_n_fetches, spike_ms): a CDN hiccup
        self.spike = spike
        # cost_us: the time the pipeline needs for one access unit
        # (the decoder of the device).  0 means the device keeps up.
        self.cost_us = cost_us
        self.fetches = 0

    def run(self, algo):
        now = 0
        queue = []
        next_fetch = 0
        media_clock = 0
        origin = None
        start_mono = 0
        drop_mode = False
        vpush, apush = [], []
        dropped = 0
        bursts = 0
        freezes = 0
        last_v = None
        run_frames = 0
        pacer = Pacer(PACE_HARD_LAG_US)

        while now < END_US:
            # producer: fetch every fetch_ms of wall clock
            while next_fetch <= now:
                if len(queue) < self.q_max:
                    queue.append(make_batch(media_clock, self.seg_us))
                    media_clock += self.seg_us
                self.fetches += 1
                cost = self.fetch_ms
                if self.spike and self.fetches % self.spike[0] == 0:
                    cost = self.spike[1]
                # the fetch times keep their own schedule, so a
                # slow consumer lets the producer catch up
                next_fetch += cost * 1000
            if not queue:
                now = min(END_US, now + 1000)
                continue
            batch = queue.pop(0)
            if origin is None:
                origin = batch[0][0]
            for dts, is_video, key in batch:
                rel = dts - origin        # microseconds
                if algo == "old":
                    target = start_mono + rel - LEAD_US
                    if target < now - HARD_LAG_US:
                        drop_mode = True
                    if drop_mode:
                        if is_video and key and target >= now - HARD_LAG_US:
                            drop_mode = False
                            start_mono = now - rel + LEAD_US
                            target = now
                        else:
                            if is_video:
                                dropped += 1
                            continue
                    if start_mono == 0:
                        start_mono = now
                        target = now
                else:
                    media = rel
                    target = pacer.target(media, now)
                    # a backlog of unplayed segments can be removed,
                    # a source that is itself too slow cannot
                    pace = pacer.accept(media, now, is_video and key,
                                         len(queue) > 0)
                    if pace == 0:
                        if is_video:
                            dropped += 1
                        continue
                    if pace == 2:
                        target = now
                while now < target:
                    now = min(target, now + 20000)
                push_at = now
                now += self.cost_us    # the pipeline needs its time
                if is_video:
                    if last_v is not None:
                        gap = push_at - last_v
                        # a visible fast forward: three frames or
                        # more inside 20 ms
                        if gap < 20000:
                            run_frames += 1
                            if run_frames == 3:
                                bursts += 1
                        else:
                            run_frames = 0
                        if gap > 200000:
                            freezes += 1
                    else:
                        run_frames = 0
                    vpush.append(push_at)
                    last_v = push_at
                else:
                    apush.append(push_at)

        wall = (vpush[-1] - vpush[0]) / 1e6 if len(vpush) > 1 else 0
        return {
            "vshown": len(vpush),
            "vfps": (len(vpush) - 1) / wall if wall else 0.0,
            "ashown": len(apush),
            "dropped": dropped,
            "bursts": bursts,
            "freezes": freezes,
            "resyncs": pacer.resyncs,
            "skips": pacer.skips,
        }


def show(title, fetch_ms, q_max, spike=None, cost_us=0):
    s = Sim(fetch_ms, q_max, spike=spike, cost_us=cost_us)
    old = s.run("old")
    new = s.run("new")
    print("== %s ==" % title)
    print("   segment fetch %d ms, producer queue %d batches "
          "(%d s of look ahead), pipeline %d us per access unit" %
          (fetch_ms, q_max, q_max * 4, cost_us))
    print("   old : video %5.1f fps  shown %5d  dropped %4d  "
          "fast forward %5d  freezes %3d" %
          (old["vfps"], old["vshown"], old["dropped"], old["bursts"],
           old["freezes"]))
    print("   new : video %5.1f fps  shown %5d  dropped %4d  "
          "fast forward %5d  freezes %3d  resyncs %2d  skips %3d" %
          (new["vfps"], new["vshown"], new["dropped"], new["bursts"],
           new["freezes"], new["resyncs"], new["skips"]))
    print()


def main():
    print("60 s of wall clock, 30 fps source, 4 s DASH segments "
          "(BBB layout), key frame every 2 s\n")
    show("producer keeps up", 500, 12)
    show("producer just keeps up", 2000, 12)
    show("producer too slow (far CDN), queue 12", 4000, 12)
    show("producer too slow (far CDN), queue 6", 4000, 6)
    show("producer very slow", 6000, 12)
    show("CDN hiccup: 300 ms, every 5th fetch 6 s", 300, 12,
         spike=(5, 6000))
    # the device cannot decode 30 fps: the pipeline needs 40 ms
    # per access unit (25 fps).  The backlog grows, the drift
    # grows and the media is moved forward to the next key frame.
    show("device too slow: 40 us per access unit", 500, 12,
         cost_us=40000)
    show("device too slow: 45 us per access unit", 500, 12,
         cost_us=45000)


if __name__ == "__main__":
    main()
