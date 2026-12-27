/* RTMP play source for Qingping Air Monitor 2.
 * The device GStreamer has no rtmpsrc / flvdemux, so this
 * element speaks RTMP itself: simple handshake (C0/C1/C2,
 * no Flash digest handshake), AMF0 connect / createStream /
 * play, chunk stream reassembly, then FLV-style audio/video
 * tags are split into two pads:
 * video: video/x-h264 byte-stream alignment=au
 * (AVCC length-prefixed NALs converted to Annex-B,
 * SPS/PPS from the sequence header prepended to
 * keyframes; legacy codec id 7 and Enhanced RTMP
 * avc1 fourcc both accepted)
 * audio: audio/mpeg mpegversion=4 stream-format=raw with
 * codec_data = AudioSpecificConfig (AAC), or
 * audio/mpeg mpegversion=1 layer=3 (MP3), or
 * audio/x-raw S16LE 8000 Hz (G.711 A-law/mu-law
 * decoded in this element; the device has no
 * alawdec/mulawdec).
 * Other codecs (HEVC, VP9, Opus, Speex, ...) are dropped
 * with a log line; they cannot be decoded on this device.
 * rtmp:// and rtmps:// (TLS, certificate not verified,
 * same LAN trust level as the other qp* sources).
 * Reconnects internally (property retries, -1 = forever)
 * and keeps PTS continuous across reconnects; video is
 * dropped until the next keyframe after a reconnect.
 * Log: /tmp/qprtmp.log (RAM). The location URL, userinfo,
 * query string and stream name are never logged (a stream
 * name can be a key); only host:port and app are logged.
 * ASCII only. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netdb.h>
#include <pthread.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <gst/gst.h>
#include "qppace.h"

#include <openssl/ssl.h>
#include <openssl/err.h>

/* Drift that is still absorbed silently. Above it the media is
 * moved forward to the next key frame, so that the audio and the
 * picture stay on the same media time. The value has to be at
 * least as large as the GOP of the stream, otherwise the jump
 * would move the picture ahead of the real time reference. The
 * same value is used by the ABR, WHEP and SRT elements. */
#define PACE_HARD_LAG_US 2000000

GST_DEBUG_CATEGORY_STATIC (gst_qp_rtmp_src_debug);
#define GST_CAT_DEFAULT gst_qp_rtmp_src_debug

#define GST_TYPE_QP_RTMP_SRC (gst_qp_rtmp_src_get_type())
G_DECLARE_FINAL_TYPE (GstQpRtmpSrc, gst_qp_rtmp_src, GST,
 QP_RTMP_SRC, GstElement)

enum { PROP_0, PROP_LOCATION, PROP_RETRIES, PROP_TIMEOUT };

struct _GstQpRtmpSrc {
 GstElement element;
 GstPad *video_pad;
 GstPad *audio_pad;
 gchar *location;
 gint retries;
 gint timeout_sec;
 pthread_t thread;
 gboolean thread_running;
 volatile int stop;
 volatile int sock;
 /* Persistent across reconnects. */
 gboolean video_caps_sent;
 gboolean audio_caps_sent;
 int audio_caps_kind; /* 0 none 1 aac 2 mp3 3 g711pcm */
 int audio_rate;
 int audio_channels;
 unsigned char *asc;
 int asc_len;
 unsigned char *spspps; /* Annex-B SPS+PPS blob */
 int spspps_len;
 int nal_len_size;
 gboolean offset_valid;
 gint64 offset_ms; /* pts_ms = tag_ts + offset_ms */
 gint64 last_out_ms;
 /* Wall clock pacer: hands the buffers over at the rate of
 * the media clock instead of the rate the socket delivers
 * them. See qppace.h. */
 QpPacer pacer;
};

G_DEFINE_TYPE (GstQpRtmpSrc, gst_qp_rtmp_src, GST_TYPE_ELEMENT);

static GstStaticPadTemplate video_template =
 GST_STATIC_PAD_TEMPLATE ("video", GST_PAD_SRC, GST_PAD_ALWAYS,
 GST_STATIC_CAPS ("video/x-h264, stream-format=(string)byte-stream, "
 "alignment=(string)au"));
static GstStaticPadTemplate audio_template =
 GST_STATIC_PAD_TEMPLATE ("audio", GST_PAD_SRC, GST_PAD_ALWAYS,
 GST_STATIC_CAPS ("audio/mpeg, mpegversion=(int){ 1, 4 }; "
 "audio/x-raw, format=(string)S16LE"));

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
 FILE *f = fopen ("/tmp/qprtmp.log", "a");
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

static void
rand_bytes (unsigned char *p, int n)
{
 int fd = open ("/dev/urandom", O_RDONLY);
 int got = 0;
 if (fd >= 0) {
 while (got < n) {
 ssize_t r = read (fd, p + got, n - got);
 if (r <= 0)
 break;
 got += (int) r;
 }
 close (fd);
 }
 while (got < n) {
 p[got] = (unsigned char) (now_us () >> (got % 8 * 8));
 got++;
 }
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

typedef struct {
 unsigned char *data;
 int len;
 int cap;
} Buf;

static void
buf_put (Buf * b, const void *p, int n)
{
 if (b->len + n > b->cap) {
 b->cap = (b->len + n) * 2 + 64;
 b->data = realloc (b->data, b->cap);
 }
 memcpy (b->data + b->len, p, n);
 b->len += n;
}

static void
buf_u8 (Buf * b, unsigned v)
{
 unsigned char c = (unsigned char) v;
 buf_put (b, &c, 1);
}

static void
buf_u16be (Buf * b, unsigned v)
{
 unsigned char c[2] = { (unsigned char) (v >> 8),
 (unsigned char) v };
 buf_put (b, c, 2);
}

static void
buf_u24be (Buf * b, unsigned v)
{
 unsigned char c[3] = { (unsigned char) (v >> 16),
 (unsigned char) (v >> 8), (unsigned char) v };
 buf_put (b, c, 3);
}

static void
buf_u32be (Buf * b, unsigned v)
{
 unsigned char c[4] = { (unsigned char) (v >> 24),
 (unsigned char) (v >> 16), (unsigned char) (v >> 8),
 (unsigned char) v };
 buf_put (b, c, 4);
}

/* ---------- AMF0 write ---------- */

static void
amf_str (Buf * b, const char *s)
{
 int n = (int) strlen (s);
 buf_u8 (b, 0x02);
 buf_u16be (b, (unsigned) n);
 buf_put (b, s, n);
}

static void
amf_num (Buf * b, double v)
{
 unsigned char c[9];
 guint64 u;
 memcpy (&u, &v, 8);
 c[0] = 0x00;
 c[1] = (unsigned char) (u >> 56);
 c[2] = (unsigned char) (u >> 48);
 c[3] = (unsigned char) (u >> 40);
 c[4] = (unsigned char) (u >> 32);
 c[5] = (unsigned char) (u >> 24);
 c[6] = (unsigned char) (u >> 16);
 c[7] = (unsigned char) (u >> 8);
 c[8] = (unsigned char) u;
 buf_put (b, c, 9);
}

static void
amf_bool (Buf * b, int v)
{
 buf_u8 (b, 0x01);
 buf_u8 (b, v ? 1 : 0);
}

static void
amf_null (Buf * b)
{
 buf_u8 (b, 0x05);
}

static void
amf_prop_str (Buf * b, const char *k, const char *v)
{
 int n = (int) strlen (k);
 buf_u16be (b, (unsigned) n);
 buf_put (b, k, n);
 amf_str (b, v);
}

static void
amf_prop_num (Buf * b, const char *k, double v)
{
 int n = (int) strlen (k);
 buf_u16be (b, (unsigned) n);
 buf_put (b, k, n);
 amf_num (b, v);
}

static void
amf_prop_bool (Buf * b, const char *k, int v)
{
 int n = (int) strlen (k);
 buf_u16be (b, (unsigned) n);
 buf_put (b, k, n);
 amf_bool (b, v);
}

/* ---------- AMF0 read (bounds checked) ---------- */

typedef struct {
 const unsigned char *p;
 const unsigned char *end;
} AmfRd;

/* Skip one AMF0 value. If num_out is set and the value is a
 * number, store it. Returns 0 on success. */
static int
amf_skip (AmfRd * r, double *num_out)
{
 unsigned type;
 if (r->p >= r->end)
 return -1;
 type = *r->p++;
 switch (type) {
 case 0x00: { /* number */
 guint64 u = 0;
 int i;
 if (r->end - r->p < 8)
 return -1;
 for (i = 0; i < 8; i++)
 u = (u << 8) | *r->p++;
 if (num_out)
 memcpy (num_out, &u, 8);
 return 0;
 }
 case 0x01: /* boolean */
 if (r->p >= r->end)
 return -1;
 r->p++;
 return 0;
 case 0x02: { /* string */
 int n;
 if (r->end - r->p < 2)
 return -1;
 n = (r->p[0] << 8) | r->p[1];
 r->p += 2;
 if (r->end - r->p < n)
 return -1;
 r->p += n;
 return 0;
 }
 case 0x03: /* object */
 case 0x08: { /* ECMA array: u32 count first */
 if (type == 0x08) {
 if (r->end - r->p < 4)
 return -1;
 r->p += 4;
 }
 for (;;) {
 int n;
 if (r->end - r->p < 2)
 return -1;
 n = (r->p[0] << 8) | r->p[1];
 r->p += 2;
 if (n == 0) {
 if (r->p >= r->end || *r->p != 0x09)
 return -1;
 r->p++;
 return 0;
 }
 if (r->end - r->p < n)
 return -1;
 r->p += n;
 if (amf_skip (r, NULL) < 0)
 return -1;
 }
 }
 case 0x05: /* null */
 case 0x06: /* undefined */
 case 0x0D: /* unsupported */
 return 0;
 case 0x07: /* reference */
 if (r->end - r->p < 2)
 return -1;
 r->p += 2;
 return 0;
 case 0x0A: { /* strict array */
 unsigned count, i;
 if (r->end - r->p < 4)
 return -1;
 count = ((unsigned) r->p[0] << 24) |
 ((unsigned) r->p[1] << 16) |
 ((unsigned) r->p[2] << 8) | r->p[3];
 r->p += 4;
 if (count > 100000)
 return -1;
 for (i = 0; i < count; i++)
 if (amf_skip (r, NULL) < 0)
 return -1;
 return 0;
 }
 case 0x0B: /* date */
 if (r->end - r->p < 10)
 return -1;
 r->p += 10;
 return 0;
 case 0x0C: { /* long string */
 unsigned n;
 if (r->end - r->p < 4)
 return -1;
 n = ((unsigned) r->p[0] << 24) |
 ((unsigned) r->p[1] << 16) |
 ((unsigned) r->p[2] << 8) | r->p[3];
 r->p += 4;
 if ((unsigned) (r->end - r->p) < n)
 return -1;
 r->p += n;
 return 0;
 }
 case 0x10: { /* typed object: class name + props */
 int n;
 if (r->end - r->p < 2)
 return -1;
 n = (r->p[0] << 8) | r->p[1];
 r->p += 2;
 if (r->end - r->p < n)
 return -1;
 r->p += n;
 /* then object properties; reuse object path by
 * faking the type byte handling inline */
 for (;;) {
 if (r->end - r->p < 2)
 return -1;
 n = (r->p[0] << 8) | r->p[1];
 r->p += 2;
 if (n == 0) {
 if (r->p >= r->end || *r->p != 0x09)
 return -1;
 r->p++;
 return 0;
 }
 if (r->end - r->p < n)
 return -1;
 r->p += n;
 if (amf_skip (r, NULL) < 0)
 return -1;
 }
 }
 default:
 return -1;
 }
}

/* Read a string value into out (NUL terminated, truncated).
 * Returns 0 on success. */
static int
amf_read_str (AmfRd * r, char *out, int out_size)
{
 int n, take;
 if (r->p >= r->end || *r->p != 0x02)
 return -1;
 r->p++;
 if (r->end - r->p < 2)
 return -1;
 n = (r->p[0] << 8) | r->p[1];
 r->p += 2;
 if (r->end - r->p < n)
 return -1;
 take = n < out_size - 1 ? n : out_size - 1;
 memcpy (out, r->p, take);
 out[take] = '\0';
 r->p += n;
 return 0;
}

/* ---------- URL ---------- */

typedef struct {
 int tls;
 char host[256];
 int port;
 char app[512]; /* may carry ?query for vhost */
 char stream[1024]; /* play path, may carry ?query */
 char tc_url[1024];
} RtmpUrl;

/* rtmp(s)://[user:pass@]host[:port]/app/stream...
 * App is the first path segment, stream is the rest.
 * A query string stays attached to whichever part it
 * follows (SRS vhost style: app?vhost=x or stream?vhost=x).
 * Userinfo is accepted and ignored (RTMP has no standard
 * auth; token auth normally rides in the query string). */
static int
parse_url (const char *url, RtmpUrl * u)
{
 const char *p, *slash, *at, *colon;
 char authority[512];
 int n;
 memset (u, 0, sizeof (*u));
 if (!strncasecmp (url, "rtmps://", 8)) {
 u->tls = 1;
 u->port = 443;
 p = url + 8;
 } else if (!strncasecmp (url, "rtmp://", 7)) {
 u->tls = 0;
 u->port = 1935;
 p = url + 7;
 } else {
 return -1;
 }
 slash = strchr (p, '/');
 n = slash ? (int) (slash - p) : (int) strlen (p);
 if (n <= 0 || n >= (int) sizeof (authority))
 return -1;
 memcpy (authority, p, n);
 authority[n] = '\0';
 at = strrchr (authority, '@');
 p = at ? at + 1 : authority;
 if (*p == '[') { /* IPv6 literal */
 const char *close = strchr (p, ']');
 if (!close || close - p - 1 >= (int) sizeof (u->host))
 return -1;
 memcpy (u->host, p + 1, close - p - 1);
 u->host[close - p - 1] = '\0';
 if (close[1] == ':')
 u->port = atoi (close + 2);
 } else {
 colon = strrchr (p, ':');
 if (colon) {
 n = (int) (colon - p);
 if (n <= 0 || n >= (int) sizeof (u->host))
 return -1;
 memcpy (u->host, p, n);
 u->host[n] = '\0';
 u->port = atoi (colon + 1);
 } else {
 if (strlen (p) >= sizeof (u->host))
 return -1;
 strcpy (u->host, p);
 }
 }
 pct_decode (u->host);
 if (u->port <= 0 || u->port > 65535)
 return -1;
 if (!slash || !slash[1]) {
 u->app[0] = '\0';
 u->stream[0] = '\0';
 } else {
 const char *path = slash + 1;
 const char *seg = strchr (path, '/');
 if (!seg) {
 if (strlen (path) >= sizeof (u->app))
 return -1;
 strcpy (u->app, path);
 u->stream[0] = '\0';
 } else {
 n = (int) (seg - path);
 if (n >= (int) sizeof (u->app) ||
 strlen (seg + 1) >= sizeof (u->stream))
 return -1;
 memcpy (u->app, path, n);
 u->app[n] = '\0';
 strcpy (u->stream, seg + 1);
 }
 }
 snprintf (u->tc_url, sizeof (u->tc_url), "%s://%s:%d/%s",
 u->tls ? "rtmps" : "rtmp", u->host, u->port, u->app);
 return 0;
}

/* ---------- connection ---------- */

typedef struct {
 GstQpRtmpSrc *self;
 int fd;
 SSL *ssl;
 SSL_CTX *ctx;
 unsigned char rbuf[65536];
 int rpos;
 int rlen;
 /* chunk stream state */
 struct ChunkState *cs;
 int cs_cap;
 int in_chunk_size;
 unsigned window_ack; /* server window, 0 = unknown */
 guint64 bytes_recv;
 guint64 bytes_acked;
 /* session state */
 double stream_id;
 int got_connect_result;
 int got_stream_id;
 int playing;
 int need_key;
 int meta_width;
 int meta_height;
 guint64 video_frames;
 guint64 audio_frames;
 int logged_bad_video;
 int logged_bad_audio;
 gint64 last_media_us;
} Session;

struct ChunkState {
 unsigned timestamp; /* absolute ms */
 unsigned msg_len;
 unsigned msg_type;
 unsigned msg_stream;
 int ext_ts;
 unsigned char *buf; /* message being assembled */
 int buf_len;
 int buf_cap;
 int remaining;
};

static int
conn_write_all (Session * s, const unsigned char *p, int n)
{
 int done = 0;
 while (done < n) {
 int r;
 if (s->ssl) {
 r = SSL_write (s->ssl, p + done, n - done);
 if (r <= 0)
 return -1;
 } else {
 ssize_t w = send (s->fd, p + done, n - done, MSG_NOSIGNAL);
 if (w < 0) {
 if (errno == EINTR)
 continue;
 return -1;
 }
 r = (int) w;
 }
 done += r;
 }
 return 0;
}

/* Read exactly n bytes. deadline_us = 0 means no deadline
 * (but stop flag is still honored via poll timeouts).
 * Returns 0 ok, -1 error/EOF/stop. */
static int
conn_read_exact (Session * s, unsigned char *out, int n,
 gint64 deadline_us)
{
 int done = 0;
 while (done < n) {
 int avail = s->rlen - s->rpos;
 if (avail > 0) {
 int take = avail < n - done ? avail : n - done;
 memcpy (out + done, s->rbuf + s->rpos, take);
 s->rpos += take;
 done += take;
 continue;
 }
 if (s->self->stop)
 return -1;
 if (deadline_us && now_us () > deadline_us)
 return -1;
 if (s->ssl && SSL_pending (s->ssl) > 0) {
 int r = SSL_read (s->ssl, s->rbuf, sizeof (s->rbuf));
 if (r <= 0)
 return -1;
 s->rpos = 0;
 s->rlen = r;
 s->bytes_recv += (guint64) r;
 continue;
 }
 {
 struct pollfd pfd;
 int pr;
 pfd.fd = s->fd;
 pfd.events = POLLIN;
 pfd.revents = 0;
 pr = poll (&pfd, 1, 500);
 if (pr < 0) {
 if (errno == EINTR)
 continue;
 return -1;
 }
 if (pr == 0)
 continue;
 if (s->ssl) {
 int r = SSL_read (s->ssl, s->rbuf,
 sizeof (s->rbuf));
 if (r <= 0) {
 int e = SSL_get_error (s->ssl, r);
 if (e == SSL_ERROR_WANT_READ ||
 e == SSL_ERROR_WANT_WRITE)
 continue;
 return -1;
 }
 s->rpos = 0;
 s->rlen = r;
 s->bytes_recv += (guint64) r;
 } else {
 ssize_t r = recv (s->fd, s->rbuf,
 sizeof (s->rbuf), 0);
 if (r < 0) {
 if (errno == EINTR || errno == EAGAIN)
 continue;
 return -1;
 }
 if (r == 0)
 return -1;
 s->rpos = 0;
 s->rlen = (int) r;
 s->bytes_recv += (guint64) r;
 }
 }
 }
 return 0;
}

static int
tcp_connect (Session * s, const RtmpUrl * u, int timeout_sec)
{
 struct addrinfo hints, *res = NULL, *ai;
 char port_str[16];
 int fd = -1;
 memset (&hints, 0, sizeof (hints));
 hints.ai_family = AF_UNSPEC;
 hints.ai_socktype = SOCK_STREAM;
 snprintf (port_str, sizeof (port_str), "%d", u->port);
 if (getaddrinfo (u->host, port_str, &hints, &res) != 0)
 return -1;
 for (ai = res; ai; ai = ai->ai_next) {
 struct pollfd pfd;
 int flags, err = 0;
 socklen_t elen = sizeof (err);
 fd = socket (ai->ai_family, ai->ai_socktype,
 ai->ai_protocol);
 if (fd < 0)
 continue;
 flags = fcntl (fd, F_GETFL, 0);
 fcntl (fd, F_SETFL, flags | O_NONBLOCK);
 if (connect (fd, ai->ai_addr, ai->ai_addrlen) < 0 &&
 errno != EINPROGRESS) {
 close (fd);
 fd = -1;
 continue;
 }
 pfd.fd = fd;
 pfd.events = POLLOUT;
 pfd.revents = 0;
 if (poll (&pfd, 1, timeout_sec * 1000) <= 0 ||
 getsockopt (fd, SOL_SOCKET, SO_ERROR, &err,
 &elen) < 0 || err != 0) {
 close (fd);
 fd = -1;
 continue;
 }
 fcntl (fd, F_SETFL, flags);
 break;
 }
 freeaddrinfo (res);
 if (fd < 0)
 return -1;
 s->fd = fd;
 s->self->sock = fd;
 if (u->tls) {
 s->ctx = SSL_CTX_new (TLS_client_method ());
 if (!s->ctx)
 return -1;
 SSL_CTX_set_verify (s->ctx, SSL_VERIFY_NONE, NULL);
 s->ssl = SSL_new (s->ctx);
 if (!s->ssl)
 return -1;
 SSL_set_fd (s->ssl, fd);
 /* SNI helps shared hosts pick the right vhost. */
 SSL_set_tlsext_host_name (s->ssl, u->host);
 if (SSL_connect (s->ssl) != 1)
 return -1;
 }
 return 0;
}

static void
conn_close (Session * s)
{
 if (s->ssl) {
 SSL_shutdown (s->ssl);
 SSL_free (s->ssl);
 s->ssl = NULL;
 }
 if (s->ctx) {
 SSL_CTX_free (s->ctx);
 s->ctx = NULL;
 }
 if (s->fd >= 0) {
 close (s->fd);
 s->fd = -1;
 }
 s->self->sock = -1;
}

/* ---------- RTMP chunk send ---------- */

#define OUT_CHUNK_SIZE 4096

static int
send_message (Session * s, int csid, unsigned msg_type,
 unsigned msg_stream, const unsigned char *data, int len)
{
 Buf b = { NULL, 0, 0 };
 int sent = 0, first = 1, rc;
 while (first || sent < len) {
 if (first) {
 /* fmt 0 header, timestamp 0 */
 if (csid < 64) {
 buf_u8 (&b, (unsigned) csid);
 } else if (csid < 320) {
 buf_u8 (&b, 0);
 buf_u8 (&b, (unsigned) (csid - 64));
 } else {
 buf_u8 (&b, 1);
 buf_u16be (&b, (unsigned) (csid - 64));
 }
 buf_u24be (&b, 0); /* timestamp */
 buf_u24be (&b, (unsigned) len);
 buf_u8 (&b, msg_type);
 /* message stream id, little endian */
 buf_u8 (&b, msg_stream & 0xFF);
 buf_u8 (&b, (msg_stream >> 8) & 0xFF);
 buf_u8 (&b, (msg_stream >> 16) & 0xFF);
 buf_u8 (&b, (msg_stream >> 24) & 0xFF);
 first = 0;
 } else {
 /* fmt 3 continuation */
 if (csid < 64) {
 buf_u8 (&b, 0xC0 | (unsigned) csid);
 } else if (csid < 320) {
 buf_u8 (&b, 0xC0);
 buf_u8 (&b, (unsigned) (csid - 64));
 } else {
 buf_u8 (&b, 0xC1);
 buf_u16be (&b, (unsigned) (csid - 64));
 }
 }
 {
 int take = len - sent;
 if (take > OUT_CHUNK_SIZE)
 take = OUT_CHUNK_SIZE;
 if (take > 0)
 buf_put (&b, data + sent, take);
 sent += take;
 }
 if (len == 0)
 break;
 }
 rc = conn_write_all (s, b.data, b.len);
 free (b.data);
 return rc;
}

static int
send_command (Session * s, unsigned msg_stream, Buf * amf)
{
 return send_message (s, 3, 20, msg_stream, amf->data, amf->len);
}

static void
send_window_ack (Session * s, unsigned size)
{
 unsigned char p[4] = { (unsigned char) (size >> 24),
 (unsigned char) (size >> 16),
 (unsigned char) (size >> 8), (unsigned char) size };
 send_message (s, 2, 5, 0, p, 4);
}

static void
send_ack (Session * s, unsigned seq)
{
 unsigned char p[4] = { (unsigned char) (seq >> 24),
 (unsigned char) (seq >> 16),
 (unsigned char) (seq >> 8), (unsigned char) seq };
 send_message (s, 2, 3, 0, p, 4);
}

static void
send_user_control (Session * s, unsigned event_type,
 const unsigned char *data, int len)
{
 Buf b = { NULL, 0, 0 };
 buf_u16be (&b, event_type);
 if (len > 0)
 buf_put (&b, data, len);
 send_message (s, 2, 4, 0, b.data, b.len);
 free (b.data);
}

/* ---------- pad output ---------- */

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
 GstQpRtmpSrc *self = s->self;
 GstCaps *caps;
 if (self->video_caps_sent)
 return;
 if (s->meta_width > 0 && s->meta_height > 0) {
 caps = gst_caps_new_simple ("video/x-h264",
 "stream-format", G_TYPE_STRING, "byte-stream",
 "alignment", G_TYPE_STRING, "au",
 "width", G_TYPE_INT, s->meta_width,
 "height", G_TYPE_INT, s->meta_height, NULL);
 } else {
 caps = gst_caps_new_simple ("video/x-h264",
 "stream-format", G_TYPE_STRING, "byte-stream",
 "alignment", G_TYPE_STRING, "au", NULL);
 }
 gst_pad_push_event (self->video_pad, gst_event_new_caps (caps));
 gst_caps_unref (caps);
 send_segment (self->video_pad);
 self->video_caps_sent = TRUE;
}

/* kind: 1 AAC raw+codec_data, 2 MP3, 3 G.711 PCM */
static void
ensure_audio_caps (Session * s, int kind, int rate, int channels)
{
 GstQpRtmpSrc *self = s->self;
 GstCaps *caps = NULL;
 if (self->audio_caps_sent && self->audio_caps_kind == kind &&
 self->audio_rate == rate &&
 self->audio_channels == channels)
 return;
 if (kind == 1) {
 GstBuffer *cd = NULL;
 if (self->asc && self->asc_len > 0) {
 GstMapInfo map;
 cd = gst_buffer_new_allocate (NULL, self->asc_len, NULL);
 if (cd && gst_buffer_map (cd, &map, GST_MAP_WRITE)) {
 memcpy (map.data, self->asc, self->asc_len);
 gst_buffer_unmap (cd, &map);
 }
 }
 caps = gst_caps_new_simple ("audio/mpeg",
 "mpegversion", G_TYPE_INT, 4,
 "stream-format", G_TYPE_STRING, "raw",
 "rate", G_TYPE_INT, rate,
 "channels", G_TYPE_INT, channels, NULL);
 if (cd) {
 gst_caps_set_simple (caps, "codec_data",
 GST_TYPE_BUFFER, cd, NULL);
 gst_buffer_unref (cd);
 }
 } else if (kind == 2) {
 caps = gst_caps_new_simple ("audio/mpeg",
 "mpegversion", G_TYPE_INT, 1,
 "layer", G_TYPE_INT, 3,
 "rate", G_TYPE_INT, rate,
 "channels", G_TYPE_INT, channels, NULL);
 } else {
 caps = gst_caps_new_simple ("audio/x-raw",
 "format", G_TYPE_STRING, "S16LE",
 "rate", G_TYPE_INT, rate,
 "channels", G_TYPE_INT, channels,
 "layout", G_TYPE_STRING, "interleaved", NULL);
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

/* Convert a tag timestamp to output PTS (ns). The first
 * media timestamp of the first session becomes 0; after a
 * reconnect the offset is chosen so PTS continues from the
 * last output timestamp. */
static GstClockTime
pts_for (Session * s, unsigned tag_ts, int cts_ms)
{
 GstQpRtmpSrc *self = s->self;
 gint64 ms;
 if (!self->offset_valid) {
 self->offset_ms = self->last_out_ms > 0 ?
 self->last_out_ms + 100 - (gint64) tag_ts :
 -(gint64) tag_ts;
 self->offset_valid = TRUE;
 dlog ("pts offset %lld ms (tag ts %u)",
 (long long) self->offset_ms, tag_ts);
 }
 ms = (gint64) tag_ts + cts_ms + self->offset_ms;
 if (ms < 0)
 ms = 0;
 if (ms > self->last_out_ms)
 self->last_out_ms = ms;
 return (GstClockTime) ms * GST_MSECOND;
}

/* Wait until the media clock says it is time to hand over this
 * buffer. Returns 1 when the buffer may be pushed, 0 when the
 * stream is too far behind and the media has to be skipped (the
 * caller then waits for the next key frame). is_key is set for a
 * key frame: it is the frame the media is moved forward to, so
 * the decoder always gets a clean start.
 *
 * The sinks run with sync=false, so the picture advances at the
 * rate the buffers are handed over, not at the rate of the media
 * clock. RTMP delivers the frames of a second in a few TCP
 * bursts, so without this the picture plays back as fast forward
 * inside a burst and freezes in front of it. A buffer that is a
 * little late is not dropped: the pacer absorbs the lateness,
 * the buffer goes out now and the following ones keep the media
 * rate, so the decoder reference chain stays intact and the
 * picture never jumps.
 *
 * Only a stream that is more than PACE_HARD_LAG_US behind the
 * wall clock moves the media forward; then the audio is skipped
 * together with the video, so that the audio and the picture
 * stay on the same media time. */
static int
rtmp_pace_wait (GstQpRtmpSrc * self, GstClockTime pts, int is_key,
 int is_video)
{
 gint64 media_us = (gint64) (pts / 1000);
 gint64 now = now_us ();
 gint64 target, drift;
 int pace;

 if (!is_video) {
 /* Audio does not drive the pacer: interleaving audio
 * and video media times (video carries the composition
 * offset) distorts the spacing, and the audio sink
 * blocks naturally when its buffer is full. Audio is
 * only dropped while the video side is catching up,
 * so both stay on the same media time. */
 return self->pacer.catching_up ? 0 : 1;
 }
 target = qp_pace_target (&self->pacer, media_us, now);
 drift = self->pacer.drift_us;
 pace = qp_pace_accept (&self->pacer, media_us, now, is_key, 1);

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
 * whole jump, so re-anchor and push now instead. */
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
push_buffer (GstQpRtmpSrc * self, GstPad * pad,
 const unsigned char *data, int len,
 GstClockTime pts, GstClockTime dts, GstClockTime duration,
 int is_key)
{
 GstBuffer *buf;
 GstMapInfo map;
 GstFlowReturn ret;
 if (!rtmp_pace_wait (self, pts, is_key, pad == self->video_pad))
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
 ret = GST_FLOW_OK; /* branch not in pipeline */
 return ret;
}

/* ---------- FLV tag handling ---------- */

static void
store_seq_header (Session * s, const unsigned char *p, int len)
{
 GstQpRtmpSrc *self = s->self;
 Buf b = { NULL, 0, 0 };
 int i, count, pos;
 static const unsigned char start_code[4] = { 0, 0, 0, 1 };
 if (len < 7)
 return;
 self->nal_len_size = (p[4] & 0x03) + 1;
 pos = 5;
 count = p[pos++] & 0x1F;
 for (i = 0; i < count; i++) {
 int n;
 if (pos + 2 > len)
 goto done;
 n = (p[pos] << 8) | p[pos + 1];
 pos += 2;
 if (pos + n > len)
 goto done;
 buf_put (&b, start_code, 4);
 buf_put (&b, p + pos, n);
 pos += n;
 }
 if (pos >= len)
 goto done;
 count = p[pos++];
 for (i = 0; i < count; i++) {
 int n;
 if (pos + 2 > len)
 goto done;
 n = (p[pos] << 8) | p[pos + 1];
 pos += 2;
 if (pos + n > len)
 goto done;
 buf_put (&b, start_code, 4);
 buf_put (&b, p + pos, n);
 pos += n;
 }
done:
 if (b.len > 0) {
 free (self->spspps);
 self->spspps = b.data;
 self->spspps_len = b.len;
 dlog ("h264 seq header: sps/pps %d bytes, nal len size %d",
 b.len, self->nal_len_size);
 } else {
 free (b.data);
 }
}

static int
au_has_sps (const unsigned char *p, int len, int nal_len_size)
{
 int pos = 0;
 while (pos + nal_len_size <= len) {
 int n = 0, i;
 for (i = 0; i < nal_len_size; i++)
 n = (n << 8) | p[pos + i];
 pos += nal_len_size;
 if (n <= 0 || pos + n > len)
 return 0;
 if ((p[pos] & 0x1F) == 7)
 return 1;
 pos += n;
 }
 return 0;
}

static GstFlowReturn
handle_video_au (Session * s, const unsigned char *p, int len,
 unsigned tag_ts, int cts_ms, int keyframe)
{
 GstQpRtmpSrc *self = s->self;
 Buf b = { NULL, 0, 0 };
 static const unsigned char start_code[4] = { 0, 0, 0, 1 };
 int pos = 0, nals = 0;
 GstFlowReturn ret;
 if (s->need_key && !keyframe)
 return GST_FLOW_OK;
 if (keyframe)
 s->need_key = 0;
 if (keyframe && self->spspps &&
 !au_has_sps (p, len, self->nal_len_size))
 buf_put (&b, self->spspps, self->spspps_len);
 while (pos + self->nal_len_size <= len) {
 int n = 0, i;
 for (i = 0; i < self->nal_len_size; i++)
 n = (n << 8) | p[pos + i];
 pos += self->nal_len_size;
 if (n <= 0 || pos + n > len)
 break;
 buf_put (&b, start_code, 4);
 buf_put (&b, p + pos, n);
 pos += n;
 nals++;
 }
 if (nals == 0) {
 free (b.data);
 return GST_FLOW_OK;
 }
 ensure_video_caps (s);
 ret = push_buffer (self, self->video_pad, b.data, b.len,
 pts_for (s, tag_ts, cts_ms), pts_for (s, tag_ts, 0),
 GST_CLOCK_TIME_NONE, keyframe);
 free (b.data);
 s->video_frames++;
 if (s->video_frames == 1 || s->video_frames % 300 == 0)
 dlog ("video frames %llu (key=%d)",
 (unsigned long long) s->video_frames, keyframe);
 return ret;
}

static GstFlowReturn
handle_video (Session * s, const unsigned char *p, int len,
 unsigned tag_ts)
{
 if (len < 1)
 return GST_FLOW_OK;
 if (p[0] & 0x80) { /* Enhanced RTMP */
 int frame_type = (p[0] >> 4) & 0x07;
 int packet_type = p[0] & 0x0F;
 int keyframe = (frame_type == 1);
 if (len < 5)
 return GST_FLOW_OK;
 if (memcmp (p + 1, "avc1", 4) != 0) {
 if (!s->logged_bad_video) {
 dlog ("unsupported enhanced video fourcc %.4s",
 p + 1);
 s->logged_bad_video = 1;
 }
 return GST_FLOW_OK;
 }
 switch (packet_type) {
 case 0: /* sequence start */
 store_seq_header (s, p + 5, len - 5);
 return GST_FLOW_OK;
 case 1: { /* coded frames, CTS24 first */
 int cts;
 if (len < 8)
 return GST_FLOW_OK;
 cts = (p[5] << 16) | (p[6] << 8) | p[7];
 if (cts & 0x800000)
 cts -= 0x1000000;
 return handle_video_au (s, p + 8, len - 8,
 tag_ts, cts, keyframe);
 }
 case 3: /* coded frames X, no CTS */
 return handle_video_au (s, p + 5, len - 5,
 tag_ts, 0, keyframe);
 default: /* seq end, metadata, ... */
 return GST_FLOW_OK;
 }
 }
 {
 int frame_type = (p[0] >> 4) & 0x0F;
 int codec = p[0] & 0x0F;
 int keyframe = (frame_type == 1);
 if (codec != 7) { /* only AVC */
 if (!s->logged_bad_video) {
 dlog ("unsupported video codec id %d", codec);
 s->logged_bad_video = 1;
 }
 return GST_FLOW_OK;
 }
 if (len < 5)
 return GST_FLOW_OK;
 if (p[1] == 0) {
 store_seq_header (s, p + 5, len - 5);
 return GST_FLOW_OK;
 }
 if (p[1] != 1)
 return GST_FLOW_OK;
 {
 int cts = (p[2] << 16) | (p[3] << 8) | p[4];
 if (cts & 0x800000)
 cts -= 0x1000000;
 return handle_video_au (s, p + 5, len - 5,
 tag_ts, cts, keyframe);
 }
 }
}

static const int aac_rates[16] = {
 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
 16000, 12000, 11025, 8000, 7350, 0, 0, 0
};

static void
store_asc (Session * s, const unsigned char *p, int len)
{
 GstQpRtmpSrc *self = s->self;
 int obj, idx, ch, rate;
 if (len < 2)
 return;
 free (self->asc);
 self->asc = malloc (len);
 memcpy (self->asc, p, len);
 self->asc_len = len;
 obj = p[0] >> 3;
 idx = ((p[0] & 0x07) << 1) | (p[1] >> 7);
 if (idx == 15) {
 if (len < 5)
 return;
 rate = (p[1] & 0x7F) << 17 | p[2] << 9 |
 p[3] << 1 | p[4] >> 7;
 ch = (p[4] >> 3) & 0x0F;
 } else {
 rate = aac_rates[idx];
 ch = (p[1] >> 3) & 0x0F;
 }
 if (ch == 7)
 ch = 8;
 if (rate <= 0 || ch <= 0) {
 dlog ("bad ASC obj=%d rate=%d ch=%d", obj, rate, ch);
 return;
 }
 self->audio_rate = rate;
 self->audio_channels = ch;
 dlog ("aac seq header: obj=%d rate=%d ch=%d", obj, rate, ch);
 ensure_audio_caps (s, 1, rate, ch);
}

static int
alaw_decode (unsigned char a)
{
 int sign, exp, mant, v;
 a ^= 0x55;
 sign = a & 0x80;
 exp = (a >> 4) & 0x07;
 mant = a & 0x0F;
 v = mant << 4;
 if (exp == 0)
 v += 8;
 else if (exp == 1)
 v += 0x108;
 else
 v = (v + 0x108) << (exp - 1);
 return sign ? v : -v;
}

static int
mulaw_decode (unsigned char u)
{
 int sign, exp, mant, v;
 u = ~u;
 sign = u & 0x80;
 exp = (u >> 4) & 0x07;
 mant = u & 0x0F;
 v = ((mant << 3) + 0x84) << exp;
 v -= 0x84;
 return sign ? -v : v;
}

static GstFlowReturn
handle_audio (Session * s, const unsigned char *p, int len,
 unsigned tag_ts)
{
 GstQpRtmpSrc *self = s->self;
 int format, rate_code, channels;
 static const int flv_rates[4] = { 5500, 11025, 22050, 44100 };
 GstFlowReturn ret;
 if (len < 1)
 return GST_FLOW_OK;
 format = (p[0] >> 4) & 0x0F;
 rate_code = (p[0] >> 2) & 0x03;
 channels = (p[0] & 0x01) ? 2 : 1;
 switch (format) {
 case 10: /* AAC */
 if (len < 2)
 return GST_FLOW_OK;
 if (p[1] == 0) {
 store_asc (s, p + 2, len - 2);
 return GST_FLOW_OK;
 }
 if (self->audio_caps_kind != 1)
 return GST_FLOW_OK; /* no seq header yet */
 ret = push_buffer (self, self->audio_pad, p + 2, len - 2,
 pts_for (s, tag_ts, 0), pts_for (s, tag_ts, 0),
 self->audio_rate > 0 ?
 gst_util_uint64_scale_int (GST_SECOND, 1024,
 self->audio_rate) : GST_CLOCK_TIME_NONE, 0);
 break;
 case 2: /* MP3 */
 ensure_audio_caps (s, 2, flv_rates[rate_code],
 channels);
 ret = push_buffer (self, self->audio_pad, p + 1, len - 1,
 pts_for (s, tag_ts, 0), pts_for (s, tag_ts, 0),
 GST_CLOCK_TIME_NONE, 0);
 break;
 case 7: /* G.711 A-law */
 case 8: { /* G.711 mu-law */
 /* Decode to S16LE PCM (no alawdec on device). */
 unsigned char *pcm = malloc ((len - 1) * 2);
 int i;
 if (!pcm)
 return GST_FLOW_ERROR;
 for (i = 0; i < len - 1; i++) {
 int v = format == 7 ?
 alaw_decode (p[1 + i]) :
 mulaw_decode (p[1 + i]);
 pcm[i * 2] = (unsigned char) (v & 0xFF);
 pcm[i * 2 + 1] =
 (unsigned char) ((v >> 8) & 0xFF);
 }
 ensure_audio_caps (s, 3, 8000, channels);
 ret = push_buffer (self, self->audio_pad, pcm,
 (len - 1) * 2,
 pts_for (s, tag_ts, 0), pts_for (s, tag_ts, 0),
 GST_CLOCK_TIME_NONE, 0);
 free (pcm);
 break;
 }
 default:
 if (!s->logged_bad_audio) {
 dlog ("unsupported audio format id %d", format);
 s->logged_bad_audio = 1;
 }
 return GST_FLOW_OK;
 }
 s->audio_frames++;
 if (s->audio_frames == 1 || s->audio_frames % 500 == 0)
 dlog ("audio frames %llu",
 (unsigned long long) s->audio_frames);
 return ret;
}

/* ---------- metadata / commands ---------- */

/* onMetaData: walk the ECMA array for width/height. */
static void
handle_metadata (Session * s, AmfRd * r)
{
 /* r is positioned after the "onMetaData" string. */
 unsigned type;
 if (r->p >= r->end)
 return;
 type = *r->p;
 if (type == 0x08) {
 if (r->end - r->p < 5)
 return;
 r->p += 5; /* type + count */
 } else if (type == 0x03) {
 r->p++;
 } else {
 return;
 }
 for (;;) {
 int n;
 char key[64];
 if (r->end - r->p < 2)
 return;
 n = (r->p[0] << 8) | r->p[1];
 r->p += 2;
 if (n == 0)
 return;
 if (r->end - r->p < n)
 return;
 if (n < (int) sizeof (key)) {
 memcpy (key, r->p, n);
 key[n] = '\0';
 } else {
 key[0] = '\0';
 }
 r->p += n;
 if (!strcmp (key, "width") || !strcmp (key, "height")) {
 double v = 0;
 if (amf_skip (r, &v) < 0)
 return;
 if (!strcmp (key, "width"))
 s->meta_width = (int) v;
 else
 s->meta_height = (int) v;
 } else {
 if (amf_skip (r, NULL) < 0)
 return;
 }
 }
}

static int
contains_str (const unsigned char *p, int len, const char *needle)
{
 int n = (int) strlen (needle), i;
 if (n > len)
 return 0;
 for (i = 0; i + n <= len; i++)
 if (!memcmp (p + i, needle, n))
 return 1;
 return 0;
}

/* Returns 0 to continue, -1 to end the session. */
static int
handle_command (Session * s, const RtmpUrl * u,
 const unsigned char *p, int len, int amf3)
{
 AmfRd r;
 char name[64];
 double txn = -1, last_num = 0;
 int have_num = 0;
 r.p = p + (amf3 ? 1 : 0);
 r.end = p + len;
 if (amf_read_str (&r, name, sizeof (name)) < 0)
 return 0;
 if (amf_skip (&r, &txn) < 0)
 txn = -1;
 /* Remaining args: remember the last number (stream id
 * in the createStream _result). */
 while (r.p < r.end) {
 double v;
 const unsigned char *save = r.p;
 if (amf_skip (&r, &v) < 0) {
 r.p = save;
 break;
 }
 if (*save == 0x00) {
 last_num = v;
 have_num = 1;
 }
 }
 dlog ("command %s txn=%.0f", name, txn);
 if (!strcmp (name, "_result")) {
 if (!s->got_connect_result) {
 Buf b = { NULL, 0, 0 };
 s->got_connect_result = 1;
 amf_str (&b, "createStream");
 amf_num (&b, 2);
 amf_null (&b);
 if (send_command (s, 0, &b) < 0) {
 free (b.data);
 return -1;
 }
 free (b.data);
 } else if (!s->got_stream_id) {
 Buf b = { NULL, 0, 0 };
 unsigned char uc[8];
 s->got_stream_id = 1;
 s->stream_id = have_num ? last_num : 1;
 dlog ("stream id %.0f, sending play", s->stream_id);
 amf_str (&b, "play");
 amf_num (&b, 0);
 amf_null (&b);
 amf_str (&b, u->stream);
 amf_num (&b, -2000); /* live */
 if (send_command (s,
 (unsigned) s->stream_id, &b) < 0) {
 free (b.data);
 return -1;
 }
 free (b.data);
 /* Set Buffer Length: 3000 ms. */
 uc[0] = (unsigned char) ((unsigned) s->stream_id >> 24);
 uc[1] = (unsigned char) ((unsigned) s->stream_id >> 16);
 uc[2] = (unsigned char) ((unsigned) s->stream_id >> 8);
 uc[3] = (unsigned char) (unsigned) s->stream_id;
 uc[4] = 0; uc[5] = 0; uc[6] = 0x0B; uc[7] = 0xB8;
 send_user_control (s, 3, uc, 8);
 s->playing = 1;
 }
 return 0;
 }
 if (!strcmp (name, "_error")) {
 dlog ("server _error txn=%.0f", txn);
 return -1;
 }
 if (!strcmp (name, "onStatus")) {
 if (contains_str (p, len,
 "NetStream.Play.StreamNotFound") ||
 contains_str (p, len, "NetStream.Play.Failed") ||
 contains_str (p, len,
 "NetStream.Connect.Rejected") ||
 contains_str (p, len,
 "NetStream.Connect.InvalidApp")) {
 dlog ("onStatus fatal");
 return -1;
 }
 if (contains_str (p, len, "NetStream.Play.Stop") ||
 contains_str (p, len,
 "NetStream.Play.UnpublishNotify")) {
 dlog ("onStatus stream stopped");
 return -1;
 }
 if (contains_str (p, len, "NetStream.Play.Start"))
 dlog ("onStatus play start");
 return 0;
 }
 if (!strcmp (name, "close"))
 return -1;
 /* onBWDone, |RtmpSampleAccess, etc.: ignore. */
 return 0;
}

static int
handle_data (Session * s, const unsigned char *p, int len, int amf3)
{
 AmfRd r;
 char name[64];
 r.p = p + (amf3 ? 1 : 0);
 r.end = p + len;
 if (amf_read_str (&r, name, sizeof (name)) < 0)
 return 0;
 if (!strcmp (name, "onMetaData")) {
 handle_metadata (s, &r);
 dlog ("metadata %dx%d", s->meta_width, s->meta_height);
 }
 return 0;
}

/* Dispatch one complete RTMP message. Returns 0 continue,
 * -1 end session. Flow errors from pads are not fatal here
 * except FLUSHING while stopping. */
static int
dispatch (Session * s, const RtmpUrl * u, unsigned msg_type,
 unsigned tag_ts, const unsigned char *p, int len)
{
 GstFlowReturn ret = GST_FLOW_OK;
 s->last_media_us = now_us ();
 switch (msg_type) {
 case 1: /* set chunk size */
 if (len >= 4) {
 unsigned v = ((unsigned) p[0] << 24) |
 ((unsigned) p[1] << 16) |
 ((unsigned) p[2] << 8) | p[3];
 v &= 0x7FFFFFFF;
 if (v > 0 && v <= 16777216) {
 s->in_chunk_size = (int) v;
 dlog ("in chunk size %d", s->in_chunk_size);
 }
 }
 return 0;
 case 2: /* abort: handled by caller
 * via csid in payload */
 if (len >= 4) {
 unsigned csid = ((unsigned) p[0] << 24) |
 ((unsigned) p[1] << 16) |
 ((unsigned) p[2] << 8) | p[3];
 if (csid < (unsigned) s->cs_cap) {
 s->cs[csid].buf_len = 0;
 s->cs[csid].remaining = 0;
 }
 }
 return 0;
 case 3: /* acknowledgement */
 return 0;
 case 4: /* user control */
 if (len >= 2) {
 unsigned ev = (p[0] << 8) | p[1];
 if (ev == 6 && len >= 6) {
 /* ping request -> ping response */
 send_user_control (s, 7, p + 2, 4);
 } else if (ev == 1) {
 dlog ("user control stream EOF");
 return -1;
 }
 }
 return 0;
 case 5: /* window acknowledgement size */
 if (len >= 4) {
 s->window_ack = ((unsigned) p[0] << 24) |
 ((unsigned) p[1] << 16) |
 ((unsigned) p[2] << 8) | p[3];
 dlog ("window ack %u", s->window_ack);
 }
 return 0;
 case 6: /* set peer bandwidth */
 if (len >= 4) {
 unsigned v = ((unsigned) p[0] << 24) |
 ((unsigned) p[1] << 16) |
 ((unsigned) p[2] << 8) | p[3];
 send_window_ack (s, v);
 }
 return 0;
 case 8:
 ret = handle_audio (s, p, len, tag_ts);
 break;
 case 9:
 ret = handle_video (s, p, len, tag_ts);
 break;
 case 15: /* data AMF3 */
 return handle_data (s, p, len, 1);
 case 17: /* command AMF3 */
 return handle_command (s, u, p, len, 1);
 case 18: /* data AMF0 */
 return handle_data (s, p, len, 0);
 case 20: /* command AMF0 */
 return handle_command (s, u, p, len, 0);
 case 22: { /* aggregate */
 int pos = 0;
 while (pos + 11 <= len) {
 unsigned sub_type = p[pos];
 int sub_len = (p[pos + 1] << 16) |
 (p[pos + 2] << 8) | p[pos + 3];
 unsigned sub_ts = (p[pos + 4] << 16) |
 (p[pos + 5] << 8) | p[pos + 6] |
 ((unsigned) p[pos + 7] << 24);
 pos += 11;
 if (pos + sub_len + 4 > len)
 break;
 if (dispatch (s, u, sub_type, sub_ts,
 p + pos, sub_len) < 0)
 return -1;
 pos += sub_len + 4; /* prev tag size */
 }
 return 0;
 }
 default:
 return 0;
 }
 if (ret == GST_FLOW_FLUSHING && s->self->stop)
 return -1;
 return 0;
}

/* ---------- chunk stream reader ---------- */

static struct ChunkState *
cs_get (Session * s, int csid)
{
 if (csid < 0 || csid > 65599)
 return NULL;
 if (csid >= s->cs_cap) {
 int ncap = csid + 16;
 s->cs = realloc (s->cs,
 ncap * sizeof (struct ChunkState));
 memset (s->cs + s->cs_cap, 0,
 (ncap - s->cs_cap) * sizeof (struct ChunkState));
 s->cs_cap = ncap;
 }
 return &s->cs[csid];
}

/* Read chunks until one complete message is dispatched.
 * Returns 0 continue, -1 end session. */
static int
read_one_message (Session * s, const RtmpUrl * u)
{
 for (;;) {
 unsigned char b0;
 int fmt, csid;
 struct ChunkState *cs;
 gint64 deadline = s->last_media_us +
 (gint64) s->self->timeout_sec * 1000000 * 3;
 if (conn_read_exact (s, &b0, 1, deadline) < 0)
 return -1;
 fmt = b0 >> 6;
 csid = b0 & 0x3F;
 if (csid == 0) {
 unsigned char c;
 if (conn_read_exact (s, &c, 1, deadline) < 0)
 return -1;
 csid = 64 + c;
 } else if (csid == 1) {
 unsigned char c[2];
 if (conn_read_exact (s, c, 2, deadline) < 0)
 return -1;
 csid = 64 + c[0] + (c[1] << 8);
 }
 cs = cs_get (s, csid);
 if (!cs)
 return -1;
 if (fmt == 0 || fmt == 1 || fmt == 2) {
 unsigned char h[11];
 int hlen = fmt == 0 ? 11 : fmt == 1 ? 7 : 3;
 unsigned ts_field;
 if (conn_read_exact (s, h, hlen, deadline) < 0)
 return -1;
 ts_field = (h[0] << 16) | (h[1] << 8) | h[2];
 if (fmt == 0) {
 cs->timestamp = ts_field;
 cs->msg_len = (h[3] << 16) | (h[4] << 8) | h[5];
 cs->msg_type = h[6];
 cs->msg_stream = h[7] | (h[8] << 8) |
 (h[9] << 16) | ((unsigned) h[10] << 24);
 } else if (fmt == 1) {
 cs->timestamp += ts_field;
 cs->msg_len = (h[3] << 16) | (h[4] << 8) | h[5];
 cs->msg_type = h[6];
 } else {
 cs->timestamp += ts_field;
 }
 cs->ext_ts = (ts_field == 0xFFFFFF);
 if (cs->ext_ts) {
 unsigned char e[4];
 unsigned ext;
 if (conn_read_exact (s, e, 4, deadline) < 0)
 return -1;
 ext = ((unsigned) e[0] << 24) |
 ((unsigned) e[1] << 16) |
 ((unsigned) e[2] << 8) | e[3];
 if (fmt == 0)
 cs->timestamp = ext;
 else
 cs->timestamp = cs->timestamp -
 0xFFFFFF + ext;
 }
 cs->buf_len = 0;
 cs->remaining = (int) cs->msg_len;
 if (cs->msg_len > 16 * 1024 * 1024) {
 dlog ("message too large %u", cs->msg_len);
 return -1;
 }
 } else {
 /* fmt 3: continuation, or new message with same
 * header. If previous message completed, this
 * starts a new one (timestamp delta repeats:
 * not tracked exactly; servers use fmt 1/2 for
 * new media messages in practice). Extended
 * timestamp is present again when ext_ts. */
 if (cs->remaining == 0 && cs->buf_len > 0) {
 cs->buf_len = 0;
 cs->remaining = (int) cs->msg_len;
 }
 if (cs->ext_ts) {
 unsigned char e[4];
 if (conn_read_exact (s, e, 4, deadline) < 0)
 return -1;
 /* For a continuation chunk the ext field is
 * the same absolute timestamp; for a new
 * message it is also absolute. Take it. */
 if (cs->buf_len == 0)
 cs->timestamp = ((unsigned) e[0] << 24) |
 ((unsigned) e[1] << 16) |
 ((unsigned) e[2] << 8) | e[3];
 }
 }
 {
 int take = cs->remaining;
 if (take > s->in_chunk_size)
 take = s->in_chunk_size;
 if (take > 0) {
 if (cs->buf_len + take > cs->buf_cap) {
 cs->buf_cap = (cs->buf_len + take) * 2;
 cs->buf = realloc (cs->buf, cs->buf_cap);
 }
 if (conn_read_exact (s, cs->buf + cs->buf_len,
 take, deadline) < 0)
 return -1;
 cs->buf_len += take;
 cs->remaining -= take;
 }
 }
 /* Acknowledgement accounting. */
 if (s->window_ack > 0 &&
 s->bytes_recv - s->bytes_acked >= s->window_ack) {
 send_ack (s, (unsigned) s->bytes_recv);
 s->bytes_acked = s->bytes_recv;
 }
 if (cs->remaining == 0) {
 int rc = dispatch (s, u, cs->msg_type,
 cs->timestamp, cs->buf, cs->buf_len);
 /* Keep buf_len so fmt3-new-message detection
 * above works; buf is reused next message. */
 if (rc < 0)
 return -1;
 return 0;
 }
 }
}

/* ---------- session ---------- */

static int
handshake (Session * s)
{
 unsigned char c0c1[1537];
 unsigned char s0s1s2[3073];
 gint64 deadline = now_us () +
 (gint64) s->self->timeout_sec * 1000000;
 c0c1[0] = 3;
 memset (c0c1 + 1, 0, 8); /* time + zero */
 rand_bytes (c0c1 + 9, 1528);
 if (conn_write_all (s, c0c1, 1537) < 0)
 return -1;
 if (conn_read_exact (s, s0s1s2, 3073, deadline) < 0)
 return -1;
 if (s0s1s2[0] != 3) {
 dlog ("bad handshake version %d", s0s1s2[0]);
 return -1;
 }
 /* C2 = echo of S1 (simple handshake). */
 if (conn_write_all (s, s0s1s2 + 1, 1536) < 0)
 return -1;
 return 0;
}

static int
run_session (GstQpRtmpSrc * self, const RtmpUrl * u)
{
 Session s;
 Buf b = { NULL, 0, 0 };
 unsigned char cs_msg[4];
 int rc = -1, i;
 memset (&s, 0, sizeof (s));
 s.self = self;
 s.fd = -1;
 s.in_chunk_size = 128;
 s.need_key = 1;
 s.last_media_us = now_us ();
 dlog ("connect %s:%d app=%s tls=%d", u->host, u->port,
 u->app, u->tls);
 if (tcp_connect (&s, u, self->timeout_sec) < 0) {
 dlog ("tcp/tls connect failed");
 goto done;
 }
 if (handshake (&s) < 0) {
 dlog ("handshake failed");
 goto done;
 }
 /* Window acknowledgement size + our chunk size. */
 send_window_ack (&s, 2500000);
 cs_msg[0] = (unsigned char) (OUT_CHUNK_SIZE >> 24);
 cs_msg[1] = (unsigned char) (OUT_CHUNK_SIZE >> 16);
 cs_msg[2] = (unsigned char) (OUT_CHUNK_SIZE >> 8);
 cs_msg[3] = (unsigned char) OUT_CHUNK_SIZE;
 send_message (&s, 2, 1, 0, cs_msg, 4);
 /* connect */
 amf_str (&b, "connect");
 amf_num (&b, 1);
 buf_u8 (&b, 0x03); /* object */
 amf_prop_str (&b, "app", u->app);
 amf_prop_str (&b, "type", "nonprivate");
 amf_prop_str (&b, "flashVer", "WIN 32,0,0,465");
 amf_prop_str (&b, "tcUrl", u->tc_url);
 amf_prop_bool (&b, "fpad", 0);
 amf_prop_num (&b, "capabilities", 15);
 amf_prop_num (&b, "audioCodecs", 4071);
 amf_prop_num (&b, "videoCodecs", 252);
 amf_prop_num (&b, "videoFunction", 1);
 buf_u16be (&b, 0);
 buf_u8 (&b, 0x09);
 if (send_command (&s, 0, &b) < 0) {
 dlog ("connect command send failed");
 goto done;
 }
 free (b.data);
 b.data = NULL;
 b.len = b.cap = 0;
 while (!self->stop) {
 if (read_one_message (&s, u) < 0)
 break;
 }
 dlog ("session ended: video=%llu audio=%llu playing=%d "
 "pace_resyncs=%lld pace_lag_ms=%lld pace_drift_ms=%lld",
 (unsigned long long) s.video_frames,
 (unsigned long long) s.audio_frames, s.playing,
 (long long) self->pacer.resyncs,
 (long long) (self->pacer.total_lag_us / 1000),
 (long long) (self->pacer.drift_us / 1000));
 rc = s.playing ? 0 : -1;
done:
 free (b.data);
 for (i = 0; i < s.cs_cap; i++)
 free (s.cs[i].buf);
 free (s.cs);
 conn_close (&s);
 return rc;
}

static void *
worker (void *arg)
{
 GstQpRtmpSrc *self = GST_QP_RTMP_SRC (arg);
 RtmpUrl u;
 int attempt = 0;
 if (!self->location || parse_url (self->location, &u) < 0) {
 dlog ("bad location");
 GST_ELEMENT_ERROR (self, RESOURCE, NOT_FOUND,
 ("Bad RTMP location"), (NULL));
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
 ("RTMP session failed"), (NULL));
 break;
 }
 dlog ("reconnect in 2s (attempt %d, rc=%d)",
 attempt, rc);
 /* New session timestamps restart; offset is
 * recomputed from last_out_ms on first media. */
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
gst_qp_rtmp_src_set_property (GObject * object, guint prop_id,
 const GValue * value, GParamSpec * pspec)
{
 GstQpRtmpSrc *self = GST_QP_RTMP_SRC (object);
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
gst_qp_rtmp_src_get_property (GObject * object, guint prop_id,
 GValue * value, GParamSpec * pspec)
{
 GstQpRtmpSrc *self = GST_QP_RTMP_SRC (object);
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
gst_qp_rtmp_src_change_state (GstElement * element,
 GstStateChange transition)
{
 GstQpRtmpSrc *self = GST_QP_RTMP_SRC (element);
 GstElementClass *parent =
 GST_ELEMENT_CLASS (gst_qp_rtmp_src_parent_class);
 switch (transition) {
 case GST_STATE_CHANGE_READY_TO_PAUSED:
 self->stop = 0;
 self->sock = -1;
 self->offset_valid = FALSE;
 self->last_out_ms = 0;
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
 if (self->sock >= 0)
 shutdown (self->sock, SHUT_RDWR);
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
gst_qp_rtmp_src_finalize (GObject * object)
{
 GstQpRtmpSrc *self = GST_QP_RTMP_SRC (object);
 g_free (self->location);
 free (self->asc);
 free (self->spspps);
 G_OBJECT_CLASS (gst_qp_rtmp_src_parent_class)->finalize (object);
}

static void
gst_qp_rtmp_src_class_init (GstQpRtmpSrcClass * klass)
{
 GObjectClass *gobject_class = G_OBJECT_CLASS (klass);
 GstElementClass *element_class = GST_ELEMENT_CLASS (klass);
 gobject_class->set_property = gst_qp_rtmp_src_set_property;
 gobject_class->get_property = gst_qp_rtmp_src_get_property;
 gobject_class->finalize = gst_qp_rtmp_src_finalize;
 g_object_class_install_property (gobject_class, PROP_LOCATION,
 g_param_spec_string ("location", "Location",
 "RTMP URL (rtmp://host[:port]/app/stream)",
 NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
 g_object_class_install_property (gobject_class, PROP_RETRIES,
 g_param_spec_int ("retries", "Retries",
 "Reconnect attempts after a failed session "
 "(-1 = forever)", -1, 1000000, -1,
 G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
 g_object_class_install_property (gobject_class, PROP_TIMEOUT,
 g_param_spec_int ("timeout", "Timeout",
 "Connect/handshake timeout in seconds; a session "
 "with no message for 3x this is dropped",
 1, 120, 10,
 G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
 element_class->change_state = gst_qp_rtmp_src_change_state;
 gst_element_class_add_static_pad_template (element_class,
 &video_template);
 gst_element_class_add_static_pad_template (element_class,
 &audio_template);
 gst_element_class_set_static_metadata (element_class,
 "RTMP source", "Source/Network",
 "Plays an RTMP stream (H.264 + AAC/MP3/G.711)",
 "qingping-home");
}

static void
gst_qp_rtmp_src_init (GstQpRtmpSrc * self)
{
 self->location = NULL;
 self->retries = -1;
 self->timeout_sec = 10;
 self->thread_running = FALSE;
 self->stop = 0;
 self->sock = -1;
 self->nal_len_size = 4;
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
 GST_DEBUG_CATEGORY_INIT (gst_qp_rtmp_src_debug, "qprtmpsrc",
 0, "RTMP source");
 return gst_element_register (plugin, "qprtmpsrc",
 GST_RANK_NONE, GST_TYPE_QP_RTMP_SRC);
}

GST_PLUGIN_DEFINE (GST_VERSION_MAJOR, GST_VERSION_MINOR,
 qprtmpsrc, "RTMP source", plugin_init,
 "1.0", "LGPL", "qingping-home", "qingping-home");
