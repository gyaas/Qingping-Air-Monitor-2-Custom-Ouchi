/* SRT caller source for Qingping Air Monitor 2.
 * The device GStreamer has no srtsrc and no tsdemux, so
 * this element links libsrt (static, cross-built, see
 * build-qpsrtsrc.sh) and demuxes MPEG-TS itself:
 * video: video/x-h264 byte-stream alignment=au
 * (Annex-B access units from PES, keyframe wait
 * after connect/reconnect)
 * audio: audio/mpeg mpegversion=4 stream-format=adts
 * (AAC ADTS frames split out of PES), or
 * audio/mpeg mpegversion=1 layer=3 (MP3).
 * Payload must be MPEG-TS (the normal SRT live payload).
 * HEVC video, AC-3 and AAC-LATM (stream type 0x11) are
 * detected and logged but not emitted: the device cannot
 * decode HEVC/AC-3, and LATM is not implemented (ffmpeg /
 * OBS SRT output uses ADTS, stream type 0x0F).
 * Location: srt://host:port?streamid=...&passphrase=...
 * &latency=200
 * Caller mode only (mode=listener / rendezvous rejected).
 * latency is milliseconds; a value >= 10000 is treated as
 * microseconds (ffmpeg style) and divided by 1000.
 * Encryption: depends on the libsrt build. See
 * build-qpsrtsrc.sh; if built without encryption a
 * passphrase in the URL is rejected with a log line
 * instead of silently connecting in the clear.
 * Reconnects internally (property retries, -1 = forever)
 * and keeps PTS continuous across reconnects.
 * Log: /tmp/qpsrt.log (RAM). Stream id and passphrase are
 * never logged; only host:port.
 * ASCII only. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <netdb.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <gst/gst.h>
#include "qppace.h"

#include <srt/srt.h>

/* Drift that is still absorbed silently. Above it the media is
 * moved forward to the next key frame, so that the audio and the
 * picture stay on the same media time. The value has to be at
 * least as large as the GOP of the stream, otherwise the jump
 * would move the picture ahead of the real time reference. The
 * same value is used by the ABR, RTMP and WHEP elements. */
#define PACE_HARD_LAG_US 2000000

GST_DEBUG_CATEGORY_STATIC (gst_qp_srt_src_debug);
#define GST_CAT_DEFAULT gst_qp_srt_src_debug

#define GST_TYPE_QP_SRT_SRC (gst_qp_srt_src_get_type())
G_DECLARE_FINAL_TYPE (GstQpSrtSrc, gst_qp_srt_src, GST,
 QP_SRT_SRC, GstElement)

enum { PROP_0, PROP_LOCATION, PROP_RETRIES, PROP_TIMEOUT };

struct _GstQpSrtSrc {
 GstElement element;
 GstPad *video_pad;
 GstPad *audio_pad;
 gchar *location;
 gint retries;
 gint timeout_sec;
 pthread_t thread;
 gboolean thread_running;
 volatile int stop;
 volatile int srt_sock;
 gboolean status_failed; /* keep failure text on screen */
 /* Persistent across reconnects. */
 gboolean video_caps_sent;
 gboolean audio_caps_sent;
 int audio_caps_kind; /* 0 none 1 adts 2 mp3 */
 int audio_rate;
 int audio_channels;
 gboolean offset_valid;
 gint64 offset_ns; /* out = ts_ns + offset_ns */
 gint64 last_out_ns;
 /* Wall clock pacer: hands the buffers over at the rate of
 * the media clock instead of the rate the socket delivers
 * them. See qppace.h. */
 QpPacer pacer;
};

G_DEFINE_TYPE (GstQpSrtSrc, gst_qp_srt_src, GST_TYPE_ELEMENT);

static GstStaticPadTemplate video_template =
 GST_STATIC_PAD_TEMPLATE ("video", GST_PAD_SRC, GST_PAD_ALWAYS,
 GST_STATIC_CAPS ("video/x-h264, stream-format=(string)byte-stream, "
 "alignment=(string)au"));
static GstStaticPadTemplate audio_template =
 GST_STATIC_PAD_TEMPLATE ("audio", GST_PAD_SRC, GST_PAD_ALWAYS,
 GST_STATIC_CAPS ("audio/mpeg, mpegversion=(int){ 1, 4 }"));

/* ---------- helpers ---------- */

static gint64
now_us (void)
{
 struct timespec ts;
 clock_gettime (CLOCK_MONOTONIC, &ts);
 return (gint64) ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}


/* log saving toggle: diagnostic log writes only
 * while /tmp/qingping-log-enabled exists (RAM flag set
 * from the video page clock tap via muse-button).
 * Default off so log I/O cannot stall playback.
 * Checked at most once a second. */
static int
qp_log_enabled (void)
{
 static int cached = -1;
 static long long checked_at = 0;
 struct timespec ts;
 long long now;
 clock_gettime (CLOCK_MONOTONIC, &ts);
 now = (long long) ts.tv_sec;
 if (cached < 0 || now != checked_at) {
 checked_at = now;
 cached = access ("/tmp/qingping-log-enabled", F_OK) == 0;
 }
 return cached;
}

static void
dlog (const char *fmt, ...)
{
 if (!qp_log_enabled ())
 return;
 FILE *f = fopen ("/tmp/qpsrt.log", "a");
 va_list ap;
 struct timespec ts;
 if (!f)
 return;
 clock_gettime (CLOCK_MONOTONIC, &ts);
 fprintf (f, "[%lld.%03lld] ", (long long) ts.tv_sec,
 (long long) (ts.tv_nsec / 1000000));
 va_start (ap, fmt);
 vfprintf (f, fmt, ap);
 va_end (ap);
 fputc ('\n', f);
 fclose (f);
}

static int
hexval (char c)
{
 if (c >= '0' && c <= '9')
 return c - '0';
 if (c >= 'a' && c <= 'f')
 return c - 'a' + 10;
 if (c >= 'A' && c <= 'F')
 return c - 'A' + 10;
 return -1;
}

static void
pct_decode (char *s)
{
 char *r = s, *w = s;
 while (*r) {
 if (*r == '%' && hexval (r[1]) >= 0 && hexval (r[2]) >= 0) {
 *w++ = (char) (hexval (r[1]) * 16 + hexval (r[2]));
 r += 3;
 } else {
 *w++ = *r++;
 }
 }
 *w = '\0';
}

/* On-screen status : the element reconnects forever
 * and never posts an element error, so a dead server showed
 * a black screen with no message. The current state is
 * written to a RAM file that VideoLayer.qml polls while an
 * SRT channel is open. No stream id / passphrase in it. */
static void
status_write (const char *text)
{
 FILE *f = fopen ("/tmp/qpsrt-status.txt", "w");
 if (f) {
 fputs (text, f);
 fclose (f);
 }
}

/* ---------- URL ---------- */

typedef struct {
 char host[256];
 int port;
 char streamid[512];
 char passphrase[128];
 int latency_ms;
 int mode_bad;
} SrtUrl;

static int
parse_url (const char *url, SrtUrl * u)
{
 const char *p, *q;
 char authority[512];
 int n;
 memset (u, 0, sizeof (*u));
 u->port = 9000;
 u->latency_ms = 200;
 if (!strncasecmp (url, "srt://", 6))
 p = url + 6;
 else
 return -1;
 q = p;
 while (*q && *q != '/' && *q != '?')
 q++;
 n = (int) (q - p);
 if (n <= 0 || n >= (int) sizeof (authority))
 return -1;
 memcpy (authority, p, n);
 authority[n] = '\0';
 if (authority[0] == '[') {
 char *close = strchr (authority, ']');
 if (!close || close - authority - 1 >=
 (int) sizeof (u->host))
 return -1;
 memcpy (u->host, authority + 1, close - authority - 1);
 u->host[close - authority - 1] = '\0';
 if (close[1] == ':')
 u->port = atoi (close + 2);
 } else {
 char *colon = strrchr (authority, ':');
 if (colon) {
 n = (int) (colon - authority);
 if (n <= 0 || n >= (int) sizeof (u->host))
 return -1;
 memcpy (u->host, authority, n);
 u->host[n] = '\0';
 u->port = atoi (colon + 1);
 } else {
 if (strlen (authority) >= sizeof (u->host))
 return -1;
 strcpy (u->host, authority);
 }
 }
 pct_decode (u->host);
 if (u->port <= 0 || u->port > 65535)
 return -1;
 /* Query parameters. A path component, if present, is
 * ignored (some tools write srt://host:port/stream). */
 q = strchr (url, '?');
 if (q) {
 char query[2048];
 char *save = NULL, *tok;
 if (strlen (q + 1) >= sizeof (query))
 return -1;
 strcpy (query, q + 1);
 for (tok = strtok_r (query, "&", &save); tok;
 tok = strtok_r (NULL, "&", &save)) {
 char *eq = strchr (tok, '=');
 if (!eq)
 continue;
 *eq = '\0';
 pct_decode (eq + 1);
 if (!strcasecmp (tok, "streamid")) {
 if (strlen (eq + 1) < sizeof (u->streamid))
 strcpy (u->streamid, eq + 1);
 } else if (!strcasecmp (tok, "passphrase")) {
 if (strlen (eq + 1) < sizeof (u->passphrase))
 strcpy (u->passphrase, eq + 1);
 } else if (!strcasecmp (tok, "latency")) {
 long v = atol (eq + 1);
 if (v >= 10000)
 v /= 1000; /* ffmpeg microseconds */
 if (v > 0 && v <= 60000)
 u->latency_ms = (int) v;
 } else if (!strcasecmp (tok, "mode")) {
 if (strcasecmp (eq + 1, "caller") != 0)
 u->mode_bad = 1;
 }
 /* Unknown parameters are ignored. */
 }
 }
 return 0;
}

/* ---------- MPEG-TS demux (minimal) ---------- */

#define TS_PACKET 188
#define MAX_PES (2 * 1024 * 1024)

typedef struct {
 int pid;
 int stream_type; /* PMT stream_type, -1 unknown */
 int is_video;
 int is_audio;
 unsigned char *buf; /* PES payload being assembled */
 int len;
 int cap;
 int pes_started;
 gint64 pts_90k; /* unwrapped, -1 unknown */
 gint64 dts_90k;
 int cc; /* continuity counter, -1 none */
 guint64 packets;
 guint64 cc_errors;
} EsStream;

typedef struct {
 GstQpSrtSrc *self;
 /* TS sync / reassembly */
 unsigned char *tsbuf;
 int tslen;
 int tscap;
 int synced;
 guint64 ts_packets;
 guint64 sync_losses;
 /* tables */
 int pmt_pid;
 EsStream video;
 EsStream audio;
 int logged_hevc;
 int logged_latm;
 int logged_other;
 /* output state */
 int need_key;
 guint64 video_frames;
 guint64 audio_frames;
 gint64 last_pts_90k; /* for 33-bit unwrap */
 gint64 pts_wrap; /* accumulated 2^33 units */
 gint64 last_media_us;
} Session;

static void
send_segment (GstPad * pad)
{
 GstSegment segment;
 gst_segment_init (&segment, GST_FORMAT_TIME);
 gst_pad_push_event (pad, gst_event_new_segment (&segment));
}

static void
ensure_video_caps (Session * s)
{
 GstQpSrtSrc *self = s->self;
 GstCaps *caps;
 if (self->video_caps_sent)
 return;
 caps = gst_caps_new_simple ("video/x-h264",
 "stream-format", G_TYPE_STRING, "byte-stream",
 "alignment", G_TYPE_STRING, "au", NULL);
 gst_pad_push_event (self->video_pad, gst_event_new_caps (caps));
 gst_caps_unref (caps);
 send_segment (self->video_pad);
 self->video_caps_sent = TRUE;
}

/* kind: 1 AAC ADTS, 2 MP3 */
static void
ensure_audio_caps (Session * s, int kind, int rate, int channels)
{
 GstQpSrtSrc *self = s->self;
 GstCaps *caps;
 if (self->audio_caps_sent && self->audio_caps_kind == kind &&
 self->audio_rate == rate &&
 self->audio_channels == channels)
 return;
 if (kind == 1) {
 caps = gst_caps_new_simple ("audio/mpeg",
 "mpegversion", G_TYPE_INT, 4,
 "stream-format", G_TYPE_STRING, "adts",
 "rate", G_TYPE_INT, rate,
 "channels", G_TYPE_INT, channels, NULL);
 } else {
 caps = gst_caps_new_simple ("audio/mpeg",
 "mpegversion", G_TYPE_INT, 1,
 "layer", G_TYPE_INT, 3,
 "rate", G_TYPE_INT, rate,
 "channels", G_TYPE_INT, channels, NULL);
 }
 gst_pad_push_event (self->audio_pad, gst_event_new_caps (caps));
 gst_caps_unref (caps);
 if (!self->audio_caps_sent)
 send_segment (self->audio_pad);
 self->audio_caps_sent = TRUE;
 self->audio_caps_kind = kind;
 self->audio_rate = rate;
 self->audio_channels = channels;
 dlog ("audio caps kind=%d rate=%d ch=%d", kind, rate, channels);
}

/* 90 kHz timestamp (unwrapped) to output PTS ns. */
static GstClockTime
pts_for (Session * s, gint64 ts_90k)
{
 GstQpSrtSrc *self = s->self;
 gint64 ns = ts_90k * 100000 / 9; /* 90k -> ns */
 gint64 out;
 if (!self->offset_valid) {
 self->offset_ns = self->last_out_ns > 0 ?
 self->last_out_ns + 100 * GST_MSECOND - ns : -ns;
 self->offset_valid = TRUE;
 dlog ("pts offset %lld ms",
 (long long) (self->offset_ns / GST_MSECOND));
 }
 out = ns + self->offset_ns;
 if (out < 0)
 out = 0;
 if (out > self->last_out_ns)
 self->last_out_ns = out;
 return (GstClockTime) out;
}

/* Wait until the media clock says it is time to hand over this
 * buffer. Returns 1 when the buffer may be pushed, 0 when it
 * has to be skipped.
 *
 * The sinks run with sync=false, so the picture advances at the
 * rate the buffers are handed over, not at the rate of the media
 * clock. SRT delivers the packets of a second in bursts, so
 * without this the picture plays back as fast forward inside a
 * burst and freezes in front of it. A buffer that is late is
 * never dropped: the pacer absorbs the lateness, the buffer goes
 * out now and the following ones keep the media rate, so the
 * decoder reference chain stays intact and the picture never
 * jumps.
 *
 * Only a stream that is more than PACE_HARD_LAG_US behind the
 * wall clock moves the media forward; then the audio is skipped
 * together with the video, so that the audio and the picture
 * stay on the same media time. */
static int
srt_pace_wait (GstQpSrtSrc * self, GstClockTime pts, int is_key)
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
 if (target - now > PACE_HARD_LAG_US) {
 /* The media clock jumped forward (loop restart or a
 * timestamp discontinuity on the server). Waiting
 * for the target would freeze the picture for the
 * whole jump, so re-anchor and push now instead.
 * Same guard as the RTMP source . */
 dlog ("pace discontinuity: wait %.1f s, resync",
 (double) (target - now) / 1000000.0);
 qp_pace_resync (&self->pacer, media_us, now);
 return 1;
 }
 while (!self->stop && now_us () < target) {
 gint64 diff = target - now_us ();
 usleep (diff > 20000 ? 20000 : (int) diff);
 }
 /* Stopping must not wait for the media clock: the state
 * change joins this thread, so sleeping through a stop
 * would hang the whole pipeline teardown. */
 return self->stop ? 0 : 1;
}

static GstFlowReturn
push_buffer (GstQpSrtSrc * self, GstPad * pad,
 const unsigned char *data, int len,
 GstClockTime pts, GstClockTime dts, GstClockTime duration,
 int is_key)
{
 GstBuffer *buf;
 GstMapInfo map;
 GstFlowReturn ret;
 if (!srt_pace_wait (self, pts, is_key))
 return GST_FLOW_OK; /* skipped, nothing pushed */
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

static int
annexb_is_key (const unsigned char *p, int len)
{
 int i;
 for (i = 0; i + 4 < len; i++) {
 if (p[i] == 0 && p[i + 1] == 0 &&
 ((p[i + 2] == 1) ||
 (p[i + 2] == 0 && p[i + 3] == 1))) {
 int off = p[i + 2] == 1 ? i + 3 : i + 4;
 int nal = p[off] & 0x1F;
 if (nal == 5 || nal == 7)
 return 1;
 i = off;
 }
 }
 return 0;
}

static const int adts_rates[16] = {
 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
 16000, 12000, 11025, 8000, 7350, 0, 0, 0
};

/* Emit one complete PES payload. */
static void
emit_pes (Session * s, EsStream * es)
{
 GstQpSrtSrc *self = s->self;
 if (es->len <= 0)
 return;
 s->last_media_us = now_us ();
 if (es->is_video) {
 int key = annexb_is_key (es->buf, es->len);
 if (s->need_key && !key)
 return;
 if (key)
 s->need_key = 0;
 ensure_video_caps (s);
 push_buffer (self, self->video_pad, es->buf, es->len,
 pts_for (s, es->pts_90k >= 0 ? es->pts_90k : 0),
 pts_for (s, es->dts_90k >= 0 ? es->dts_90k :
 (es->pts_90k >= 0 ? es->pts_90k : 0)),
 GST_CLOCK_TIME_NONE, key);
 if (s->video_frames == 0)
 status_write ("");
 s->video_frames++;
 if (s->video_frames == 1 || s->video_frames % 300 == 0)
 dlog ("video frames %llu (key=%d)",
 (unsigned long long) s->video_frames, key);
 return;
 }
 if (!es->is_audio)
 return;
 if (es->stream_type == 0x0F) { /* AAC ADTS */
 int pos = 0;
 gint64 pts = es->pts_90k;
 while (pos + 7 <= es->len) {
 const unsigned char *h = es->buf + pos;
 int frame_len, rate_idx, channels, rate;
 if (h[0] != 0xFF || (h[1] & 0xF0) != 0xF0) {
 /* Resync to next ADTS sync word. */
 pos++;
 continue;
 }
 rate_idx = (h[2] >> 2) & 0x0F;
 channels = ((h[2] & 0x01) << 2) | (h[3] >> 6);
 frame_len = ((h[3] & 0x03) << 11) |
 (h[4] << 3) | (h[5] >> 5);
 rate = adts_rates[rate_idx];
 if (frame_len < 7 || pos + frame_len > es->len ||
 rate <= 0 || channels <= 0)
 break;
 if (channels == 7)
 channels = 8;
 ensure_audio_caps (s, 1, rate, channels);
 push_buffer (self, self->audio_pad, h, frame_len,
 pts_for (s, pts >= 0 ? pts : 0),
 pts_for (s, pts >= 0 ? pts : 0),
 gst_util_uint64_scale_int (GST_SECOND, 1024,
 rate), 0);
 s->audio_frames++;
 if (s->audio_frames == 1 ||
 s->audio_frames % 500 == 0)
 dlog ("audio frames %llu",
 (unsigned long long) s->audio_frames);
 if (pts >= 0)
 pts += 1024 * 90000 / rate;
 pos += frame_len;
 }
 return;
 }
 if (es->stream_type == 0x03 || es->stream_type == 0x04) {
 /* MP3: rate/channels from first frame header. */
 const unsigned char *h = es->buf;
 int rate = 44100, channels = 2;
 static const int mp3_rates[4] = { 44100, 48000, 32000, 0 };
 if (es->len >= 4 && h[0] == 0xFF && (h[1] & 0xE0) == 0xE0) {
 int ri = (h[2] >> 2) & 0x03;
 if (mp3_rates[ri])
 rate = mp3_rates[ri];
 channels = ((h[3] >> 6) & 0x03) == 3 ? 1 : 2;
 }
 ensure_audio_caps (s, 2, rate, channels);
 push_buffer (self, self->audio_pad, es->buf, es->len,
 pts_for (s, es->pts_90k >= 0 ? es->pts_90k : 0),
 pts_for (s, es->pts_90k >= 0 ? es->pts_90k : 0),
 GST_CLOCK_TIME_NONE, 0);
 s->audio_frames++;
 return;
 }
}

/* Parse PES header at start of a new PES; append payload. */
static gint64
parse_ts33 (Session * s, const unsigned char *p)
{
 gint64 v = ((gint64) (p[0] >> 1) & 0x07) << 30 |
 (gint64) p[1] << 22 | ((gint64) (p[2] >> 1) & 0x7F) << 15 |
 (gint64) p[3] << 7 | ((gint64) (p[4] >> 1) & 0x7F);
 /* Unwrap against the last seen timestamp. */
 if (s->last_pts_90k >= 0) {
 gint64 cand = v + s->pts_wrap;
 if (cand < s->last_pts_90k - ((gint64) 1 << 32)) {
 s->pts_wrap += (gint64) 1 << 33;
 cand += (gint64) 1 << 33;
 }
 if (cand > s->last_pts_90k)
 s->last_pts_90k = cand;
 return cand;
 }
 s->last_pts_90k = v;
 return v;
}

static void
es_append (EsStream * es, const unsigned char *p, int len)
{
 if (len <= 0)
 return;
 if (es->len + len > MAX_PES) {
 /* Runaway PES (corrupt stream): drop it. */
 es->len = 0;
 es->pes_started = 0;
 return;
 }
 if (es->len + len > es->cap) {
 es->cap = (es->len + len) * 2;
 es->buf = realloc (es->buf, es->cap);
 }
 memcpy (es->buf + es->len, p, len);
 es->len += len;
}

static void
handle_es_packet (Session * s, EsStream * es,
 const unsigned char *payload, int len, int pusi)
{
 if (pusi) {
 /* Previous PES is complete. */
 if (es->pes_started)
 emit_pes (s, es);
 es->len = 0;
 es->pes_started = 0;
 es->pts_90k = -1;
 es->dts_90k = -1;
 /* PES header: 00 00 01 sid len16 flags... */
 if (len >= 9 && payload[0] == 0 && payload[1] == 0 &&
 payload[2] == 1) {
 int hdr_len = payload[8];
 int pts_dts = (payload[7] >> 6) & 0x03;
 if (pts_dts == 2 || pts_dts == 3) {
 if (len >= 14)
 es->pts_90k = parse_ts33 (s, payload + 9);
 if (pts_dts == 3 && len >= 19)
 es->dts_90k = parse_ts33 (s, payload + 14);
 }
 if (9 + hdr_len <= len) {
 es_append (es, payload + 9 + hdr_len,
 len - 9 - hdr_len);
 es->pes_started = 1;
 }
 return;
 }
 /* Not a PES start (should not happen): treat the
 * payload as raw elementary data. */
 es_append (es, payload, len);
 es->pes_started = 1;
 return;
 }
 if (es->pes_started)
 es_append (es, payload, len);
}

static void
handle_pat (Session * s, const unsigned char *p, int len)
{
 int pos = 0;
 if (len < 1)
 return;
 pos = 1 + p[0]; /* pointer_field */
 if (pos + 12 > len || p[pos] != 0x00)
 return;
 {
 int section_len = ((p[pos + 1] & 0x0F) << 8) | p[pos + 2];
 int end = pos + 3 + section_len - 4; /* minus CRC */
 int i;
 if (end > len)
 end = len;
 for (i = pos + 8; i + 4 <= end; i += 4) {
 int program = (p[i] << 8) | p[i + 1];
 int pid = ((p[i + 2] & 0x1F) << 8) | p[i + 3];
 if (program != 0 && pid != 0 && s->pmt_pid != pid) {
 s->pmt_pid = pid;
 dlog ("PAT: PMT pid %d", pid);
 }
 }
 }
}

static void
handle_pmt (Session * s, const unsigned char *p, int len)
{
 int pos = 0, section_len, end, prog_info_len, i;
 if (len < 1)
 return;
 pos = 1 + p[0];
 if (pos + 12 > len || p[pos] != 0x02)
 return;
 section_len = ((p[pos + 1] & 0x0F) << 8) | p[pos + 2];
 end = pos + 3 + section_len - 4;
 if (end > len)
 end = len;
 prog_info_len = ((p[pos + 10] & 0x0F) << 8) | p[pos + 11];
 i = pos + 12 + prog_info_len;
 while (i + 5 <= end) {
 int type = p[i];
 int pid = ((p[i + 1] & 0x1F) << 8) | p[i + 2];
 int es_info_len = ((p[i + 3] & 0x0F) << 8) | p[i + 4];
 if (type == 0x1B) { /* H.264 */
 if (s->video.pid != pid) {
 s->video.pid = pid;
 s->video.stream_type = type;
 s->video.is_video = 1;
 dlog ("PMT: H.264 pid %d", pid);
 }
 } else if (type == 0x24) { /* H.265 */
 if (!s->logged_hevc) {
 dlog ("PMT: H.265 pid %d (cannot decode)",
 pid);
 s->logged_hevc = 1;
 }
 } else if (type == 0x0F || type == 0x03 ||
 type == 0x04) { /* AAC ADTS / MP3 */
 if (s->audio.pid != pid) {
 s->audio.pid = pid;
 s->audio.stream_type = type;
 s->audio.is_audio = 1;
 dlog ("PMT: audio type 0x%02x pid %d",
 type, pid);
 }
 } else if (type == 0x11) { /* AAC LATM */
 if (!s->logged_latm) {
 dlog ("PMT: AAC-LATM pid %d (not implemented)",
 pid);
 s->logged_latm = 1;
 }
 } else if (!s->logged_other) {
 dlog ("PMT: stream type 0x%02x pid %d ignored",
 type, pid);
 s->logged_other = 1;
 }
 i += 5 + es_info_len;
 }
}

static void
handle_ts_packet (Session * s, const unsigned char *p)
{
 int tei, pusi, pid, afc, cc, offset;
 const unsigned char *payload;
 int payload_len;
 EsStream *es = NULL;
 tei = (p[1] >> 7) & 1;
 pusi = (p[1] >> 6) & 1;
 pid = ((p[1] & 0x1F) << 8) | p[2];
 afc = (p[3] >> 4) & 0x03;
 cc = p[3] & 0x0F;
 if (tei || pid == 0x1FFF)
 return;
 offset = 4;
 if (afc == 2 || afc == 3) {
 offset += 1 + p[4];
 if (offset > TS_PACKET)
 return;
 }
 if (afc == 0 || afc == 2)
 return; /* no payload */
 payload = p + offset;
 payload_len = TS_PACKET - offset;
 s->ts_packets++;
 if (pid == 0) {
 if (pusi)
 handle_pat (s, payload, payload_len);
 return;
 }
 if (pid == s->pmt_pid && s->pmt_pid > 0) {
 if (pusi)
 handle_pmt (s, payload, payload_len);
 return;
 }
 if (pid == s->video.pid && s->video.pid > 0)
 es = &s->video;
 else if (pid == s->audio.pid && s->audio.pid > 0)
 es = &s->audio;
 if (!es)
 return;
 es->packets++;
 if (es->cc >= 0 && cc != ((es->cc + 1) & 0x0F) &&
 cc != es->cc) {
 es->cc_errors++;
 if (es->cc_errors == 1 || es->cc_errors % 100 == 0)
 dlog ("pid %d continuity errors %llu", pid,
 (unsigned long long) es->cc_errors);
 /* A gap inside a PES corrupts the access unit;
 * drop the partial PES and wait for a keyframe
 * (video) / next PES (audio). */
 es->len = 0;
 es->pes_started = 0;
 if (es->is_video)
 s->need_key = 1;
 }
 es->cc = cc;
 handle_es_packet (s, es, payload, payload_len, pusi);
}

/* Feed received bytes; resync on 0x47 every 188 bytes. */
static void
ts_feed (Session * s, const unsigned char *data, int len)
{
 if (s->tslen + len > s->tscap) {
 s->tscap = (s->tslen + len) * 2;
 s->tsbuf = realloc (s->tsbuf, s->tscap);
 }
 memcpy (s->tsbuf + s->tslen, data, len);
 s->tslen += len;
 for (;;) {
 if (!s->synced) {
 int i, found = -1;
 /* Need 3 sync bytes 188 apart to lock. */
 for (i = 0; i + 2 * TS_PACKET < s->tslen; i++) {
 if (s->tsbuf[i] == 0x47 &&
 s->tsbuf[i + TS_PACKET] == 0x47 &&
 s->tsbuf[i + 2 * TS_PACKET] == 0x47) {
 found = i;
 break;
 }
 }
 if (found < 0) {
 if (s->tslen > 64 * 1024) {
 /* Not MPEG-TS; keep a tail for resync
 * and let the session timeout fire. */
 memmove (s->tsbuf,
 s->tsbuf + s->tslen - 1024, 1024);
 s->tslen = 1024;
 }
 return;
 }
 if (found > 0) {
 memmove (s->tsbuf, s->tsbuf + found,
 s->tslen - found);
 s->tslen -= found;
 }
 s->synced = 1;
 dlog ("TS sync locked");
 }
 if (s->tslen < TS_PACKET)
 return;
 if (s->tsbuf[0] != 0x47) {
 s->synced = 0;
 s->sync_losses++;
 dlog ("TS sync lost (%llu)",
 (unsigned long long) s->sync_losses);
 continue;
 }
 handle_ts_packet (s, s->tsbuf);
 memmove (s->tsbuf, s->tsbuf + TS_PACKET,
 s->tslen - TS_PACKET);
 s->tslen -= TS_PACKET;
 }
}

/* ---------- session ---------- */

static int
set_opt_int (SRTSOCKET sock, SRT_SOCKOPT opt, int v)
{
 return srt_setsockopt (sock, 0, opt, &v, sizeof (v));
}

static int
run_session (GstQpSrtSrc * self, const SrtUrl * u)
{
 Session s;
 SRTSOCKET sock = SRT_INVALID_SOCK;
 struct addrinfo hints, *res = NULL, *ai;
 char port_str[16];
 int rc = -1, connected = 0;
 gint64 last_stats_us = 0;
 memset (&s, 0, sizeof (s));
 s.self = self;
 s.pmt_pid = -1;
 s.video.pid = -1;
 s.audio.pid = -1;
 s.video.cc = -1;
 s.audio.cc = -1;
 s.video.stream_type = -1;
 s.audio.stream_type = -1;
 s.need_key = 1;
 s.last_pts_90k = -1;
 s.last_media_us = now_us ();
 if (!self->status_failed)
 status_write ("SRT connecting...");
 dlog ("connect %s:%d latency=%dms streamid=%s",
 u->host, u->port, u->latency_ms,
 u->streamid[0] ? "set" : "none");
 if (u->passphrase[0]) {
#ifndef QP_SRT_ENCRYPTION
 dlog ("passphrase given but libsrt built without "
 "encryption; refusing to connect in the clear");
 goto done;
#endif
 }
 sock = srt_create_socket ();
 if (sock == SRT_INVALID_SOCK) {
 dlog ("srt_create_socket failed: %s",
 srt_getlasterror_str ());
 goto done;
 }
 self->srt_sock = (int) sock;
 {
 int transtype = SRTT_LIVE;
 int yes = 1;
 int rcvbuf = 2 * 1024 * 1024;
 int rcvtimeo = 500;
 int conntimeo = self->timeout_sec * 1000;
 srt_setsockopt (sock, 0, SRTO_TRANSTYPE, &transtype,
 sizeof (transtype));
 set_opt_int (sock, SRTO_RCVLATENCY, u->latency_ms);
 set_opt_int (sock, SRTO_PEERLATENCY, u->latency_ms);
 set_opt_int (sock, SRTO_TSBPDMODE, yes);
 set_opt_int (sock, SRTO_TLPKTDROP, yes);
 set_opt_int (sock, SRTO_RCVBUF, rcvbuf);
 set_opt_int (sock, SRTO_RCVTIMEO, rcvtimeo);
 set_opt_int (sock, SRTO_CONNTIMEO, conntimeo);
 if (u->streamid[0])
 srt_setsockopt (sock, 0, SRTO_STREAMID,
 u->streamid, (int) strlen (u->streamid));
#ifdef QP_SRT_ENCRYPTION
 if (u->passphrase[0])
 srt_setsockopt (sock, 0, SRTO_PASSPHRASE,
 u->passphrase, (int) strlen (u->passphrase));
#endif
 }
 memset (&hints, 0, sizeof (hints));
 hints.ai_family = AF_UNSPEC;
 hints.ai_socktype = SOCK_DGRAM;
 snprintf (port_str, sizeof (port_str), "%d", u->port);
 if (getaddrinfo (u->host, port_str, &hints, &res) != 0) {
 dlog ("DNS lookup failed");
 goto done;
 }
 for (ai = res; ai; ai = ai->ai_next) {
 if (srt_connect (sock, ai->ai_addr,
 (int) ai->ai_addrlen) == 0) {
 connected = 1;
 break;
 }
 dlog ("srt_connect failed: %s",
 srt_getlasterror_str ());
 self->status_failed = TRUE;
 status_write ("SRT connect failed: no response "
 "from server (timeout). Check the server is "
 "listening on this UDP port and the firewall "
 "allows it. Retrying...");
 if (self->stop)
 break;
 }
 freeaddrinfo (res);
 if (!connected)
 goto done;
 dlog ("SRT connected");
 self->status_failed = FALSE;
 status_write ("SRT connected, waiting for stream...");
 s.last_media_us = now_us ();
 last_stats_us = now_us ();
 while (!self->stop) {
 unsigned char buf[64 * 1024];
 int n = srt_recvmsg (sock, (char *) buf, sizeof (buf));
 if (n == SRT_ERROR) {
 int err = srt_getlasterror (NULL);
 if (err == SRT_EASYNCRCV || err == SRT_ETIMEOUT) {
 if (now_us () - s.last_media_us >
 (gint64) self->timeout_sec * 3000000) {
 dlog ("no media for %ds, dropping session",
 self->timeout_sec * 3);
 break;
 }
 continue;
 }
 dlog ("srt_recvmsg error: %s",
 srt_getlasterror_str ());
 break;
 }
 if (n > 0)
 ts_feed (&s, buf, n);
 if (now_us () - last_stats_us > 10000000) {
 SRT_TRACEBSTATS st;
 last_stats_us = now_us ();
 if (srt_bistats (sock, &st, 0, 1) == 0)
 dlog ("stats: recv %.2f Mbps rtt %.1f ms "
 "lost %d drop %d ts_packets %llu "
 "pace_resyncs=%lld pace_skips=%lld "
 "pace_lag_ms=%lld pace_drift_ms=%lld",
 st.mbpsRecvRate, st.msRTT,
 st.pktRcvLossTotal, st.pktRcvDropTotal,
 (unsigned long long) s.ts_packets,
 (long long) self->pacer.resyncs,
 (long long) self->pacer.skips,
 (long long) (self->pacer.total_lag_us / 1000),
 (long long) (self->pacer.drift_us / 1000));
 }
 }
 dlog ("session ended: video=%llu audio=%llu ts=%llu "
 "cc_err v=%llu a=%llu",
 (unsigned long long) s.video_frames,
 (unsigned long long) s.audio_frames,
 (unsigned long long) s.ts_packets,
 (unsigned long long) s.video.cc_errors,
 (unsigned long long) s.audio.cc_errors);
 rc = s.video_frames > 0 || s.audio_frames > 0 ? 0 : -1;
done:
 if (sock != SRT_INVALID_SOCK)
 srt_close (sock);
 self->srt_sock = -1;
 free (s.tsbuf);
 free (s.video.buf);
 free (s.audio.buf);
 return rc;
}

static void *
worker (void *arg)
{
 GstQpSrtSrc *self = GST_QP_SRT_SRC (arg);
 SrtUrl u;
 int attempt = 0;
 static volatile int srt_started = 0;
 if (!srt_started) {
 srt_startup ();
 srt_started = 1;
 }
 if (!self->location || parse_url (self->location, &u) < 0) {
 dlog ("bad location");
 status_write ("SRT: bad URL in settings.json");
 GST_ELEMENT_ERROR (self, RESOURCE, NOT_FOUND,
 ("Bad SRT location"), (NULL));
 return NULL;
 }
 if (u.mode_bad) {
 dlog ("only SRT caller mode is supported");
 GST_ELEMENT_ERROR (self, RESOURCE, NOT_FOUND,
 ("Only SRT caller mode is supported"), (NULL));
 return NULL;
 }
 while (!self->stop) {
 int rc = run_session (self, &u);
 attempt++;
 if (self->stop)
 break;
 if (self->retries >= 0 && attempt > self->retries) {
 dlog ("giving up after %d attempts", attempt);
 GST_ELEMENT_ERROR (self, RESOURCE, READ,
 ("SRT session failed"), (NULL));
 break;
 }
 dlog ("reconnect in 2s (attempt %d, rc=%d)",
 attempt, rc);
 self->offset_valid = FALSE;
 {
 int i;
 for (i = 0; i < 20 && !self->stop; i++)
 usleep (100000);
 }
 }
 if (!self->stop) {
 gst_pad_push_event (self->video_pad,
 gst_event_new_eos ());
 gst_pad_push_event (self->audio_pad,
 gst_event_new_eos ());
 }
 return NULL;
}

/* ---------- GObject / element ---------- */

static void
gst_qp_srt_src_set_property (GObject * object, guint prop_id,
 const GValue * value, GParamSpec * pspec)
{
 GstQpSrtSrc *self = GST_QP_SRT_SRC (object);
 (void) pspec;
 switch (prop_id) {
 case PROP_LOCATION:
 g_free (self->location);
 self->location = g_value_dup_string (value);
 break;
 case PROP_RETRIES:
 self->retries = g_value_get_int (value);
 break;
 case PROP_TIMEOUT:
 self->timeout_sec = g_value_get_int (value);
 break;
 default:
 break;
 }
}

static void
gst_qp_srt_src_get_property (GObject * object, guint prop_id,
 GValue * value, GParamSpec * pspec)
{
 GstQpSrtSrc *self = GST_QP_SRT_SRC (object);
 (void) pspec;
 switch (prop_id) {
 case PROP_LOCATION:
 g_value_set_string (value, self->location);
 break;
 case PROP_RETRIES:
 g_value_set_int (value, self->retries);
 break;
 case PROP_TIMEOUT:
 g_value_set_int (value, self->timeout_sec);
 break;
 default:
 break;
 }
}

static GstStateChangeReturn
gst_qp_srt_src_change_state (GstElement * element,
 GstStateChange transition)
{
 GstQpSrtSrc *self = GST_QP_SRT_SRC (element);
 GstElementClass *parent =
 GST_ELEMENT_CLASS (gst_qp_srt_src_parent_class);
 switch (transition) {
 case GST_STATE_CHANGE_READY_TO_PAUSED:
 self->stop = 0;
 self->srt_sock = -1;
 self->offset_valid = FALSE;
 self->last_out_ns = 0;
 self->video_caps_sent = FALSE;
 self->audio_caps_sent = FALSE;
 self->audio_caps_kind = 0;
 qp_pace_reset (&self->pacer);
 if (pthread_create (&self->thread, NULL, worker,
 self) == 0)
 self->thread_running = TRUE;
 break;
 case GST_STATE_CHANGE_PAUSED_TO_READY:
 self->stop = 1;
 /* Recv has a 500 ms timeout, so the worker
 * notices stop promptly; join directly. */
 if (self->thread_running) {
 pthread_join (self->thread, NULL);
 self->thread_running = FALSE;
 }
 break;
 default:
 break;
 }
 return parent->change_state (element, transition);
}

static void
gst_qp_srt_src_finalize (GObject * object)
{
 GstQpSrtSrc *self = GST_QP_SRT_SRC (object);
 g_free (self->location);
 G_OBJECT_CLASS (gst_qp_srt_src_parent_class)->finalize (object);
}

static void
gst_qp_srt_src_class_init (GstQpSrtSrcClass * klass)
{
 GObjectClass *gobject_class = G_OBJECT_CLASS (klass);
 GstElementClass *element_class = GST_ELEMENT_CLASS (klass);
 gobject_class->set_property = gst_qp_srt_src_set_property;
 gobject_class->get_property = gst_qp_srt_src_get_property;
 gobject_class->finalize = gst_qp_srt_src_finalize;
 g_object_class_install_property (gobject_class, PROP_LOCATION,
 g_param_spec_string ("location", "Location",
 "SRT URL (srt://host:port?streamid=...&latency=200)",
 NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
 g_object_class_install_property (gobject_class, PROP_RETRIES,
 g_param_spec_int ("retries", "Retries",
 "Reconnect attempts after a failed session "
 "(-1 = forever)", -1, 1000000, -1,
 G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
 g_object_class_install_property (gobject_class, PROP_TIMEOUT,
 g_param_spec_int ("timeout", "Timeout",
 "Connect timeout in seconds; a session with no "
 "media for 3x this is dropped", 1, 120, 10,
 G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
 element_class->change_state = gst_qp_srt_src_change_state;
 gst_element_class_add_static_pad_template (element_class,
 &video_template);
 gst_element_class_add_static_pad_template (element_class,
 &audio_template);
 gst_element_class_set_static_metadata (element_class,
 "SRT source", "Source/Network",
 "Receives MPEG-TS over SRT (caller, H.264 + AAC)",
 "qingping-home");
}

static void
gst_qp_srt_src_init (GstQpSrtSrc * self)
{
 self->location = NULL;
 self->retries = -1;
 self->timeout_sec = 10;
 self->thread_running = FALSE;
 self->stop = 0;
 self->srt_sock = -1;
 /* Media rate delivery: the lag that is still absorbed before
 * the media clock is pulled back is 400 ms. */
 qp_pace_init (&self->pacer, PACE_HARD_LAG_US);
 self->video_pad = gst_pad_new_from_static_template (
 &video_template, "video");
 gst_element_add_pad (GST_ELEMENT (self), self->video_pad);
 self->audio_pad = gst_pad_new_from_static_template (
 &audio_template, "audio");
 gst_element_add_pad (GST_ELEMENT (self), self->audio_pad);
}

static gboolean
plugin_init (GstPlugin * plugin)
{
 GST_DEBUG_CATEGORY_INIT (gst_qp_srt_src_debug, "qpsrtsrc",
 0, "SRT source");
 return gst_element_register (plugin, "qpsrtsrc",
 GST_RANK_NONE, GST_TYPE_QP_SRT_SRC);
}

GST_PLUGIN_DEFINE (GST_VERSION_MAJOR, GST_VERSION_MINOR,
 qpsrtsrc, "SRT source", plugin_init,
 "1.0", "LGPL", "qingping-home", "qingping-home");
