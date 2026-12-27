/* qppace_test.c - local verification of the wall clock pacer.
 *
 * Builds with plain gcc, no GStreamer:
 *   gcc -O2 -o qppace_test qppace_test.c qppace.c
 *
 * It replays recorded arrival patterns through the pacer and
 * through the "push as soon as it arrives" behaviour the elements
 * used before, and reports the difference.  The numbers printed
 * here are the numbers quoted in the handover.
 *
 * The second half checks the catch up path: a source that is
 * more than max_lag behind makes the pacer drop the frames up to
 * the next key frame, re-anchor the media clock on it and count
 * the skips - but only when the caller says that there is a
 * backlog to remove.
 */
#include <stdio.h>
#include <stdlib.h>
#include "qppace.h"

#define FRAME_US (1000000 / 30)   /* 30 fps */
#define GOP_FRAMES 60             /* a key frame every 2 s */

/* One media frame: media time, the wall time it arrived at and
 * whether it is a key frame. */
typedef struct {
    int64_t media_us;
    int64_t arrive_us;
    int key;
} Frame;

/* What the pacer did with a frame. */
typedef struct {
    int64_t push_us;       /* -1 when the frame was skipped */
    int64_t drift_us;      /* drift at that moment */
    int skipped;
} Out;

/* Replay the frames through the pacer.  The caller waits until
 * the target the pacer gives, exactly like the elements do.
 * can_skip says whether the media may be moved forward. */
static void
replay_paced (Frame * f, int n, Out * out, int64_t max_lag_us,
    int can_skip, QpPacer * stats)
{
    QpPacer p;
    int i;
    qp_pace_init (&p, max_lag_us);
    for (i = 0; i < n; i++) {
        int64_t now = f[i].arrive_us;
        int64_t target = qp_pace_target (&p, f[i].media_us, now);
        int pace = qp_pace_accept (&p, f[i].media_us, now, f[i].key,
            can_skip);
        if (pace == 0) {
            out[i].skipped = 1;
            out[i].push_us = -1;
            out[i].drift_us = p.drift_us;
            continue;
        }
        if (pace == 2)
            target = now;         /* re-anchored on the key frame */
        if (target > now)
            now = target;
        out[i].skipped = 0;
        out[i].push_us = now;
        out[i].drift_us = p.drift_us;
    }
    if (stats)
        *stats = p;
}

/* Replay frames the old way: pushed the moment they arrive. */
static void
replay_old (Frame * f, int n, int64_t * out)
{
    int i;
    for (i = 0; i < n; i++)
        out[i] = f[i].arrive_us;
}

static void
report (const char *name, Frame * f, int n, int64_t max_lag_us)
{
    int64_t *old = calloc ((size_t) n, sizeof (int64_t));
    Out *out = calloc ((size_t) n, sizeof (Out));
    QpPacer stats;
    int i, pushed = 0;
    int old_bursts = 0, new_bursts = 0, too_fast = 0;
    int64_t worst_old = 0, worst_new = 0;
    int64_t media_span, old_span, new_span = 0;
    int64_t last_push = 0, last_media = 0;

    replay_old (f, n, old);
    for (i = 1; i < n; i++) {
        int64_t gap = old[i] - old[i - 1];
        if (gap < 1000)
            old_bursts++;
        if (gap > worst_old)
            worst_old = gap;
    }
    media_span = f[n - 1].media_us - f[0].media_us;
    old_span = old[n - 1] - old[0];

    replay_paced (f, n, out, max_lag_us, 1, &stats);
    for (i = 0; i < n; i++) {
        if (out[i].skipped)
            continue;
        if (pushed) {
            int64_t gap = out[i].push_us - last_push;
            int64_t dmedia = f[i].media_us - last_media;
            if (gap < 1000)
                new_bursts++;
            if (gap > worst_new)
                worst_new = gap;
            /* The picture must never run faster than the media
             * timeline says. */
            if (gap < dmedia - 2000)
                too_fast++;
        }
        last_push = out[i].push_us;
        last_media = f[i].media_us;
        new_span = out[i].push_us - out[0].push_us;
        pushed++;
    }

    printf ("== %s ==\n", name);
    printf ("  frames              : %d (media span %.2fs, %.1f fps)\n",
            n, media_span / 1e6, (n - 1) / (media_span / 1e6));
    printf ("  old (push on arrival): wall span %.2fs -> %.1f fps, "
            "bursts(<1ms apart)=%d, longest gap %.0f ms\n",
            old_span / 1e6, (n - 1) / (old_span / 1e6),
            old_bursts, (double) (worst_old / 1000));
    printf ("  new (paced)          : %d pushed, %d skipped, "
            "wall span %.2fs -> %.1f fps, "
            "bursts(<1ms apart)=%d, longest gap %.0f ms\n",
            pushed, n - pushed, new_span / 1e6,
            pushed > 1 ? (pushed - 1) / (new_span / 1e6) : 0.0,
            new_bursts, (double) (worst_new / 1000));
    printf ("  -> rate error %.2f%%   burst frames removed: %d   "
            "frames played too fast: %d\n",
            100.0 * ((new_span - media_span) / (double) media_span),
            old_bursts - new_bursts, too_fast);
    printf ("  -> resyncs %lld skips %lld drift %.2f s "
            "lag %.2f s\n",
            (long long) stats.resyncs, (long long) stats.skips,
            (double) stats.drift_us / 1000000.0,
            (double) stats.total_lag_us / 1000000.0);
    free (old);
    free (out);
}

/* Build a frame list.  mode:
 *   0 steady: one frame every FRAME_US, arriving on time
 *   1 tcp burst: 12 frames arrive together, then idle 400ms
 *   2 stall: 60 frames on time, then a 3s gap, then on time
 *   3 slow source: frames arrive 40% later than their media time
 */
static Frame *
build (int mode, int *out_n)
{
    int cap = 4096, n = 0;
    Frame *f = malloc (sizeof (Frame) * (size_t) cap);
    int i;
    if (mode == 1) {
        int64_t media = 0, wall = 0;
        while (n < cap - 16) {
            for (i = 0; i < 12; i++) {
                f[n].media_us = media;
                f[n].arrive_us = wall;
                f[n].key = (media % (GOP_FRAMES * FRAME_US) == 0);
                media += FRAME_US;
                n++;
            }
            wall += 400000;
        }
    } else if (mode == 2) {
        int64_t media = 0, wall = 0;
        while (n < cap - 260) {
            for (i = 0; i < 60; i++) {
                f[n].media_us = media;
                f[n].arrive_us = wall;
                f[n].key = (media % (GOP_FRAMES * FRAME_US) == 0);
                media += FRAME_US;
                wall += FRAME_US;
                n++;
            }
            if (n > 60)
                break;
            wall += 3000000;     /* the stall */
        }
        /* Three more blocks on time, so that the key frame the
         * catch up lands on is inside the test data. */
        for (i = 0; i < 180; i++) {
            f[n].media_us = media;
            f[n].arrive_us = wall;
            f[n].key = (media % (GOP_FRAMES * FRAME_US) == 0);
            media += FRAME_US;
            wall += FRAME_US;
            n++;
        }
    } else if (mode == 3) {
        int64_t media = 0, wall = 0;
        while (n < cap - 4) {
            f[n].media_us = media;
            f[n].arrive_us = wall;
            f[n].key = (media % (GOP_FRAMES * FRAME_US) == 0);
            media += FRAME_US;
            wall += FRAME_US + (FRAME_US * 4) / 10;   /* 40% late */
            n++;
        }
    } else {
        int64_t media = 0, wall = 0;
        while (n < cap - 4) {
            f[n].media_us = media;
            f[n].arrive_us = wall;
            f[n].key = (media % (GOP_FRAMES * FRAME_US) == 0);
            media += FRAME_US;
            wall += FRAME_US;
            n++;
        }
    }
    *out_n = n;
    return f;
}

/* A source that is 40% late: the drift has to grow, the pacer
 * has to skip the frames up to the next key frame, re-anchor
 * there and start again with a drift of zero. */
static int
test_catch_up (void)
{
    int n, i, fails = 0, skipped = 0;
    Frame *f;
    Out *out;
    QpPacer stats;
    int64_t max_lag = 400000;      /* 0.4 s */
    int64_t max_drift = 0;

    f = build (3, &n);
    out = calloc ((size_t) n, sizeof (Out));
    replay_paced (f, n, out, max_lag, 1, &stats);

    for (i = 0; i < n; i++) {
        if (out[i].skipped)
            skipped++;
        if (out[i].drift_us > max_drift)
            max_drift = out[i].drift_us;
    }
    printf ("\n== catch up (source 40%% late, threshold %.1f s, "
            "backlog) ==\n", (double) max_lag / 1000000.0);
    printf ("  frames %d, skipped %d, resyncs %lld, "
            "max drift %.2f s\n",
            n, skipped, (long long) stats.resyncs,
            (double) max_drift / 1000000.0);

    if (stats.resyncs < 1) {
        printf ("  FAIL: the drift never triggered a catch up\n");
        fails++;
    }
    if (stats.skips < 1) {
        printf ("  FAIL: no frame was skipped\n");
        fails++;
    }
    {
        /* After a skip the next frame that is pushed has to be a
         * key frame: that is where the media lands. */
        int waiting = 0, ok = 1;
        for (i = 0; i < n; i++) {
            if (out[i].skipped) {
                waiting = 1;
                continue;
            }
            if (waiting) {
                if (!f[i].key) {
                    ok = 0;
                    break;
                }
                waiting = 0;
            }
        }
        if (!ok) {
            printf ("  FAIL: a frame after a skip was not a key "
                "frame\n");
            fails++;
        }
    }
    printf ("  %s\n", fails ? "FAIL" : "ok");
    free (f);
    free (out);
    return fails;
}

/* The same source, but the caller says there is no backlog to
 * remove (the source itself is the bottleneck): nothing may be
 * dropped, the lag is absorbed instead. */
static int
test_no_backlog (void)
{
    int n, i, fails = 0;
    Frame *f;
    Out *out;
    QpPacer stats;

    f = build (3, &n);
    out = calloc ((size_t) n, sizeof (Out));
    replay_paced (f, n, out, 400000, 0, &stats);

    printf ("\n== slow source without a backlog ==\n");
    printf ("  frames %d, skipped %lld, resyncs %lld, "
            "drift %.2f s\n",
            n, (long long) stats.skips, (long long) stats.resyncs,
            (double) stats.drift_us / 1000000.0);
    if (stats.skips != 0 || stats.resyncs != 0) {
        printf ("  FAIL: frames were dropped although there is no "
            "backlog\n");
        fails++;
    }
    if (stats.drift_us <= 0) {
        printf ("  FAIL: the drift was not measured\n");
        fails++;
    }
    /* Nothing may be lost: every frame has to be pushed. */
    for (i = 0; i < n; i++) {
        if (out[i].skipped) {
            printf ("  FAIL: frame %d was skipped\n", i);
            fails++;
            break;
        }
    }
    printf ("  %s\n", fails ? "FAIL" : "ok");
    free (f);
    free (out);
    return fails;
}

/* A source that turns late in the middle must not lose a frame:
 * the pacer absorbs the lateness and the picture keeps the media
 * rate. */
static int
test_absorb (void)
{
    int n, i, fails = 0;
    Frame *f;
    Out *out;
    QpPacer stats;
    int64_t lag = 200000;          /* 0.2 s late, every frame */

    f = build (0, &n);
    for (i = n / 2; i < n; i++)
        f[i].arrive_us += lag;
    out = calloc ((size_t) n, sizeof (Out));
    replay_paced (f, n, out, 2000000, 1, &stats);

    printf ("\n== absorb a lag of %.1f s that appears halfway ==\n",
            (double) lag / 1000000.0);
    printf ("  frames %d, skipped %lld, resyncs %lld, "
            "drift %.2f s\n",
            n, (long long) stats.skips, (long long) stats.resyncs,
            (double) stats.drift_us / 1000000.0);
    if (stats.skips != 0) {
        printf ("  FAIL: frames were dropped for a small lag\n");
        fails++;
    }
    if (stats.resyncs != 0) {
        printf ("  FAIL: the clock was resynced for a small lag\n");
        fails++;
    }
    if (stats.drift_us < lag - 50000 || stats.drift_us > lag + 50000) {
        printf ("  FAIL: the drift is %.2f s, expected about %.2f s\n",
            (double) stats.drift_us / 1000000.0,
            (double) lag / 1000000.0);
        fails++;
    }
    /* The picture must keep the media rate: the span of the
     * pushes has to match the media span plus the lag that was
     * absorbed. */
    {
        int64_t span = out[n - 1].push_us - out[0].push_us;
        int64_t media = f[n - 1].media_us - f[0].media_us;
        int64_t expect = media + stats.drift_us;
        printf ("  media span %.2f s, wall span %.2f s "
            "(expected %.2f s)\n",
            (double) media / 1000000.0, (double) span / 1000000.0,
            (double) expect / 1000000.0);
        if (span < expect - 100000 || span > expect + 100000) {
            printf ("  FAIL: the media rate was not kept\n");
            fails++;
        }
    }
    printf ("  %s\n", fails ? "FAIL" : "ok");
    free (f);
    free (out);
    return fails;
}

/* Device pattern (DASH demo, measured 2026-12-27): the
 * consumer has a backlog of fetched segments, so buffers are
 * always available; it waits for the pacer target, the wait
 * overshoots by up to 8 ms on the loaded device and each push
 * costs about 1 ms.  Video (30 fps) and audio (about 23.4 fps)
 * access units are interleaved by DTS, so successive media
 * gaps are often only a few ms.  Absorbing each excess into
 * the schedule made the drift grow about 0.65 s per 5 s and
 * skip to a key frame every 16-32 s.  The bounded catch up
 * must keep the average rate at the media rate with no skips
 * and no resyncs. */
static int
test_wait_overshoot (void)
{
    QpPacer p;
    int64_t now = 0, media_end = 180000000LL;  /* 180 s */
    int64_t v_next = 0, a_next = 66666;
    int64_t pushed = 0;
    unsigned rng = 12345;
    int fails = 0;

    qp_pace_init (&p, 2000000);
    while (v_next < media_end || a_next < media_end) {
        int video = a_next >= media_end ||
            (v_next < media_end && v_next <= a_next);
        int64_t media = video ? v_next : a_next;
        int key = video && (v_next % 2000000 < 33333);
        int64_t target = qp_pace_target (&p, media, now);
        int pace = qp_pace_accept (&p, media, now, key, 1);
        if (video)
            v_next += 33333;
        else
            a_next += 42667;
        if (pace == 0)
            continue;
        if (pace == 2)
            target = now;
        if (now < target) {
            rng = rng * 1103515245 + 12345;
            now = target + (int64_t) ((rng >> 16) % 8000);
        }
        now += 1000;              /* push cost */
        pushed++;
    }
    printf ("\n== wait overshoot with backlog (device DASH) ==\n");
    printf ("  pushed %lld, skipped %lld, resyncs %lld, "
            "wall %.2f s for %.2f s of media, drift %.2f s\n",
            (long long) pushed, (long long) p.skips,
            (long long) p.resyncs, (double) now / 1000000.0,
            (double) media_end / 1000000.0,
            (double) p.drift_us / 1000000.0);
    if (p.skips != 0 || p.resyncs != 0) {
        printf ("  FAIL: frames were skipped under wait "
                "overshoot\n");
        fails++;
    }
    if (now < media_end - 500000 || now > media_end + 500000) {
        printf ("  FAIL: the media rate was not kept\n");
        fails++;
    }
    printf ("  %s\n", fails ? "FAIL" : "ok");
    return fails;
}

int
main (void)
{
    int n, fails = 0;
    Frame *f;

    f = build (0, &n);
    report ("steady 30fps source", f, n, 2000000);
    free (f);

    f = build (1, &n);
    report ("bursty source (12 frames per 400ms, TCP like)", f, n,
        2000000);
    free (f);

    f = build (2, &n);
    report ("source with a 3s stall", f, n, 2000000);
    free (f);

    f = build (3, &n);
    report ("source that is always 40% late", f, n, 2000000);
    free (f);

    fails += test_absorb ();
    fails += test_catch_up ();
    fails += test_no_backlog ();
    fails += test_wait_overshoot ();

    printf ("\n%s\n", fails ? "SOME CHECKS FAILED" : "all checks ok");
    return fails ? 1 : 0;
}
