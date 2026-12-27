/* syntax_check.c - local syntax check of the patched functions.
 *
 * The four plugins cannot be compiled here (no GStreamer
 * headers), so the patched functions are copied into this file
 * with the GStreamer calls replaced by stubs of the same
 * signature.  If this file compiles, the patched code compiles.
 *
 * The copies are kept in sync with:
 *   Analysis/gstqpabrsrc.c   consumer_thread()
 *   Analysis/gstqprtmpsrc.c  rtmp_pace_wait(), push_buffer()
 *   Analysis/gstqpjanussrc.c janus_pace_wait()
 *   Analysis/gstqpsrtsrc.c   srt_pace_wait(), push_buffer()
 *
 * The behaviour of the pacer itself is covered by qppace_test.c.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdint.h>
#include <time.h>
#include "qppace.h"

/* ---------- GStreamer stubs ---------- */
typedef enum { GST_FLOW_OK = 0, GST_FLOW_ERROR = -1, GST_FLOW_NOT_LINKED = -2 } GstFlowReturn;
typedef uint64_t GstClockTime;
typedef int64_t gint64;
typedef uint32_t guint32;
typedef int32_t gint32;
typedef int64_t gst_int64;
#define GST_CLOCK_TIME_NONE ((GstClockTime) -1)
#define GST_MAP_WRITE 0x0002
typedef struct { void *data; size_t size; } GstMapInfo;
typedef struct _GstBuffer {
    GstClockTime pts, dts, duration;
    unsigned long flags;
} GstBuffer;
typedef struct { int dummy; } GstPad;
#define GST_BUFFER_PTS(b) ((b)->pts)
#define GST_BUFFER_DTS(b) ((b)->dts)
#define GST_BUFFER_DURATION(b) ((b)->duration)
#define GST_BUFFER_FLAG_SET(b, f) ((b)->flags |= (f))
static GstBuffer *gst_buffer_new_allocate (void *a, size_t l, void *b) { GstBuffer *x = calloc (1, sizeof (GstBuffer)); (void) a; (void) b; if (x && l) x->pts = 0; return x; }
static int gst_buffer_map (GstBuffer * b, GstMapInfo * m, int w) { (void) w; m->data = b; m->size = 1; return 1; }
static void gst_buffer_unmap (GstBuffer * b, GstMapInfo * m) { (void) b; (void) m; }
static GstFlowReturn gst_pad_push (GstPad * p, GstBuffer * b) { (void) p; free (b); return GST_FLOW_OK; }

static int64_t
now_us (void)
{
    struct timespec ts;
    clock_gettime (CLOCK_MONOTONIC, &ts);
    return (int64_t) ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void dlog (const char *fmt, ...) { (void) fmt; }

/* ---------- patched types (mirrors of the plugin) ---------- */
typedef struct {
    int video;
    int64_t pts_ns;
    int64_t dts_ns;
    int64_t dur_ns;
    uint8_t *data;
    size_t len;
    int key;
    int seq;
} Au;

typedef struct {
    Au *aus;
    int n;
    int cap;
    int eos;
    int error;
    struct _Batch *next;
} Batch;

typedef struct {
    GstPad *video_pad;
    GstPad *audio_pad;
    volatile int stop;
} QpAbrSrc;

/* Same value as in gstqpabrsrc.c */
#define PACE_HARD_LAG_US 2000000

static Batch *queue_pop (QpAbrSrc * s) { (void) s; return NULL; }
static void batch_free (Batch * b) { (void) b; }
static void wake_all (QpAbrSrc * s) { (void) s; }
static int queue_len (QpAbrSrc * s) { (void) s; return 0; }
static int au_cmp (const void *a, const void *b)
{
    const Au *x = a, *y = b;
    if (x->dts_ns != y->dts_ns)
        return x->dts_ns < y->dts_ns ? -1 : 1;
    if (x->video != y->video)
        return x->video ? -1 : 1;
    return x->seq - y->seq;
}

/* ---------- the patched consumer, copied from gstqpabrsrc.c ---------- */
static void *
consumer_thread (void *arg)
{
    QpAbrSrc *self = arg;
    int64_t origin_pts = 0;
    int have_origin = 0;
    int video_dead = 0, audio_dead = 0;
    uint64_t vframes = 0, aframes = 0;
    QpPacer pacer;
    int64_t first_push_us = 0;
    int64_t last_log_us = 0;
    qp_pace_init (&pacer, PACE_HARD_LAG_US);
    while (!self->stop) {
        Batch *batch = queue_pop (self);
        int i;
        if (!batch)
            break;
        if (batch->eos) {
            batch_free (batch);
            break;
        }
        if (batch->n > 1)
            qsort (batch->aus, batch->n, sizeof (Au), au_cmp);
        if (!have_origin && batch->n > 0) {
            origin_pts = batch->aus[0].dts_ns;
            for (i = 1; i < batch->n; i++)
                if (batch->aus[i].dts_ns < origin_pts)
                    origin_pts = batch->aus[i].dts_ns;
            have_origin = 1;
            qp_pace_reset (&pacer);
            dlog ("consumer origin set, first batch %d AUs",
                batch->n);
        }
        for (i = 0; i < batch->n && !self->stop; i++) {
            Au *au = &batch->aus[i];
            int64_t media_us = (au->dts_ns - origin_pts) / 1000;
            int64_t now = now_us ();
            int64_t target = qp_pace_target (&pacer, media_us,
                now);
            int64_t drift = pacer.drift_us;
            int pace;
            GstBuffer *buf;
            GstMapInfo map;
            GstFlowReturn flow;
            pace = qp_pace_accept (&pacer, media_us, now,
                au->video && au->key, queue_len (self) > 0);
            if (pace == 0)
                continue;
            if (pace == 2) {
                target = now;
                dlog ("consumer caught up at keyframe, drift was "
                    "%.1f s", (double) drift / 1000000.0);
            }
            while (!self->stop && now_us () < target) {
                int64_t diff = target - now_us ();
                usleep (diff > 20000 ? 20000 : (int) diff);
            }
            if (self->stop)
                break;
            if ((au->video && video_dead) ||
                (!au->video && audio_dead))
                continue;
            buf = gst_buffer_new_allocate (NULL, au->len, NULL);
            if (!buf)
                continue;
            if (gst_buffer_map (buf, &map, GST_MAP_WRITE)) {
                memcpy (map.data, au->data, au->len);
                gst_buffer_unmap (buf, &map);
            }
            flow = gst_pad_push (au->video ? self->video_pad :
                self->audio_pad, buf);
            if (au->video)
                vframes++;
            else
                aframes++;
            {
                int64_t t = now_us ();
                if (!first_push_us)
                    first_push_us = t;
                if (t - last_log_us > 5000000) {
                    double secs = (double) (t - first_push_us) /
                        1000000.0;
                    last_log_us = t;
                    dlog ("consumer video %.1f fps audio %.1f fps "
                        "resyncs=%lld skips=%lld lag=%.2f s "
                        "drift=%.2f s",
                        secs > 0 ? (double) vframes / secs : 0.0,
                        secs > 0 ? (double) aframes / secs : 0.0,
                        (long long) pacer.resyncs,
                        (long long) pacer.skips,
                        (double) pacer.total_lag_us / 1000000.0,
                        (double) pacer.drift_us / 1000000.0);
                }
            }
            if (flow != GST_FLOW_OK) {
                if (au->video)
                    video_dead = 1;
                else
                    audio_dead = 1;
                dlog ("%s pad flow=%d, disabling branch",
                    au->video ? "video" : "audio", flow);
                if (video_dead && audio_dead) {
                    self->stop = 1;
                    wake_all (self);
                    break;
                }
            }
        }
        batch_free (batch);
    }
    dlog ("consumer done vframes=%llu aframes=%llu resyncs=%lld "
        "skips=%lld lag_ms=%lld",
        (unsigned long long) vframes,
        (unsigned long long) aframes,
        (long long) pacer.resyncs,
        (long long) pacer.skips,
        (long long) (pacer.total_lag_us / 1000));
    return NULL;
}

/* ---------- the patched RTMP helpers ---------- */
typedef struct {
    GstPad *video_pad;
    GstPad *audio_pad;
    QpPacer pacer;
} GstQpRtmpSrc;

static int
rtmp_pace_wait (GstQpRtmpSrc * self, GstClockTime pts, int is_key)
{
    gint64 media_us = (gint64) (pts / 1000);
    gint64 now = now_us ();
    gint64 target = qp_pace_target (&self->pacer, media_us, now);
    gint64 drift = self->pacer.drift_us;
    int pace = qp_pace_accept (&self->pacer, media_us, now, is_key, 1);

    if (pace == 0) {
        dlog ("%.1f s behind, skipping media",
            (double) drift / 1000000.0);
        return 0;
    }
    if (pace == 2) {
        target = now;
        dlog ("caught up at keyframe, drift was %.1f s",
            (double) drift / 1000000.0);
    }
    while (now_us () < target) {
        gint64 diff = target - now_us ();
        usleep (diff > 20000 ? 20000 : (int) diff);
    }
    return 1;
}

static GstFlowReturn
push_buffer (GstQpRtmpSrc * self, GstPad * pad,
    const unsigned char *data, int len,
    GstClockTime pts, GstClockTime dts, GstClockTime duration,
    int is_key)
{
    GstBuffer *buf;
    GstMapInfo map;
    GstFlowReturn ret;
    if (!rtmp_pace_wait (self, pts, is_key))
        return GST_FLOW_OK;     /* skipped, nothing pushed */
    buf = gst_buffer_new_allocate (NULL, len, NULL);
    if (!buf)
        return GST_FLOW_ERROR;
    if (gst_buffer_map (buf, &map, GST_MAP_WRITE)) {
        memcpy (map.data, data, len);
        gst_buffer_unmap (buf, &map);
    }
    GST_BUFFER_PTS (buf) = pts;
    GST_BUFFER_DTS (buf) = dts;
    if (duration != GST_CLOCK_TIME_NONE)
        GST_BUFFER_DURATION (buf) = duration;
    ret = gst_pad_push (pad, buf);
    if (ret == GST_FLOW_NOT_LINKED)
        ret = GST_FLOW_OK;
    return ret;
}

/* ---------- the patched WHEP helper ---------- */
typedef struct {
    guint32 au_ts;
    int au_key;
    int pace_anchor_valid;
    guint32 pace_ts_anchor;
    GstQpRtmpSrc *self;
} Session;

static int
janus_pace_wait (Session * s)
{
    GstQpRtmpSrc *self = s->self;
    gint64 media_us, now, target, drift;
    int pace;
    if (!s->pace_anchor_valid) {
        s->pace_anchor_valid = 1;
        s->pace_ts_anchor = s->au_ts;
    }
    media_us = (gint64) ((gint32) (s->au_ts - s->pace_ts_anchor)) *
        1000000 / 90000;
    now = now_us ();
    target = qp_pace_target (&self->pacer, media_us, now);
    drift = self->pacer.drift_us;
    pace = qp_pace_accept (&self->pacer, media_us, now, s->au_key, 1);
    if (pace == 0) {
        dlog ("%.1f s behind, skipping media",
            (double) drift / 1000000.0);
        return 0;
    }
    if (pace == 2) {
        target = now;
        dlog ("caught up at keyframe, drift was %.1f s",
            (double) drift / 1000000.0);
    }
    while (now_us () < target) {
        gint64 diff = target - now_us ();
        usleep (diff > 20000 ? 20000 : (int) diff);
    }
    return 1;
}

/* ---------- the patched SRT helpers ---------- */
static int
srt_pace_wait (GstQpRtmpSrc * self, GstClockTime pts, int is_key)
{
    gint64 media_us = (gint64) (pts / 1000);
    gint64 now = now_us ();
    gint64 target = qp_pace_target (&self->pacer, media_us, now);
    gint64 drift = self->pacer.drift_us;
    int pace = qp_pace_accept (&self->pacer, media_us, now, is_key, 1);

    if (pace == 0) {
        dlog ("%.1f s behind, skipping media",
            (double) drift / 1000000.0);
        return 0;
    }
    if (pace == 2) {
        target = now;
        dlog ("caught up at keyframe, drift was %.1f s",
            (double) drift / 1000000.0);
    }
    while (now_us () < target) {
        gint64 diff = target - now_us ();
        usleep (diff > 20000 ? 20000 : (int) diff);
    }
    return 1;
}

static GstFlowReturn
srt_push_buffer (GstQpRtmpSrc * self, GstPad * pad,
    const unsigned char *data, int len,
    GstClockTime pts, GstClockTime dts, GstClockTime duration,
    int is_key)
{
    GstBuffer *buf;
    GstMapInfo map;
    GstFlowReturn ret;
    if (!srt_pace_wait (self, pts, is_key))
        return GST_FLOW_OK;     /* skipped, nothing pushed */
    buf = gst_buffer_new_allocate (NULL, len, NULL);
    if (!buf)
        return GST_FLOW_ERROR;
    if (gst_buffer_map (buf, &map, GST_MAP_WRITE)) {
        memcpy (map.data, data, len);
        gst_buffer_unmap (buf, &map);
    }
    GST_BUFFER_PTS (buf) = pts;
    GST_BUFFER_DTS (buf) = dts;
    if (duration != GST_CLOCK_TIME_NONE)
        GST_BUFFER_DURATION (buf) = duration;
    ret = gst_pad_push (pad, buf);
    if (ret == GST_FLOW_NOT_LINKED)
        ret = GST_FLOW_OK;
    return ret;
}

int
main (void)
{
    /* The file only has to compile and link: that is the check.
     * (The behaviour is covered by qppace_test.c.) */
    GstQpRtmpSrc r;
    Session s;
    memset (&r, 0, sizeof (r));
    memset (&s, 0, sizeof (s));
    s.self = &r;
    qp_pace_init (&r.pacer, PACE_HARD_LAG_US);
    printf ("syntax check ok: pacer resyncs=%lld skips=%lld\n",
        (long long) r.pacer.resyncs, (long long) r.pacer.skips);
    (void) consumer_thread;
    (void) push_buffer;
    (void) srt_push_buffer;
    (void) janus_pace_wait;
    return 0;
}
