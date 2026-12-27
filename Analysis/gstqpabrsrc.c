/* HLS and DASH source elements for Qingping Air Monitor 2.
 * The device GStreamer 1.18 has souphttpsrc/qtdemux but no
 * hlsdemux, dashdemux or tsdemux, so qphlssrc and qpdashsrc
 * implement the client side here:
 * - HTTP(S) GET with redirects, chunked bodies, Range,
 * Basic auth from URL userinfo and a #auth_token=<redacted>
 * fragment sent as a Cookie (same convention as the other
 * qp*src elements). TLS verification is off, matching the
 * LAN self-signed use of the sibling elements.
 * - HLS: master playlist variant choice (H.264, highest
 * bandwidth at or under max-bitrate, else the lowest),
 * separate audio rendition playlists, live (sliding
 * window, starts 2 segments behind the edge) and VOD,
 * EXT-X-MAP fMP4, EXT-X-BYTERANGE, AES-128 segment
 * decryption (SAMPLE-AES is not supported).
 * - DASH: MPD parsing, SegmentTemplate (duration and
 * SegmentTimeline, $RepresentationID$/$Number$/$Time$/
 * $Bandwidth$), SegmentList, BaseURL, static and dynamic
 * (live edge -2 segments, MPD refresh). First Period
 * only; SegmentBase/sidx single-file is not supported.
 * - MPEG-TS demux (PAT/PMT, H.264 PES, AAC ADTS PES) and
 * fMP4 demux (avcC SPS/PPS + length-prefixed NALs to
 * Annex-B, AAC samples wrapped in ADTS headers).
 * Output pads match qpjanussrc naming:
 * video: video/x-h264, stream-format=byte-stream,
 * alignment=au (one access unit per buffer)
 * audio: audio/mpeg, mpegversion=4, stream-format=adts
 * (one ADTS frame per buffer; feeds qpaacdec
 * directly, no aacparse needed)
 * A producer thread fetches and demuxes segments into a
 * small batch queue; a consumer thread paces buffers out
 * by PTS (750 ms lead) so sync=false sinks play in real
 * time. Buffer PTS/DTS are nanoseconds from the first AU.
 * Secrets (password, token) are never logged; the log at
 * /tmp/qpabr.log (RAM) carries hosts and counts only.
 * ASCII only. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/select.h>
#include <time.h>
#include <stdarg.h>
#include <stdint.h>
#include <gst/gst.h>
#include "qppace.h"
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/evp.h>

GST_DEBUG_CATEGORY_STATIC (gst_qp_abr_src_debug);
#define GST_CAT_DEFAULT gst_qp_abr_src_debug

#define MODE_HLS 0
#define MODE_DASH 1
#define MAX_BODY (32 * 1024 * 1024)
/* The 750 ms lead the old absolute schedule used is gone: the
 * pacer hands the buffers over at the media rate, so the producer
 * gets the whole segment time as look ahead. */
/* Drift that is still absorbed silently. Above it the media is
 * moved forward to the next key frame: the frames in between
 * (video and audio) are dropped, so the decoder gets a clean
 * start and the audio and the picture stay on the same media
 * time.
 *
 * The threshold has to be at least as large as the GOP of the
 * stream, otherwise the jump would move the picture ahead of
 * the real time reference instead of behind it. The test
 * stream (Big Buck Bunny) has a key frame every 2 s, so 2 s is
 * the smallest useful value; the same value is used by the
 * RTMP, WHEP and SRT elements so that all four behave the
 * same way. */
#define PACE_HARD_LAG_US 2000000

enum { PROP_0, PROP_LOCATION, PROP_MAX_BITRATE, PROP_USER_AGENT };

typedef struct _QpAbrSrc QpAbrSrc;
typedef struct _Batch Batch;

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

struct _Batch {
 Au *aus;
 int n;
 int cap;
 int eos;
 int error;
 Batch *next;
};

struct _QpAbrSrc {
 GstElement element;
 GstPad *video_pad;
 GstPad *audio_pad;
 gchar *location;
 gchar *user_agent;
 gint max_bitrate;
 int mode;
 pthread_t consumer;
 pthread_t producer;
 gboolean threads_running;
 volatile int stop;
 volatile int sock;
 pthread_mutex_t lock;
 pthread_cond_t cond_not_empty;
 pthread_cond_t cond_not_full;
 Batch *q_head;
 Batch *q_tail;
 int q_len;
 int q_max;
};

/* ---------- small helpers ---------- */

static int64_t
now_us (void)
{
 struct timespec ts;
 clock_gettime (CLOCK_MONOTONIC, &ts);
 return (int64_t) ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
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
 FILE *f = fopen ("/tmp/qpabr.log", "a");
 va_list ap;
 struct timespec ts;
 if (!f)
 return;
 clock_gettime (CLOCK_REALTIME, &ts);
 fprintf (f, "%lld.%03lld qpabr: ",
 (long long) ts.tv_sec, (long long) (ts.tv_nsec / 1000000));
 va_start (ap, fmt);
 vfprintf (f, fmt, ap);
 va_end (ap);
 fputc ('\n', f);
 fclose (f);
}

static char *
xstrndup (const char *s, size_t n)
{
 char *r = malloc (n + 1);
 if (!r)
 return NULL;
 memcpy (r, s, n);
 r[n] = '\0';
 return r;
}

static char *
xstrdup (const char *s)
{
 return s ? xstrndup (s, strlen (s)) : NULL;
}

typedef struct {
 uint8_t *p;
 size_t len;
 size_t cap;
} Buf;

static int
buf_append (Buf * b, const void *data, size_t n)
{
 if (b->len + n > b->cap) {
 size_t nc = (b->len + n) * 2 + 1024;
 uint8_t *np = realloc (b->p, nc);
 if (!np)
 return -1;
 b->p = np;
 b->cap = nc;
 }
 memcpy (b->p + b->len, data, n);
 b->len += n;
 return 0;
}

static void
sleep_stop (QpAbrSrc * self, int ms)
{
 int done = 0;
 while (!self->stop && done < ms) {
 int step = ms - done > 50 ? 50 : ms - done;
 usleep (step * 1000);
 done += step;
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
b64_encode (const unsigned char *in, int len, char *out)
{
 static const char t[] =
 "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
 "0123456789+/";
 int i, o = 0;
 for (i = 0; i < len; i += 3) {
 int rem = len - i;
 unsigned v = in[i] << 16;
 if (rem > 1)
 v |= in[i + 1] << 8;
 if (rem > 2)
 v |= in[i + 2];
 out[o++] = t[(v >> 18) & 63];
 out[o++] = t[(v >> 12) & 63];
 out[o++] = rem > 1 ? t[(v >> 6) & 63] : '=';
 out[o++] = rem > 2 ? t[v & 63] : '=';
 }
 out[o] = '\0';
}

/* ---------- URL handling ---------- */

/* Split scheme://authority/path... ; path may be empty. */
static int
split_url (const char *url, char *scheme, size_t scap,
 char *authority, size_t acap, char *path, size_t pcap)
{
 const char *p = strstr (url, "://");
 const char *a, *slash;
 if (!p || (size_t) (p - url) >= scap)
 return -1;
 memcpy (scheme, url, p - url);
 scheme[p - url] = '\0';
 a = p + 3;
 slash = strchr (a, '/');
 if (!slash)
 slash = a + strlen (a);
 if ((size_t) (slash - a) >= acap)
 return -1;
 memcpy (authority, a, slash - a);
 authority[slash - a] = '\0';
 if (strlen (slash) >= pcap)
 return -1;
 strcpy (path, slash);
 return 0;
}

/* Remove "." and ".." segments from the path part of a URL
 * (query/fragment suffix and a trailing slash are kept). */
static void
normalize_path (char *url)
{
 char scheme[16], authority[512], path[4096];
 char suf[2048];
 char *suffix, *parts[128];
 char out[4096];
 int n = 0, i, trailing;
 char *save = NULL, *tok, *copy;
 size_t pl;
 if (split_url (url, scheme, sizeof (scheme), authority,
 sizeof (authority), path, sizeof (path)) < 0)
 return;
 suf[0] = '\0';
 suffix = strpbrk (path, "?#");
 if (suffix) {
 strncpy (suf, suffix, sizeof (suf) - 1);
 suf[sizeof (suf) - 1] = '\0';
 *suffix = '\0';
 }
 pl = strlen (path);
 trailing = pl > 1 && (path[pl - 1] == '/' ||
 (pl > 2 && strcmp (path + pl - 2, "/.") == 0) ||
 (pl > 3 && strcmp (path + pl - 3, "/..") == 0));
 copy = xstrdup (path);
 tok = strtok_r (copy, "/", &save);
 while (tok && n < 128) {
 if (strcmp (tok, "..") == 0) {
 if (n > 0)
 n--;
 } else if (strcmp (tok, ".") != 0 && tok[0]) {
 parts[n++] = tok;
 }
 tok = strtok_r (NULL, "/", &save);
 }
 out[0] = '\0';
 for (i = 0; i < n; i++) {
 strcat (out, "/");
 strcat (out, parts[i]);
 }
 if (!out[0])
 strcpy (out, "/");
 else if (trailing)
 strcat (out, "/");
 snprintf (url, 8192, "%s://%s%s%s", scheme, authority,
 out, suf);
 free (copy);
}

/* Resolve rel against base into out (cap 8192). */
static void
resolve_url (const char *base, const char *rel, char *out)
{
 char scheme[16], authority[512], path[4096];
 if (strstr (rel, "://")) {
 strncpy (out, rel, 8191);
 out[8191] = '\0';
 return;
 }
 if (split_url (base, scheme, sizeof (scheme), authority,
 sizeof (authority), path, sizeof (path)) < 0) {
 strncpy (out, rel, 8191);
 out[8191] = '\0';
 return;
 }
 if (rel[0] == '/' && rel[1] == '/') {
 snprintf (out, 8192, "%s:%s", scheme, rel);
 } else if (rel[0] == '/') {
 snprintf (out, 8192, "%s://%s%s", scheme, authority, rel);
 } else if (rel[0] == '?' || rel[0] == '#') {
 char *q = strpbrk (path, "?#");
 if (q)
 *q = '\0';
 snprintf (out, 8192, "%s://%s%s%s", scheme, authority,
 path[0] ? path : "/", rel);
 } else {
 char *q = strpbrk (path, "?#");
 char *slash;
 if (q)
 *q = '\0';
 slash = strrchr (path, '/');
 if (slash)
 slash[1] = '\0';
 else
 strcpy (path, "/");
 snprintf (out, 8192, "%s://%s%s%s", scheme, authority,
 path, rel);
 }
 normalize_path (out);
}

/* ---------- HTTP client ---------- */

typedef struct {
 int fd;
 SSL *ssl;
 SSL_CTX *ctx;
} Conn;

static int
conn_write (Conn * c, const void *data, size_t len)
{
 const uint8_t *p = data;
 size_t sent = 0;
 while (sent < len) {
 int r;
 if (c->ssl)
 r = SSL_write (c->ssl, p + sent, (int) (len - sent));
 else
 r = (int) send (c->fd, p + sent, len - sent, 0);
 if (r <= 0)
 return -1;
 sent += r;
 }
 return 0;
}

static int
conn_read (Conn * c, void *data, size_t len)
{
 if (c->ssl) {
 int r = SSL_read (c->ssl, data, (int) len);
 if (r <= 0) {
 int e = SSL_get_error (c->ssl, r);
 if (e == SSL_ERROR_WANT_READ ||
 e == SSL_ERROR_WANT_WRITE)
 return -2;
 return 0;
 }
 return r;
 }
 {
 ssize_t r = recv (c->fd, data, len, 0);
 if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
 return -2;
 if (r < 0)
 return 0;
 return (int) r;
 }
}

static void
conn_close (QpAbrSrc * self, Conn * c)
{
 if (c->ssl) {
 SSL_shutdown (c->ssl);
 SSL_free (c->ssl);
 c->ssl = NULL;
 }
 if (c->ctx) {
 SSL_CTX_free (c->ctx);
 c->ctx = NULL;
 }
 if (c->fd >= 0) {
 if (self->sock == c->fd)
 self->sock = -1;
 close (c->fd);
 c->fd = -1;
 }
}

/* Keep-alive connection cache (producer thread only).
 * Live HLS/DASH fetch a playlist/MPD plus a segment every
 * few seconds; a fresh TLS handshake per request to a
 * distant CDN can take longer than the segment duration,
 * so connections are reused when the server allows it. */
static __thread Conn cache_conn = { -1, NULL, NULL };
static __thread char cache_key[600];

static void
http_cache_close (QpAbrSrc * self)
{
 if (cache_conn.fd >= 0 || cache_conn.ssl)
 conn_close (self, &cache_conn);
 cache_conn.fd = -1;
 cache_conn.ssl = NULL;
 cache_conn.ctx = NULL;
 cache_key[0] = '\0';
}

/* Is a chunked body complete (terminal chunk received)? */
static int
chunked_complete (const uint8_t * body, size_t len)
{
 size_t pos = 0;
 while (pos < len) {
 const char *eol = strstr ((const char *) body + pos,
 "\r\n");
 long csz;
 if (!eol)
 return 0;
 csz = strtol ((const char *) body + pos, NULL, 16);
 pos = eol - (const char *) body + 2;
 if (csz == 0) {
 /* optional trailer headers, then empty line */
 if (pos + 2 <= len &&
 memcmp (body + pos, "\r\n", 2) == 0)
 return 1;
 return strstr ((const char *) body + pos,
 "\r\n\r\n") != NULL;
 }
 if (csz < 0 || pos + csz + 2 > len)
 return 0;
 pos += csz + 2;
 }
 return 0;
}

/* One HTTP GET. Follows redirects. range_len>0 requests a
 * byte range (sliced locally if the server ignores Range).
 * On success returns 0 and a malloc'd body. final_url (if
 * given, cap 8192) receives the URL after redirects. */
static int
http_get (QpAbrSrc * self, const char *url_in,
 long long range_off, long range_len,
 uint8_t ** out, size_t * out_len, int *status_out,
 char *final_url)
{
 char url[8192];
 int hop;
 *out = NULL;
 *out_len = 0;
 if (status_out)
 *status_out = 0;
 strncpy (url, url_in, sizeof (url) - 1);
 url[sizeof (url) - 1] = '\0';
 for (hop = 0; hop < 6; hop++) {
 char scheme[16], authority[512], path[4096];
 char host[256], port[16], hostport[512];
 char userinfo[512];
 char cookie[512];
 char key[600];
 char *at, *hash;
 int is_https;
 int attempt;
 cookie[0] = '\0';
 hash = strchr (url, '#');
 if (hash) {
 const char *t = strstr (hash, "auth_token=");
 if (t) {
 size_t n = strcspn (t + 11, "&#");
 if (n > 400)
 n = 400;
 snprintf (cookie, sizeof (cookie),
 "auth_token=%.*s", (int) n, t + 11);
 }
 *hash = '\0';
 }
 if (split_url (url, scheme, sizeof (scheme), authority,
 sizeof (authority), path, sizeof (path)) < 0)
 return -1;
 is_https = strcmp (scheme, "https") == 0;
 if (!is_https && strcmp (scheme, "http") != 0)
 return -1;
 userinfo[0] = '\0';
 at = strrchr (authority, '@');
 if (at) {
 size_t n = at - authority;
 if (n >= sizeof (userinfo))
 n = sizeof (userinfo) - 1;
 memcpy (userinfo, authority, n);
 userinfo[n] = '\0';
 memmove (authority, at + 1, strlen (at + 1) + 1);
 }
 strncpy (hostport, authority, sizeof (hostport) - 1);
 hostport[sizeof (hostport) - 1] = '\0';
 if (authority[0] == '[') {
 char *cb = strchr (authority, ']');
 if (!cb)
 return -1;
 snprintf (host, sizeof (host), "%.*s",
 (int) (cb - authority - 1), authority + 1);
 if (cb[1] == ':')
 strncpy (port, cb + 2, sizeof (port) - 1);
 else
 strcpy (port, is_https ? "443" : "80");
 } else {
 char *colon = strrchr (authority, ':');
 if (colon) {
 snprintf (host, sizeof (host), "%.*s",
 (int) (colon - authority), authority);
 strncpy (port, colon + 1, sizeof (port) - 1);
 } else {
 strncpy (host, authority, sizeof (host) - 1);
 strcpy (port, is_https ? "443" : "80");
 }
 }
 host[sizeof (host) - 1] = '\0';
 port[sizeof (port) - 1] = '\0';
 if (!path[0])
 strcpy (path, "/");
 snprintf (key, sizeof (key), "%s://%s", scheme,
 hostport);
 for (attempt = 0; attempt < 2; attempt++) {
 Conn c;
 int reused = 0;
 int status = 0;
 Buf raw = { 0 };
 char req[8192];
 int keepable = 0;
 memset (&c, 0, sizeof (c));
 c.fd = -1;
 if (cache_conn.fd >= 0 &&
 strcmp (cache_key, key) == 0) {
 c = cache_conn;
 cache_conn.fd = -1;
 cache_conn.ssl = NULL;
 cache_conn.ctx = NULL;
 cache_key[0] = '\0';
 reused = 1;
 self->sock = c.fd;
 } else {
 struct addrinfo hints, *res = NULL, *ai;
 http_cache_close (self);
 memset (&hints, 0, sizeof (hints));
 hints.ai_socktype = SOCK_STREAM;
 hints.ai_family = AF_UNSPEC;
 if (getaddrinfo (host, port, &hints, &res) != 0) {
 dlog ("dns fail host=%s", host);
 return -1;
 }
 for (ai = res; ai && !self->stop;
 ai = ai->ai_next) {
 int flags, rc;
 fd_set wf;
 struct timeval tv;
 c.fd = socket (ai->ai_family,
 ai->ai_socktype, ai->ai_protocol);
 if (c.fd < 0)
 continue;
 flags = fcntl (c.fd, F_GETFL, 0);
 fcntl (c.fd, F_SETFL, flags | O_NONBLOCK);
 rc = connect (c.fd, ai->ai_addr,
 ai->ai_addrlen);
 if (rc < 0 && errno == EINPROGRESS) {
 FD_ZERO (&wf);
 FD_SET (c.fd, &wf);
 tv.tv_sec = 8;
 tv.tv_usec = 0;
 rc = select (c.fd + 1, NULL, &wf,
 NULL, &tv);
 if (rc > 0) {
 int err = 0;
 socklen_t el = sizeof (err);
 getsockopt (c.fd, SOL_SOCKET,
 SO_ERROR, &err, &el);
 rc = err ? -1 : 0;
 } else {
 rc = -1;
 }
 }
 fcntl (c.fd, F_SETFL, flags);
 if (rc == 0) {
 struct timeval tv;
 tv.tv_sec = 8;
 tv.tv_usec = 0;
 setsockopt (c.fd, SOL_SOCKET,
 SO_RCVTIMEO, &tv, sizeof (tv));
 setsockopt (c.fd, SOL_SOCKET,
 SO_SNDTIMEO, &tv, sizeof (tv));
 break;
 }
 close (c.fd);
 c.fd = -1;
 }
 freeaddrinfo (res);
 if (c.fd < 0) {
 dlog ("connect fail host=%s", host);
 return -1;
 }
 self->sock = c.fd;
 if (is_https) {
 c.ctx = SSL_CTX_new (TLS_client_method ());
 if (!c.ctx) {
 conn_close (self, &c);
 return -1;
 }
 SSL_CTX_set_verify (c.ctx, SSL_VERIFY_NONE,
 NULL);
 c.ssl = SSL_new (c.ctx);
 if (!c.ssl) {
 conn_close (self, &c);
 return -1;
 }
 SSL_set_fd (c.ssl, c.fd);
 SSL_set_tlsext_host_name (c.ssl, host);
 if (SSL_connect (c.ssl) != 1) {
 dlog ("tls fail host=%s", host);
 conn_close (self, &c);
 return -1;
 }
 }
 }
 {
 char auth[1200];
 char range_hdr[96];
 char cookie_hdr[600];
 auth[0] = '\0';
 range_hdr[0] = '\0';
 cookie_hdr[0] = '\0';
 if (userinfo[0]) {
 char dec[512];
 size_t i, o = 0;
 for (i = 0; userinfo[i] &&
 o < sizeof (dec) - 1; i++) {
 if (userinfo[i] == '%' &&
 hexval (userinfo[i + 1]) >= 0 &&
 hexval (userinfo[i + 2]) >= 0) {
 dec[o++] =
 hexval (userinfo[i + 1]) * 16 +
 hexval (userinfo[i + 2]);
 i += 2;
 } else {
 dec[o++] = userinfo[i];
 }
 }
 dec[o] = '\0';
 if (!strchr (dec, ':'))
 strcat (dec, ":");
 {
 char b64[800];
 b64_encode ((unsigned char *) dec,
 strlen (dec), b64);
 snprintf (auth, sizeof (auth),
 "Authorization: Basic %s\r\n", b64);
 }
 }
 if (cookie[0])
 snprintf (cookie_hdr, sizeof (cookie_hdr),
 "Cookie: %s\r\n", cookie);
 if (range_len > 0)
 snprintf (range_hdr, sizeof (range_hdr),
 "Range: bytes=%lld-%lld\r\n", range_off,
 range_off + range_len - 1);
 snprintf (req, sizeof (req),
 "GET %s HTTP/1.1\r\nHost: %s\r\n"
 "User-Agent: %s\r\nAccept: */*\r\n"
 "Connection: keep-alive\r\n%s%s%s\r\n",
 path, hostport,
 self->user_agent ? self->user_agent :
 "Mozilla/5.0 (X11; Linux aarch64) "
 "AppleWebKit/537.36 (KHTML, like Gecko) "
 "Chrome/120.0 Safari/537.36",
 auth, cookie_hdr, range_hdr);
 }
 if (conn_write (&c, req, strlen (req)) < 0) {
 conn_close (self, &c);
 if (reused && attempt == 0 && !self->stop)
 continue;
 return -1;
 }
 for (;;) {
 uint8_t chunk[32768];
 int r;
 if (self->stop)
 break;
 r = conn_read (&c, chunk, sizeof (chunk));
 if (r == -2)
 continue;
 if (r <= 0)
 break;
 if (buf_append (&raw, chunk, r) < 0)
 break;
 if (raw.len > MAX_BODY + 65536) {
 dlog ("body too large host=%s", host);
 break;
 }
 {
 char *he = strstr ((char *) raw.p,
 "\r\n\r\n");
 if (he) {
 size_t hlen = he - (char *) raw.p + 4;
 char *cl = strcasestr ((char *) raw.p,
 "\r\nContent-Length:");
 char *te = strcasestr ((char *) raw.p,
 "\r\nTransfer-Encoding:");
 if (cl && cl < he) {
 long want = strtol (cl + 17,
 NULL, 10);
 if (want >= 0 && raw.len >=
 hlen + (size_t) want)
 break;
 } else if (te && te < he &&
 strcasestr (te, "chunked") &&
 strcasestr (te, "chunked") < he) {
 if (chunked_complete (raw.p + hlen,
 raw.len - hlen))
 break;
 }
 }
 }
 }
 if (self->stop) {
 conn_close (self, &c);
 free (raw.p);
 return -1;
 }
 if (!raw.p || raw.len < 12 ||
 sscanf ((char *) raw.p, "HTTP/%*s %d",
 &status) != 1) {
 conn_close (self, &c);
 free (raw.p);
 if (reused && attempt == 0)
 continue;
 dlog ("bad http response host=%s", host);
 return -1;
 }
 if (status_out)
 *status_out = status;
 {
 char *he = strstr ((char *) raw.p, "\r\n\r\n");
 uint8_t *body;
 size_t blen;
 char *conn_hdr;
 if (!he) {
 conn_close (self, &c);
 free (raw.p);
 return -1;
 }
 body = (uint8_t *) he + 4;
 blen = raw.len - (body - raw.p);
 /* keepable when the body framing is exact
 * and the server did not ask to close */
 conn_hdr = strcasestr ((char *) raw.p,
 "\r\nConnection:");
 keepable = !(conn_hdr && conn_hdr < he &&
 strcasestr (conn_hdr, "close") &&
 strcasestr (conn_hdr, "close") < he) &&
 strncmp ((char *) raw.p, "HTTP/1.0", 8) != 0;
 if (status == 301 || status == 302 ||
 status == 303 || status == 307 ||
 status == 308) {
 char *loc = strcasestr ((char *) raw.p,
 "\r\nLocation:");
 char locbuf[4096];
 char next[8192];
 int have_loc = 0;
 if (loc && loc < he) {
 char *v = loc + 11;
 char *eol;
 while (*v == ' ' || *v == '\t')
 v++;
 eol = strstr (v, "\r\n");
 if (eol && (size_t) (eol - v) <
 sizeof (locbuf)) {
 memcpy (locbuf, v, eol - v);
 locbuf[eol - v] = '\0';
 have_loc = 1;
 }
 }
 if (keepable &&
 (strcasestr ((char *) raw.p,
 "\r\nContent-Length:") ||
 chunked_complete (body, blen))) {
 cache_conn = c;
 strncpy (cache_key, key,
 sizeof (cache_key) - 1);
 cache_key[sizeof (cache_key) - 1] =
 '\0';
 } else {
 conn_close (self, &c);
 }
 free (raw.p);
 if (!have_loc)
 return -1;
 resolve_url (url, locbuf, next);
 strncpy (url, next, sizeof (url) - 1);
 url[sizeof (url) - 1] = '\0';
 break; /* next hop */
 }
 if (status < 200 || status >= 300) {
 if (keepable &&
 (strcasestr ((char *) raw.p,
 "\r\nContent-Length:") ||
 chunked_complete (body, blen))) {
 cache_conn = c;
 strncpy (cache_key, key,
 sizeof (cache_key) - 1);
 cache_key[sizeof (cache_key) - 1] =
 '\0';
 } else {
 conn_close (self, &c);
 }
 free (raw.p);
 return -1;
 }
 {
 char *te = strcasestr ((char *) raw.p,
 "\r\nTransfer-Encoding:");
 if (te && te < he &&
 strcasestr (te, "chunked") &&
 strcasestr (te, "chunked") < he) {
 Buf dec = { 0 };
 size_t pos = 0;
 int ok = 1;
 while (pos < blen) {
 char *eol = strstr (
 (char *) body + pos, "\r\n");
 long csz;
 if (!eol) {
 ok = 0;
 break;
 }
 csz = strtol ((char *) body + pos,
 NULL, 16);
 pos = eol - (char *) body + 2;
 if (csz == 0)
 break;
 if (csz < 0 || pos + csz > blen) {
 ok = 0;
 break;
 }
 buf_append (&dec, body + pos, csz);
 pos += csz + 2;
 }
 if (!ok) {
 conn_close (self, &c);
 free (dec.p);
 free (raw.p);
 return -1;
 }
 free (raw.p);
 raw.p = dec.p;
 raw.len = dec.len;
 body = raw.p;
 blen = raw.len;
 } else {
 char *cl = strcasestr ((char *) raw.p,
 "\r\nContent-Length:");
 if (cl && cl < he) {
 long want = strtol (cl + 17,
 NULL, 10);
 if (want >= 0 &&
 blen > (size_t) want)
 blen = want;
 } else {
 keepable = 0;
 }
 memmove (raw.p, body, blen);
 body = raw.p;
 }
 }
 if (range_len > 0 && status == 200 &&
 blen >= (size_t) (range_off + range_len)) {
 memmove (body, body + range_off, range_len);
 blen = range_len;
 }
 if (keepable) {
 cache_conn = c;
 strncpy (cache_key, key,
 sizeof (cache_key) - 1);
 cache_key[sizeof (cache_key) - 1] = '\0';
 } else {
 conn_close (self, &c);
 }
 if (final_url) {
 strncpy (final_url, url, 8191);
 final_url[8191] = '\0';
 }
 *out = body;
 *out_len = blen;
 return 0;
 }
 }
 }
 return -1;
}

/* GET with retries for live segments that may not exist yet. */
static int
http_get_retry (QpAbrSrc * self, const char *url,
 long long range_off, long range_len,
 uint8_t ** out, size_t * out_len, int retries)
{
 int i, status = 0;
 for (i = 0;; i++) {
 if (http_get (self, url, range_off, range_len, out,
 out_len, &status, NULL) == 0)
 return 0;
 if (self->stop || i >= retries)
 return -1;
 sleep_stop (self, 700);
 }
}

/* ---------- batch queue ---------- */

static Batch *
batch_new (void)
{
 return calloc (1, sizeof (Batch));
}

static void
batch_free (Batch * b)
{
 int i;
 if (!b)
 return;
 for (i = 0; i < b->n; i++)
 free (b->aus[i].data);
 free (b->aus);
 free (b);
}

static void
batch_add (Batch * b, int video, int64_t pts_ns, int64_t dts_ns,
 int64_t dur_ns, const uint8_t * data, size_t len, int key)
{
 Au *au;
 if (b->n == b->cap) {
 b->cap = b->cap ? b->cap * 2 : 64;
 b->aus = realloc (b->aus, b->cap * sizeof (Au));
 }
 au = &b->aus[b->n];
 au->video = video;
 au->pts_ns = pts_ns;
 au->dts_ns = dts_ns;
 au->dur_ns = dur_ns;
 au->len = len;
 au->key = key;
 au->seq = b->n;
 au->data = malloc (len ? len : 1);
 memcpy (au->data, data, len);
 b->n++;
}

static void
queue_push (QpAbrSrc * self, Batch * b)
{
 pthread_mutex_lock (&self->lock);
 while (self->q_len >= self->q_max && !self->stop)
 pthread_cond_wait (&self->cond_not_full, &self->lock);
 if (self->stop) {
 pthread_mutex_unlock (&self->lock);
 batch_free (b);
 return;
 }
 b->next = NULL;
 if (self->q_tail)
 self->q_tail->next = b;
 else
 self->q_head = b;
 self->q_tail = b;
 self->q_len++;
 pthread_cond_signal (&self->cond_not_empty);
 pthread_mutex_unlock (&self->lock);
}

static Batch *
queue_pop (QpAbrSrc * self)
{
 Batch *b;
 pthread_mutex_lock (&self->lock);
 while (!self->q_head && !self->stop)
 pthread_cond_wait (&self->cond_not_empty, &self->lock);
 b = self->q_head;
 if (b) {
 self->q_head = b->next;
 if (!self->q_head)
 self->q_tail = NULL;
 self->q_len--;
 b->next = NULL;
 pthread_cond_signal (&self->cond_not_full);
 }
 pthread_mutex_unlock (&self->lock);
 return b;
}

/* Number of batches that are fetched but not played yet. A non
 * zero value means there is a backlog that can be removed when
 * the pipeline cannot keep up: the media is then moved forward
 * to the next key frame. When the queue is empty the source
 * itself is the bottleneck (it delivers less media per second
 * than its timestamps claim) and dropping frames would only
 * lose content, so the lag is absorbed instead. */
static int
queue_len (QpAbrSrc * self)
{
 int n;
 pthread_mutex_lock (&self->lock);
 n = self->q_len;
 pthread_mutex_unlock (&self->lock);
 return n;
}

/* ---------- demuxer state ---------- */

typedef struct {
 Buf buf;
 int64_t pts_ns;
 int64_t dts_ns;
 int have;
} PesAcc;

typedef struct {
 int id;
 int is_video;
 int known;
 uint32_t timescale;
 int nal_len;
 uint8_t *sps;
 size_t sps_len;
 uint8_t *pps;
 size_t pps_len;
 int asc_obj;
 int asc_rate_idx;
 int asc_chan;
 int64_t next_dts_units;
 int have_next_dts;
 int64_t pto_ns;
 uint32_t def_dur;
 uint32_t def_size;
 uint32_t def_flags;
} Track;

typedef struct {
 QpAbrSrc *self;
 /* TS */
 int pmt_pid;
 int vpid;
 int apid;
 int logged_unsupported;
 PesAcc vpes;
 PesAcc apes;
 int64_t v_last_raw33;
 int64_t v_wrap;
 int64_t a_last_raw33;
 int64_t a_wrap;
 int64_t last_v_pts_ns;
 int64_t last_a_pts_ns;
 /* fMP4 */
 Track vtrack;
 Track atrack;
 /* PTS normalization across segments/discontinuities */
 int64_t pts_offset_ns;
 int have_last_max;
 int64_t last_max_pts_ns;
} Prod;

static const int aac_rates[13] = {
 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
 16000, 12000, 11025, 8000, 7350
};

/* Apply continuity offset to a finished batch: if the batch
 * starts far from where the previous one ended (restart,
 * discontinuity, epoch change), shift it to follow on. */
static void
batch_normalize (Prod * prod, Batch * b)
{
 int i;
 /* Track-separated min/max : a DASH batch holds
 * 4.000 s of video and 4.010667 s of audio, so mixing
 * tracks made max_pts (audio end) drift 10.67 ms per
 * batch away from min_pts (video start). After about
 * 12.5 min the gap passed 2 s and the discontinuity
 * check below misfired, re-basing PTS about 2 s forward
 * mid-playback. Judge continuity on the video track
 * (audio only when the batch has no video). */
 int64_t v_min = INT64_MAX, v_max = INT64_MIN;
 int64_t a_min = INT64_MAX, a_max = INT64_MIN;
 int64_t min_pts, max_pts;
 if (b->n == 0)
 return;
 for (i = 0; i < b->n; i++) {
 if (b->aus[i].video) {
 if (b->aus[i].pts_ns < v_min)
 v_min = b->aus[i].pts_ns;
 if (b->aus[i].pts_ns > v_max)
 v_max = b->aus[i].pts_ns;
 } else {
 if (b->aus[i].pts_ns < a_min)
 a_min = b->aus[i].pts_ns;
 if (b->aus[i].pts_ns > a_max)
 a_max = b->aus[i].pts_ns;
 }
 }
 min_pts = (v_min != INT64_MAX) ? v_min : a_min;
 max_pts = (v_max != INT64_MIN) ? v_max : a_max;
 if (prod->have_last_max) {
 int64_t start = min_pts + prod->pts_offset_ns;
 if (start < prod->last_max_pts_ns - 2000000000LL ||
 start > prod->last_max_pts_ns + 20000000000LL) {
 prod->pts_offset_ns =
 prod->last_max_pts_ns + 40000000LL - min_pts;
 dlog ("pts discontinuity, re-based");
 }
 }
 for (i = 0; i < b->n; i++) {
 b->aus[i].pts_ns += prod->pts_offset_ns;
 b->aus[i].dts_ns += prod->pts_offset_ns;
 }
 prod->last_max_pts_ns = max_pts + prod->pts_offset_ns;
 prod->have_last_max = 1;
}

/* ---------- MPEG-TS demux ---------- */

static int64_t
ts_pts_unwrap (Prod * prod, int video, int64_t raw33)
{
 int64_t *last = video ? &prod->v_last_raw33 :
 &prod->a_last_raw33;
 int64_t *wrap = video ? &prod->v_wrap : &prod->a_wrap;
 int64_t units;
 if (*last >= 0) {
 if (raw33 < *last - (1LL << 32))
 *wrap += (1LL << 33);
 else if (raw33 > *last + (1LL << 32))
 *wrap -= (1LL << 33);
 }
 *last = raw33;
 units = raw33 + *wrap;
 /* 90 kHz units to ns */
 return (units / 9) * 100000 + (units % 9) * 100000 / 9;
}

static int64_t
parse_pes_pts (const uint8_t * p)
{
 return (((int64_t) (p[0] >> 1) & 7) << 30) |
 ((int64_t) p[1] << 22) |
 (((int64_t) (p[2] >> 1) & 0x7f) << 15) |
 ((int64_t) p[3] << 7) |
 ((int64_t) (p[4] >> 1) & 0x7f);
}

static void
flush_pes (Prod * prod, Batch * b, int video)
{
 PesAcc *pes = video ? &prod->vpes : &prod->apes;
 if (!pes->have || pes->buf.len == 0) {
 pes->buf.len = 0;
 pes->have = 0;
 return;
 }
 if (video) {
 size_t i, start = (size_t) -1;
 int key = 0;
 for (i = 0; i + 3 < pes->buf.len; i++) {
 if (pes->buf.p[i] == 0 && pes->buf.p[i + 1] == 0 &&
 pes->buf.p[i + 2] == 1) {
 int nal = pes->buf.p[i + 3] & 0x1f;
 if (start == (size_t) -1)
 start = i;
 if (nal == 5)
 key = 1;
 }
 }
 if (start != (size_t) -1) {
 int64_t pts = pes->pts_ns;
 int64_t dts = pes->dts_ns;
 if (pts < 0)
 pts = prod->last_v_pts_ns + 33333333LL;
 if (dts < 0)
 dts = pts;
 batch_add (b, 1, pts, dts, 0, pes->buf.p + start,
 pes->buf.len - start, key);
 prod->last_v_pts_ns = pts;
 }
 } else {
 /* split ADTS frames */
 size_t pos = 0;
 int64_t pts = pes->pts_ns;
 int frames = 0;
 if (pts < 0)
 pts = prod->last_a_pts_ns + 21333333LL;
 while (pos + 7 <= pes->buf.len) {
 const uint8_t *p = pes->buf.p + pos;
 int flen, rate_idx, rate;
 int64_t dur;
 if (!(p[0] == 0xff && (p[1] & 0xf6) == 0xf0)) {
 /* resync */
 size_t j;
 int found = 0;
 for (j = pos + 1; j + 1 < pes->buf.len; j++) {
 if (pes->buf.p[j] == 0xff &&
 (pes->buf.p[j + 1] & 0xf6) == 0xf0) {
 pos = j;
 found = 1;
 break;
 }
 }
 if (!found)
 break;
 continue;
 }
 flen = ((p[3] & 3) << 11) | (p[4] << 3) |
 (p[5] >> 5);
 rate_idx = (p[2] >> 2) & 0x0f;
 rate = rate_idx < 13 ? aac_rates[rate_idx] : 48000;
 if (flen < 7 || pos + flen > pes->buf.len)
 break;
 dur = 1024LL * 1000000000LL / rate;
 batch_add (b, 0, pts, pts, dur, p, flen, 1);
 pts += dur;
 pos += flen;
 frames++;
 }
 if (frames == 0 && !prod->logged_unsupported) {
 prod->logged_unsupported = 1;
 dlog ("audio PES is not ADTS (LATM/MP3?), dropped");
 }
 if (frames > 0)
 prod->last_a_pts_ns = pts;
 }
 pes->buf.len = 0;
 pes->have = 0;
 pes->pts_ns = -1;
 pes->dts_ns = -1;
}

static void
demux_ts (Prod * prod, Batch * b, const uint8_t * data, size_t len)
{
 size_t off = 0, i;
 /* find sync: 0x47 repeated every 188 bytes */
 for (i = 0; i + 376 < len; i++) {
 if (data[i] == 0x47 && data[i + 188] == 0x47 &&
 data[i + 376] == 0x47) {
 off = i;
 break;
 }
 }
 for (; off + 188 <= len; off += 188) {
 const uint8_t *pkt = data + off;
 int pusi, pid, afc, poff;
 if (pkt[0] != 0x47)
 continue;
 pusi = (pkt[1] >> 6) & 1;
 pid = ((pkt[1] & 0x1f) << 8) | pkt[2];
 afc = (pkt[3] >> 4) & 3;
 if (afc == 0 || afc == 2)
 continue;
 poff = 4;
 if (afc == 3)
 poff += 1 + pkt[4];
 if (poff >= 188)
 continue;
 if (pid == 0 && pusi) {
 /* PAT */
 const uint8_t *p = pkt + poff;
 int plen = 188 - poff;
 int pointer = p[0];
 p += 1 + pointer;
 plen -= 1 + pointer;
 if (plen >= 12 && p[0] == 0) {
 int seclen = ((p[1] & 0x0f) << 8) | p[2];
 int j;
 if (seclen > plen - 3)
 seclen = plen - 3;
 for (j = 8; j + 4 <= 3 + seclen - 4; j += 4) {
 int prog = (p[j] << 8) | p[j + 1];
 int ppid = ((p[j + 2] & 0x1f) << 8) |
 p[j + 3];
 if (prog != 0)
 prod->pmt_pid = ppid;
 }
 }
 } else if (pid == prod->pmt_pid && pusi &&
 prod->pmt_pid > 0) {
 const uint8_t *p = pkt + poff;
 int plen = 188 - poff;
 int pointer = p[0];
 p += 1 + pointer;
 plen -= 1 + pointer;
 if (plen >= 12 && p[0] == 2) {
 int seclen = ((p[1] & 0x0f) << 8) | p[2];
 int prog_info = ((p[10] & 0x0f) << 8) | p[11];
 int j = 12 + prog_info;
 int end = 3 + seclen - 4;
 if (end > plen)
 end = plen;
 while (j + 5 <= end) {
 int type = p[j];
 int epid = ((p[j + 1] & 0x1f) << 8) |
 p[j + 2];
 int es_info = ((p[j + 3] & 0x0f) << 8) |
 p[j + 4];
 if (type == 0x1b) {
 prod->vpid = epid;
 } else if (type == 0x0f) {
 if (prod->apid < 0)
 prod->apid = epid;
 } else if ((type == 0x24 || type == 0x11 ||
 type == 0x81 || type == 0x87) &&
 !prod->logged_unsupported) {
 prod->logged_unsupported = 1;
 dlog ("unsupported TS stream type "
 "0x%02x pid=%d", type, epid);
 }
 j += 5 + es_info;
 }
 }
 } else if (pid == prod->vpid || pid == prod->apid) {
 int video = pid == prod->vpid;
 PesAcc *pes = video ? &prod->vpes : &prod->apes;
 const uint8_t *p = pkt + poff;
 int plen = 188 - poff;
 if (pusi) {
 flush_pes (prod, b, video);
 pes->have = 1;
 pes->pts_ns = -1;
 pes->dts_ns = -1;
 if (plen >= 14 && p[0] == 0 && p[1] == 0 &&
 p[2] == 1) {
 int hdr_len = p[8];
 int pts_dts = (p[7] >> 6) & 3;
 if (pts_dts >= 2 && plen >= 19) {
 pes->pts_ns = ts_pts_unwrap (prod,
 video, parse_pes_pts (p + 9));
 pes->dts_ns = pes->pts_ns;
 if (pts_dts == 3 && plen >= 24)
 pes->dts_ns = ts_pts_unwrap (prod,
 video, parse_pes_pts (p + 14));
 }
 if (9 + hdr_len < plen)
 buf_append (&pes->buf, p + 9 + hdr_len,
 plen - 9 - hdr_len);
 } else {
 buf_append (&pes->buf, p, plen);
 }
 } else if (pes->have) {
 buf_append (&pes->buf, p, plen);
 }
 if (pes->buf.len > 8 * 1024 * 1024) {
 dlog ("PES too large, dropped");
 pes->buf.len = 0;
 pes->have = 0;
 }
 }
 }
 flush_pes (prod, b, 1);
 flush_pes (prod, b, 0);
}

/* ---------- fMP4 demux ---------- */

static uint32_t
rd32 (const uint8_t * p)
{
 return ((uint32_t) p[0] << 24) | (p[1] << 16) |
 (p[2] << 8) | p[3];
}

static uint64_t
rd64 (const uint8_t * p)
{
 return ((uint64_t) rd32 (p) << 32) | rd32 (p + 4);
}

/* Iterate boxes in [off,end). cb returns 0 to stop. */
typedef int (*BoxCb) (void *ctx, const char *type,
 size_t box_off, size_t content_off, size_t box_end);
static void
walk_boxes (const uint8_t * data, size_t off, size_t end,
 BoxCb cb, void *ctx)
{
 while (off + 8 <= end) {
 uint64_t size = rd32 (data + off);
 char type[5];
 size_t hdr = 8;
 memcpy (type, data + off + 4, 4);
 type[4] = '\0';
 if (size == 1) {
 if (off + 16 > end)
 return;
 size = rd64 (data + off + 8);
 hdr = 16;
 } else if (size == 0) {
 size = end - off;
 }
 if (size < hdr || off + size > end)
 return;
 if (!cb (ctx, type, off, off + hdr, off + (size_t) size))
 return;
 off += (size_t) size;
 }
}

typedef struct {
 Prod *prod;
 const uint8_t *data;
 Track cur;
 int cur_valid;
} InitCtx;

static int
init_stsd_cb (void *vctx, const char *type, size_t box_off,
 size_t content, size_t box_end);

static int
init_avcc_esds_cb (void *vctx, const char *type, size_t box_off,
 size_t content, size_t box_end)
{
 InitCtx *ctx = vctx;
 const uint8_t *d = ctx->data;
 (void) box_off;
 if (strcmp (type, "avcC") == 0 && box_end - content >= 7) {
 const uint8_t *p = d + content;
 size_t pos = 6;
 int nsps, i;
 ctx->cur.nal_len = (p[4] & 3) + 1;
 nsps = p[5] & 0x1f;
 for (i = 0; i < nsps && pos + 2 <= box_end - content;
 i++) {
 int sl = (p[pos] << 8) | p[pos + 1];
 pos += 2;
 if (i == 0 && pos + sl <= box_end - content) {
 free (ctx->cur.sps);
 ctx->cur.sps = malloc (sl);
 memcpy (ctx->cur.sps, p + pos, sl);
 ctx->cur.sps_len = sl;
 }
 pos += sl;
 }
 if (pos < box_end - content) {
 int npps = p[pos++];
 for (i = 0; i < npps &&
 pos + 2 <= box_end - content; i++) {
 int sl = (p[pos] << 8) | p[pos + 1];
 pos += 2;
 if (i == 0 && pos + sl <= box_end - content) {
 free (ctx->cur.pps);
 ctx->cur.pps = malloc (sl);
 memcpy (ctx->cur.pps, p + pos, sl);
 ctx->cur.pps_len = sl;
 }
 pos += sl;
 }
 }
 } else if (strcmp (type, "esds") == 0 &&
 box_end - content >= 4) {
 /* descriptor walk to AudioSpecificConfig */
 size_t pos = content + 4;
 while (pos + 2 <= box_end) {
 int tag = d[pos++];
 size_t dlen = 0;
 int nb = 0;
 while (pos < box_end && nb < 4) {
 int byte = d[pos++];
 nb++;
 dlen = (dlen << 7) | (byte & 0x7f);
 if (!(byte & 0x80))
 break;
 }
 if (pos + dlen > box_end)
 break;
 if (tag == 0x03) {
 /* ES_Descriptor: descend */
 size_t inner = pos + 3;
 if (inner < pos + dlen &&
 (d[pos + 2] & 0x80))
 inner += 2;
 if (inner < pos + dlen &&
 (d[pos + 2] & 0x40)) {
 inner += 1 + d[inner];
 }
 if (inner < pos + dlen &&
 (d[pos + 2] & 0x20))
 inner += 2;
 pos = inner;
 continue;
 }
 if (tag == 0x04) {
 pos += 13; /* DecoderConfigDescriptor */
 continue;
 }
 if (tag == 0x05 && dlen >= 2) {
 const uint8_t *p = d + pos;
 int obj = p[0] >> 3;
 int rate_idx, chan, bitpos;
 if (obj == 31) {
 obj = 32 + ((p[0] & 7) << 3) + (p[1] >> 5);
 bitpos = 11;
 } else {
 bitpos = 5;
 }
 /* read 4-bit rate idx then 4-bit channels
 * starting at bitpos */
 {
 uint32_t bits = ((uint32_t) p[0] << 24) |
 (p[1] << 16) |
 ((dlen > 2 ? p[2] : 0) << 8) |
 (dlen > 3 ? p[3] : 0);
 rate_idx = (bits >> (32 - bitpos - 4)) & 0x0f;
 if (rate_idx == 15) {
 /* explicit rate: approximate */
 rate_idx = 4;
 chan = (bits >> (32 - bitpos - 4 - 24 - 4))
 & 0x0f;
 } else {
 chan = (bits >> (32 - bitpos - 8)) & 0x0f;
 }
 }
 ctx->cur.asc_obj = obj;
 ctx->cur.asc_rate_idx = rate_idx;
 ctx->cur.asc_chan = chan;
 break;
 }
 pos += dlen;
 }
 }
 return 1;
}

static int
init_stsd_cb (void *vctx, const char *type, size_t box_off,
 size_t content, size_t box_end)
{
 InitCtx *ctx = vctx;
 (void) box_off;
 if (strcmp (type, "avc1") == 0 || strcmp (type, "avc3") == 0) {
 ctx->cur.is_video = 1;
 if (content + 78 <= box_end)
 walk_boxes (ctx->data, content + 78, box_end,
 init_avcc_esds_cb, ctx);
 } else if (strcmp (type, "mp4a") == 0) {
 int version = 0;
 size_t child_off;
 ctx->cur.is_video = 0;
 if (content + 28 <= box_end) {
 version = (ctx->data[content + 8] << 8) |
 ctx->data[content + 9];
 child_off = content + 28;
 if (version == 1)
 child_off += 16;
 else if (version == 2)
 child_off += 36;
 if (child_off < box_end)
 walk_boxes (ctx->data, child_off, box_end,
 init_avcc_esds_cb, ctx);
 }
 }
 return 0; /* first entry only */
}

static int
init_mdia_cb (void *vctx, const char *type, size_t box_off,
 size_t content, size_t box_end)
{
 InitCtx *ctx = vctx;
 const uint8_t *d = ctx->data;
 (void) box_off;
 if (strcmp (type, "mdhd") == 0 && box_end - content >= 24) {
 int version = d[content];
 ctx->cur.timescale = rd32 (d + content +
 (version == 1 ? 20 : 12));
 } else if (strcmp (type, "hdlr") == 0 &&
 box_end - content >= 12) {
 if (memcmp (d + content + 8, "vide", 4) == 0)
 ctx->cur.is_video = 1;
 else if (memcmp (d + content + 8, "soun", 4) == 0)
 ctx->cur.is_video = 0;
 } else if (strcmp (type, "minf") == 0) {
 walk_boxes (d, content, box_end, init_mdia_cb, ctx);
 } else if (strcmp (type, "stbl") == 0) {
 walk_boxes (d, content, box_end, init_mdia_cb, ctx);
 } else if (strcmp (type, "stsd") == 0 &&
 box_end - content >= 8) {
 walk_boxes (d, content + 8, box_end, init_stsd_cb, ctx);
 }
 return 1;
}

static void
track_assign (Prod * prod, Track * t)
{
 Track *dst = t->is_video ? &prod->vtrack : &prod->atrack;
 int64_t keep_pto = dst->pto_ns;
 int64_t keep_next = dst->next_dts_units;
 int have_next = dst->have_next_dts;
 free (dst->sps);
 free (dst->pps);
 *dst = *t;
 dst->known = 1;
 dst->pto_ns = keep_pto;
 dst->next_dts_units = keep_next;
 dst->have_next_dts = have_next;
 memset (t, 0, sizeof (*t));
 dlog ("init track id=%d video=%d timescale=%u",
 dst->id, dst->is_video, dst->timescale);
}

static int
init_trak_cb (void *vctx, const char *type, size_t box_off,
 size_t content, size_t box_end)
{
 InitCtx *ctx = vctx;
 const uint8_t *d = ctx->data;
 (void) box_off;
 if (strcmp (type, "tkhd") == 0 && box_end - content >= 24) {
 int version = d[content];
 ctx->cur.id = rd32 (d + content + (version == 1 ? 20 : 12));
 } else if (strcmp (type, "mdia") == 0) {
 walk_boxes (d, content, box_end, init_mdia_cb, ctx);
 }
 return 1;
}

static int
init_moov_cb (void *vctx, const char *type, size_t box_off,
 size_t content, size_t box_end)
{
 InitCtx *ctx = vctx;
 const uint8_t *d = ctx->data;
 (void) box_off;
 if (strcmp (type, "trak") == 0) {
 memset (&ctx->cur, 0, sizeof (ctx->cur));
 ctx->cur.nal_len = 4;
 ctx->cur.asc_obj = 2;
 ctx->cur.asc_rate_idx = 4;
 ctx->cur.asc_chan = 2;
 walk_boxes (d, content, box_end, init_trak_cb, ctx);
 if (ctx->cur.timescale > 0)
 track_assign (ctx->prod, &ctx->cur);
 else {
 free (ctx->cur.sps);
 free (ctx->cur.pps);
 }
 } else if (strcmp (type, "mvex") == 0) {
 walk_boxes (d, content, box_end, init_moov_cb, ctx);
 } else if (strcmp (type, "trex") == 0 &&
 box_end - content >= 24) {
 int id = rd32 (d + content + 4);
 Track *t = NULL;
 if (ctx->prod->vtrack.known &&
 ctx->prod->vtrack.id == id)
 t = &ctx->prod->vtrack;
 else if (ctx->prod->atrack.known &&
 ctx->prod->atrack.id == id)
 t = &ctx->prod->atrack;
 if (t) {
 t->def_dur = rd32 (d + content + 12);
 t->def_size = rd32 (d + content + 16);
 t->def_flags = rd32 (d + content + 20);
 }
 }
 return 1;
}

static void
parse_init (Prod * prod, const uint8_t * data, size_t len)
{
 InitCtx ctx;
 memset (&ctx, 0, sizeof (ctx));
 ctx.prod = prod;
 ctx.data = data;
 /* find moov at top level */
 {
 size_t off = 0;
 while (off + 8 <= len) {
 uint64_t size = rd32 (data + off);
 size_t hdr = 8;
 if (size == 1) {
 if (off + 16 > len)
 return;
 size = rd64 (data + off + 8);
 hdr = 16;
 } else if (size == 0) {
 size = len - off;
 }
 if (size < hdr || off + size > len)
 return;
 if (memcmp (data + off + 4, "moov", 4) == 0)
 walk_boxes (data, off + hdr, off + size,
 init_moov_cb, &ctx);
 off += (size_t) size;
 }
 }
}

static int64_t
units_to_ns (int64_t units, uint32_t timescale)
{
 if (timescale == 0)
 timescale = 90000;
 return (units / timescale) * 1000000000LL +
 (units % timescale) * 1000000000LL / timescale;
}

static void
adts_wrap (Track * t, const uint8_t * data, size_t len, Buf * out)
{
 int profile = t->asc_obj - 1;
 int flen = (int) len + 7;
 uint8_t h[7];
 if (profile < 0 || profile > 3)
 profile = 1; /* LC (also for SBR/PS) */
 h[0] = 0xff;
 h[1] = 0xf1;
 h[2] = (profile << 6) | (t->asc_rate_idx << 2) |
 (t->asc_chan >> 2);
 h[3] = ((t->asc_chan & 3) << 6) | (flen >> 11);
 h[4] = (flen >> 3) & 0xff;
 h[5] = ((flen & 7) << 5) | 0x1f;
 h[6] = 0xfc;
 buf_append (out, h, 7);
 buf_append (out, data, len);
}

typedef struct {
 Prod *prod;
 Batch *batch;
 const uint8_t *data;
 size_t len;
 int hint; /* 0 video, 1 audio, 2 muxed */
 size_t moof_off;
 size_t moof_end;
 size_t cursor;
 int cursor_valid;
 /* per-traf state */
 Track *track;
 int64_t decode_units;
 int have_decode;
 uint32_t tfhd_def_dur;
 uint32_t tfhd_def_size;
 uint32_t tfhd_def_flags;
 int64_t base_data_offset;
 int have_base_offset;
} MoofCtx;

static void
emit_sample (MoofCtx * ctx, Track * t, const uint8_t * data,
 size_t len, int64_t pts_ns, int64_t dts_ns, int64_t dur_ns,
 uint32_t flags)
{
 if (t->is_video) {
 Buf out = { 0 };
 /* Strict keyframe : only an IDR NAL counts.
 * The trun flags word is absent (0) in some
 * segments, which made every frame look like a key
 * frame; a pacer skip could then resume on a
 * non-IDR frame and break the reference chain. */
 int key = 0;
 (void) flags;
 size_t pos = 0;
 int has_sps = 0;
 if (len >= 4 && data[0] == 0 && data[1] == 0 &&
 (data[2] == 1 || (data[2] == 0 && data[3] == 1))) {
 buf_append (&out, data, len);
 /* scan for SPS/IDR */
 {
 size_t i;
 for (i = 0; i + 4 < len; i++) {
 if (data[i] == 0 && data[i + 1] == 0 &&
 data[i + 2] == 1) {
 int nal = data[i + 3] & 0x1f;
 if (nal == 7)
 has_sps = 1;
 if (nal == 5)
 key = 1;
 }
 }
 }
 } else {
 int nl = t->nal_len ? t->nal_len : 4;
 while (pos + nl <= len) {
 uint32_t nlen = 0;
 int i;
 for (i = 0; i < nl; i++)
 nlen = (nlen << 8) | data[pos + i];
 pos += nl;
 if (nlen == 0 || pos + nlen > len)
 break;
 if ((data[pos] & 0x1f) == 7)
 has_sps = 1;
 if ((data[pos] & 0x1f) == 5)
 key = 1;
 buf_append (&out, "\x00\x00\x00\x01", 4);
 buf_append (&out, data + pos, nlen);
 pos += nlen;
 }
 }
 if (key && !has_sps && t->sps && t->pps) {
 Buf with = { 0 };
 buf_append (&with, "\x00\x00\x00\x01", 4);
 buf_append (&with, t->sps, t->sps_len);
 buf_append (&with, "\x00\x00\x00\x01", 4);
 buf_append (&with, t->pps, t->pps_len);
 buf_append (&with, out.p, out.len);
 free (out.p);
 out = with;
 }
 if (out.len > 0)
 batch_add (ctx->batch, 1, pts_ns, dts_ns, dur_ns,
 out.p, out.len, key);
 free (out.p);
 } else {
 Buf out = { 0 };
 if (len >= 2 && data[0] == 0xff &&
 (data[1] & 0xf6) == 0xf0) {
 buf_append (&out, data, len);
 } else {
 adts_wrap (t, data, len, &out);
 }
 batch_add (ctx->batch, 0, pts_ns, dts_ns, dur_ns,
 out.p, out.len, 1);
 free (out.p);
 }
}

static int
moof_traf_cb (void *vctx, const char *type, size_t box_off,
 size_t content, size_t box_end)
{
 MoofCtx *ctx = vctx;
 const uint8_t *d = ctx->data;
 (void) box_off;
 if (strcmp (type, "tfhd") == 0 && box_end - content >= 8) {
 uint32_t flags = rd32 (d + content) & 0xffffff;
 int track_id = rd32 (d + content + 4);
 size_t pos = content + 8;
 ctx->tfhd_def_dur = 0;
 ctx->tfhd_def_size = 0;
 ctx->tfhd_def_flags = 0;
 ctx->have_base_offset = 0;
 if (flags & 0x000001) {
 ctx->base_data_offset = rd64 (d + pos);
 ctx->have_base_offset = 1;
 pos += 8;
 }
 if (flags & 0x000002)
 pos += 4;
 if (flags & 0x000008) {
 ctx->tfhd_def_dur = rd32 (d + pos);
 pos += 4;
 }
 if (flags & 0x000010) {
 ctx->tfhd_def_size = rd32 (d + pos);
 pos += 4;
 }
 if (flags & 0x000020) {
 ctx->tfhd_def_flags = rd32 (d + pos);
 pos += 4;
 }
 if (ctx->hint == 0)
 ctx->track = &ctx->prod->vtrack;
 else if (ctx->hint == 1)
 ctx->track = &ctx->prod->atrack;
 else if (ctx->prod->vtrack.known &&
 ctx->prod->vtrack.id == track_id)
 ctx->track = &ctx->prod->vtrack;
 else if (ctx->prod->atrack.known &&
 ctx->prod->atrack.id == track_id)
 ctx->track = &ctx->prod->atrack;
 else
 ctx->track = NULL;
 ctx->have_decode = 0;
 } else if (strcmp (type, "tfdt") == 0 &&
 box_end - content >= 8) {
 int version = d[content];
 if (version == 1 && box_end - content >= 12)
 ctx->decode_units = rd64 (d + content + 4);
 else
 ctx->decode_units = rd32 (d + content + 4);
 ctx->have_decode = 1;
 } else if (strcmp (type, "trun") == 0 &&
 box_end - content >= 8 && ctx->track &&
 ctx->track->known) {
 Track *t = ctx->track;
 int version = d[content];
 uint32_t flags = rd32 (d + content) & 0xffffff;
 uint32_t count = rd32 (d + content + 4);
 size_t pos = content + 8;
 int64_t data_off = -1;
 uint32_t first_flags = 0;
 int have_first_flags = 0;
 uint32_t i;
 int64_t decode;
 size_t sample_pos;
 if (flags & 0x000001) {
 data_off = (int32_t) rd32 (d + pos);
 pos += 4;
 }
 if (flags & 0x000004) {
 first_flags = rd32 (d + pos);
 have_first_flags = 1;
 pos += 4;
 }
 if (!ctx->have_decode) {
 ctx->decode_units = t->have_next_dts ?
 t->next_dts_units : 0;
 ctx->have_decode = 1;
 }
 decode = ctx->decode_units;
 if (data_off >= 0) {
 sample_pos = ctx->moof_off + (size_t) data_off;
 } else if (ctx->have_base_offset) {
 sample_pos = ctx->cursor_valid ? ctx->cursor :
 (size_t) ctx->base_data_offset;
 } else if (ctx->cursor_valid) {
 sample_pos = ctx->cursor;
 } else {
 /* default-base-is-moof: samples follow moof,
 * normally inside the next mdat */
 sample_pos = ctx->moof_end;
 if (sample_pos + 8 <= ctx->len &&
 memcmp (d + sample_pos + 4, "mdat", 4) == 0) {
 uint64_t msize = rd32 (d + sample_pos);
 sample_pos += (msize == 1) ? 16 : 8;
 }
 }
 for (i = 0; i < count; i++) {
 uint32_t dur = ctx->tfhd_def_dur ? ctx->tfhd_def_dur :
 t->def_dur;
 uint32_t size = ctx->tfhd_def_size ?
 ctx->tfhd_def_size : t->def_size;
 uint32_t sflags = ctx->tfhd_def_flags ?
 ctx->tfhd_def_flags : t->def_flags;
 int64_t cto = 0;
 if (i == 0 && have_first_flags)
 sflags = first_flags;
 if (flags & 0x000100) {
 dur = rd32 (d + pos);
 pos += 4;
 }
 if (flags & 0x000200) {
 size = rd32 (d + pos);
 pos += 4;
 }
 if (flags & 0x000400) {
 sflags = rd32 (d + pos);
 pos += 4;
 }
 if (flags & 0x000800) {
 cto = version == 1 ?
 (int64_t) (int32_t) rd32 (d + pos) :
 (int64_t) rd32 (d + pos);
 pos += 4;
 }
 if (size > 0 && sample_pos + size <= ctx->len) {
 int64_t dts_ns = units_to_ns (decode,
 t->timescale) - t->pto_ns;
 int64_t pts_ns = units_to_ns (decode + cto,
 t->timescale) - t->pto_ns;
 int64_t dur_ns = units_to_ns (dur,
 t->timescale);
 emit_sample (ctx, t, d + sample_pos, size,
 pts_ns, dts_ns, dur_ns, sflags);
 }
 sample_pos += size;
 decode += dur;
 }
 ctx->cursor = sample_pos;
 ctx->cursor_valid = 1;
 ctx->decode_units = decode;
 t->next_dts_units = decode;
 t->have_next_dts = 1;
 }
 return 1;
}

static int
moof_cb (void *vctx, const char *type, size_t box_off,
 size_t content, size_t box_end)
{
 MoofCtx *ctx = vctx;
 (void) box_off;
 if (strcmp (type, "traf") == 0) {
 ctx->track = NULL;
 walk_boxes (ctx->data, content, box_end, moof_traf_cb,
 ctx);
 }
 return 1;
}

/* hint: 0 video segment, 1 audio segment, 2 muxed */
static void
demux_fmp4 (Prod * prod, Batch * b, const uint8_t * data,
 size_t len, int hint)
{
 size_t off = 0;
 while (off + 8 <= len) {
 uint64_t size = rd32 (data + off);
 size_t hdr = 8;
 if (size == 1) {
 if (off + 16 > len)
 return;
 size = rd64 (data + off + 8);
 hdr = 16;
 } else if (size == 0) {
 size = len - off;
 }
 if (size < hdr || off + size > len)
 return;
 if (memcmp (data + off + 4, "moov", 4) == 0) {
 parse_init (prod, data + off, (size_t) size);
 } else if (memcmp (data + off + 4, "moof", 4) == 0) {
 MoofCtx ctx;
 memset (&ctx, 0, sizeof (ctx));
 ctx.prod = prod;
 ctx.batch = b;
 ctx.data = data;
 ctx.len = len;
 ctx.hint = hint;
 ctx.moof_off = off;
 ctx.moof_end = off + (size_t) size;
 walk_boxes (data, off + hdr, off + size, moof_cb,
 &ctx);
 }
 off += (size_t) size;
 }
}

static int
is_fmp4 (const uint8_t * data, size_t len)
{
 if (len < 8)
 return 0;
 return memcmp (data + 4, "ftyp", 4) == 0 ||
 memcmp (data + 4, "styp", 4) == 0 ||
 memcmp (data + 4, "moof", 4) == 0 ||
 memcmp (data + 4, "sidx", 4) == 0;
}

/* ---------- playlist / MPD attribute helpers ---------- */

/* Copy attribute NAME=value (quoted or bare) from a tag line.
 * The name must be preceded by start, space, comma or '<'
 * so BANDWIDTH does not match AVERAGE-BANDWIDTH. */
static int
get_attr (const char *line, const char *name, char *out,
 size_t cap)
{
 size_t nlen = strlen (name);
 const char *p = line;
 out[0] = '\0';
 while ((p = strstr (p, name)) != NULL) {
 char before = p == line ? ' ' : p[-1];
 if ((before == ' ' || before == ',' || before == '<' ||
 before == ':' || before == '\t') &&
 p[nlen] == '=') {
 const char *v = p + nlen + 1;
 size_t n;
 if (*v == '"') {
 v++;
 n = strcspn (v, "\"");
 } else {
 n = strcspn (v, ",> \t\r\n");
 }
 if (n >= cap)
 n = cap - 1;
 memcpy (out, v, n);
 out[n] = '\0';
 return 1;
 }
 p += nlen;
 }
 return 0;
}

/* ---------- HLS ---------- */

typedef struct {
 char *uri; /* resolved */
 double dur;
 long seq;
 long long br_off;
 long br_len;
 char *map_uri;
 long long map_off;
 long map_len;
 char *key_uri;
 uint8_t key_iv[16];
 int has_iv;
 int encrypted;
 int sample_aes;
} HlsSeg;

typedef struct {
 HlsSeg *segs;
 int n;
 int cap;
 int endlist;
 long media_seq;
 double target_dur;
} HlsPlaylist;

static void
hls_playlist_free (HlsPlaylist * pl)
{
 int i;
 for (i = 0; i < pl->n; i++) {
 free (pl->segs[i].uri);
 free (pl->segs[i].map_uri);
 free (pl->segs[i].key_uri);
 }
 free (pl->segs);
 memset (pl, 0, sizeof (*pl));
}

static void
parse_byterange (const char *s, long long *off, long *len,
 long long prev_end)
{
 char *at;
 *len = strtol (s, NULL, 10);
 at = strchr (s, '@');
 if (at)
 *off = strtoll (at + 1, NULL, 10);
 else
 *off = prev_end;
}

static void
parse_media_playlist (const char *text, const char *base_url,
 HlsPlaylist * pl)
{
 char *copy = xstrdup (text);
 char *save = NULL, *line;
 double cur_dur = 0;
 long long cur_br_off = 0;
 long cur_br_len = 0;
 char *cur_map = NULL;
 long long cur_map_off = 0;
 long cur_map_len = 0;
 char *cur_key = NULL;
 uint8_t cur_iv[16];
 int cur_has_iv = 0, cur_enc = 0, cur_sample_aes = 0;
 long long prev_br_end = 0;
 memset (pl, 0, sizeof (*pl));
 pl->target_dur = 6;
 memset (cur_iv, 0, sizeof (cur_iv));
 for (line = strtok_r (copy, "\n", &save); line;
 line = strtok_r (NULL, "\n", &save)) {
 size_t ll = strlen (line);
 while (ll > 0 && (line[ll - 1] == '\r' ||
 line[ll - 1] == ' ' || line[ll - 1] == '\t'))
 line[--ll] = '\0';
 if (ll == 0)
 continue;
 if (strncmp (line, "#EXT-X-TARGETDURATION:", 22) == 0) {
 pl->target_dur = strtod (line + 22, NULL);
 } else if (strncmp (line, "#EXT-X-MEDIA-SEQUENCE:",
 22) == 0) {
 pl->media_seq = strtol (line + 22, NULL, 10);
 } else if (strcmp (line, "#EXT-X-ENDLIST") == 0) {
 pl->endlist = 1;
 } else if (strncmp (line, "#EXTINF:", 8) == 0) {
 cur_dur = strtod (line + 8, NULL);
 } else if (strncmp (line, "#EXT-X-BYTERANGE:", 17) == 0) {
 parse_byterange (line + 17, &cur_br_off, &cur_br_len,
 prev_br_end);
 } else if (strncmp (line, "#EXT-X-MAP:", 11) == 0) {
 char uri[4096], br[128];
 char resolved[8192];
 free (cur_map);
 cur_map = NULL;
 cur_map_len = 0;
 cur_map_off = 0;
 if (get_attr (line, "URI", uri, sizeof (uri))) {
 resolve_url (base_url, uri, resolved);
 cur_map = xstrdup (resolved);
 }
 if (get_attr (line, "BYTERANGE", br, sizeof (br)))
 parse_byterange (br, &cur_map_off,
 &cur_map_len, 0);
 } else if (strncmp (line, "#EXT-X-KEY:", 11) == 0) {
 char method[64], uri[4096], iv[128];
 free (cur_key);
 cur_key = NULL;
 cur_enc = 0;
 cur_sample_aes = 0;
 cur_has_iv = 0;
 get_attr (line, "METHOD", method, sizeof (method));
 if (strcmp (method, "AES-128") == 0) {
 char resolved[8192];
 cur_enc = 1;
 if (get_attr (line, "URI", uri, sizeof (uri))) {
 resolve_url (base_url, uri, resolved);
 cur_key = xstrdup (resolved);
 }
 if (get_attr (line, "IV", iv, sizeof (iv))) {
 const char *p = iv;
 int i;
 if (p[0] == '0' && (p[1] == 'x' ||
 p[1] == 'X'))
 p += 2;
 memset (cur_iv, 0, 16);
 for (i = 0; i < 16 && p[2 * i] &&
 p[2 * i + 1]; i++)
 cur_iv[i] = hexval (p[2 * i]) * 16 +
 hexval (p[2 * i + 1]);
 cur_has_iv = 1;
 }
 } else if (strcmp (method, "NONE") != 0 &&
 method[0]) {
 cur_sample_aes = 1;
 }
 } else if (line[0] != '#') {
 HlsSeg *seg;
 char resolved[8192];
 if (pl->n == pl->cap) {
 pl->cap = pl->cap ? pl->cap * 2 : 32;
 pl->segs = realloc (pl->segs,
 pl->cap * sizeof (HlsSeg));
 }
 seg = &pl->segs[pl->n];
 memset (seg, 0, sizeof (*seg));
 resolve_url (base_url, line, resolved);
 seg->uri = xstrdup (resolved);
 seg->dur = cur_dur;
 seg->seq = pl->media_seq + pl->n;
 seg->br_off = cur_br_off;
 seg->br_len = cur_br_len;
 seg->map_uri = cur_map ? xstrdup (cur_map) : NULL;
 seg->map_off = cur_map_off;
 seg->map_len = cur_map_len;
 seg->key_uri = cur_key ? xstrdup (cur_key) : NULL;
 memcpy (seg->key_iv, cur_iv, 16);
 seg->has_iv = cur_has_iv;
 seg->encrypted = cur_enc;
 seg->sample_aes = cur_sample_aes;
 pl->n++;
 if (cur_br_len > 0)
 prev_br_end = cur_br_off + cur_br_len;
 cur_dur = 0;
 cur_br_len = 0;
 cur_br_off = 0;
 }
 }
 free (cur_map);
 free (cur_key);
 free (copy);
}

typedef struct {
 char uri[8192];
 long bandwidth;
 char codecs[256];
 char audio_group[128];
 int width;
 int height;
} HlsVariant;

typedef struct {
 char group[128];
 char uri[8192];
 int is_default;
} HlsRendition;

/* Fetch and (for a master) resolve to media playlist URLs.
 * Returns 0 on success. audio_url empty when muxed/none. */
static int
hls_resolve (QpAbrSrc * self, const char *url, char *video_url,
 char *audio_url)
{
 uint8_t *body = NULL;
 size_t len = 0;
 char final_url[8192];
 char *text;
 audio_url[0] = '\0';
 if (http_get (self, url, 0, 0, &body, &len, NULL,
 final_url) < 0)
 return -1;
 text = malloc (len + 1);
 memcpy (text, body, len);
 text[len] = '\0';
 free (body);
 if (!strstr (text, "#EXT-X-STREAM-INF")) {
 strncpy (video_url, final_url, 8191);
 video_url[8191] = '\0';
 free (text);
 return 0;
 }
 {
 HlsVariant *vars = NULL;
 int nvars = 0, capvars = 0;
 HlsRendition *rends = NULL;
 int nrends = 0, caprends = 0;
 char *copy = xstrdup (text);
 char *save = NULL, *line;
 HlsVariant pending;
 int have_pending = 0;
 int best = -1, i;
 memset (&pending, 0, sizeof (pending));
 for (line = strtok_r (copy, "\n", &save); line;
 line = strtok_r (NULL, "\n", &save)) {
 size_t ll = strlen (line);
 while (ll > 0 && (line[ll - 1] == '\r' ||
 line[ll - 1] == ' ' || line[ll - 1] == '\t'))
 line[--ll] = '\0';
 if (strncmp (line, "#EXT-X-MEDIA:", 13) == 0) {
 char type[64], group[128], uri[4096], def[16];
 get_attr (line, "TYPE", type, sizeof (type));
 if (strcmp (type, "AUDIO") == 0 &&
 get_attr (line, "GROUP-ID", group,
 sizeof (group)) &&
 get_attr (line, "URI", uri, sizeof (uri))) {
 HlsRendition *r;
 if (nrends == caprends) {
 caprends = caprends ? caprends * 2 : 8;
 rends = realloc (rends,
 caprends * sizeof (HlsRendition));
 }
 r = &rends[nrends++];
 strncpy (r->group, group,
 sizeof (r->group) - 1);
 resolve_url (final_url, uri, r->uri);
 r->is_default =
 get_attr (line, "DEFAULT", def,
 sizeof (def)) &&
 strcmp (def, "YES") == 0;
 }
 } else if (strncmp (line, "#EXT-X-STREAM-INF:",
 18) == 0) {
 char bw[64], res[64];
 memset (&pending, 0, sizeof (pending));
 if (get_attr (line, "BANDWIDTH", bw,
 sizeof (bw)))
 pending.bandwidth = strtol (bw, NULL, 10);
 get_attr (line, "CODECS", pending.codecs,
 sizeof (pending.codecs));
 get_attr (line, "AUDIO", pending.audio_group,
 sizeof (pending.audio_group));
 if (get_attr (line, "RESOLUTION", res,
 sizeof (res)))
 sscanf (res, "%dx%d", &pending.width,
 &pending.height);
 have_pending = 1;
 } else if (line[0] != '#' && ll > 0 &&
 have_pending) {
 if (nvars == capvars) {
 capvars = capvars ? capvars * 2 : 8;
 vars = realloc (vars,
 capvars * sizeof (HlsVariant));
 }
 pending.uri[0] = '\0';
 resolve_url (final_url, line, pending.uri);
 vars[nvars++] = pending;
 have_pending = 0;
 }
 }
 free (copy);
 /* choose: H.264 only (codecs absent is allowed),
 * prefer variants without AC-3-only audio, highest
 * bandwidth at/under max-bitrate else lowest */
 for (i = 0; i < nvars; i++) {
 HlsVariant *v = &vars[i];
 int has_avc = strstr (v->codecs, "avc1") != NULL ||
 strstr (v->codecs, "avc3") != NULL;
 int has_video_codec = has_avc ||
 strstr (v->codecs, "hev1") ||
 strstr (v->codecs, "hvc1") ||
 strstr (v->codecs, "vp09") ||
 strstr (v->codecs, "av01");
 if (has_video_codec && !has_avc)
 continue;
 if (!has_video_codec && v->width == 0 &&
 v->codecs[0])
 continue; /* audio-only variant */
 if (best < 0) {
 best = i;
 continue;
 }
 {
 HlsVariant *b = &vars[best];
 int v_ac3 = (strstr (v->codecs, "ac-3") ||
 strstr (v->codecs, "ec-3")) &&
 !strstr (v->codecs, "mp4a");
 int b_ac3 = (strstr (b->codecs, "ac-3") ||
 strstr (b->codecs, "ec-3")) &&
 !strstr (b->codecs, "mp4a");
 long cap = self->max_bitrate;
 if (v_ac3 != b_ac3) {
 if (!v_ac3)
 best = i;
 continue;
 }
 if (cap > 0) {
 int v_under = v->bandwidth <= cap;
 int b_under = b->bandwidth <= cap;
 if (v_under && b_under) {
 if (v->bandwidth > b->bandwidth)
 best = i;
 } else if (v_under) {
 best = i;
 } else if (!b_under &&
 v->bandwidth < b->bandwidth) {
 best = i;
 }
 } else if (v->bandwidth < b->bandwidth) {
 best = i;
 }
 }
 }
 if (best < 0) {
 dlog ("hls: no H.264 variant");
 free (vars);
 free (rends);
 free (text);
 return -1;
 }
 dlog ("hls variant bw=%ld %dx%d codecs=%s",
 vars[best].bandwidth, vars[best].width,
 vars[best].height, vars[best].codecs);
 strncpy (video_url, vars[best].uri, 8191);
 video_url[8191] = '\0';
 if (vars[best].audio_group[0]) {
 int chosen = -1;
 for (i = 0; i < nrends; i++) {
 if (strcmp (rends[i].group,
 vars[best].audio_group) == 0) {
 if (chosen < 0 || rends[i].is_default)
 chosen = i;
 }
 }
 if (chosen >= 0) {
 strncpy (audio_url, rends[chosen].uri, 8191);
 audio_url[8191] = '\0';
 dlog ("hls separate audio rendition");
 }
 }
 free (vars);
 free (rends);
 }
 free (text);
 return 0;
}

typedef struct {
 char *key_uri;
 uint8_t key[16];
 char *map_uri_v;
 char *map_uri_a;
} HlsState;

static int
hls_fetch_segment (QpAbrSrc * self, Prod * prod,
 HlsState * st, HlsSeg * seg, Batch * batch, int hint,
 int live)
{
 uint8_t *body = NULL;
 size_t len = 0;
 if (seg->sample_aes) {
 dlog ("hls SAMPLE-AES not supported");
 return -1;
 }
 if (seg->map_uri) {
 char **cache = hint == 1 ? &st->map_uri_a :
 &st->map_uri_v;
 if (!*cache || strcmp (*cache, seg->map_uri) != 0) {
 uint8_t *init = NULL;
 size_t ilen = 0;
 if (http_get_retry (self, seg->map_uri,
 seg->map_off, seg->map_len, &init, &ilen,
 live ? 5 : 2) < 0) {
 dlog ("hls init fetch failed");
 return -1;
 }
 parse_init (prod, init, ilen);
 free (init);
 free (*cache);
 *cache = xstrdup (seg->map_uri);
 }
 }
 if (http_get_retry (self, seg->uri, seg->br_off,
 seg->br_len, &body, &len, live ? 8 : 2) < 0) {
 dlog ("hls segment fetch failed seq=%ld", seg->seq);
 return -1;
 }
 if (seg->encrypted && seg->key_uri) {
 if (!st->key_uri ||
 strcmp (st->key_uri, seg->key_uri) != 0) {
 uint8_t *key = NULL;
 size_t klen = 0;
 if (http_get_retry (self, seg->key_uri, 0, 0,
 &key, &klen, 2) < 0 || klen < 16) {
 dlog ("hls key fetch failed");
 free (key);
 free (body);
 return -1;
 }
 memcpy (st->key, key, 16);
 free (key);
 free (st->key_uri);
 st->key_uri = xstrdup (seg->key_uri);
 }
 {
 uint8_t iv[16];
 EVP_CIPHER_CTX *ctx;
 int out_len = 0;
 uint8_t *plain = malloc (len + 16);
 if (seg->has_iv) {
 memcpy (iv, seg->key_iv, 16);
 } else {
 int i;
 memset (iv, 0, 16);
 for (i = 0; i < 8; i++)
 iv[15 - i] =
 (seg->seq >> (8 * i)) & 0xff;
 }
 ctx = EVP_CIPHER_CTX_new ();
 EVP_DecryptInit_ex (ctx, EVP_aes_128_cbc (), NULL,
 st->key, iv);
 EVP_CIPHER_CTX_set_padding (ctx, 1);
 if (EVP_DecryptUpdate (ctx, plain, &out_len, body,
 (int) len) != 1) {
 EVP_CIPHER_CTX_free (ctx);
 free (plain);
 free (body);
 dlog ("hls decrypt failed");
 return -1;
 }
 {
 int tail = 0;
 EVP_DecryptFinal_ex (ctx, plain + out_len,
 &tail);
 out_len += tail;
 }
 EVP_CIPHER_CTX_free (ctx);
 free (body);
 body = plain;
 len = out_len;
 }
 }
 if (is_fmp4 (body, len) || seg->map_uri)
 demux_fmp4 (prod, batch, body, len,
 hint == 1 ? 1 : (prod->atrack.known &&
 prod->vtrack.known &&
 prod->vtrack.id != prod->atrack.id ? 2 : 0));
 else
 demux_ts (prod, batch, body, len);
 free (body);
 return 0;
}

static HlsSeg *
playlist_find_seq (HlsPlaylist * pl, long seq)
{
 int i;
 for (i = 0; i < pl->n; i++)
 if (pl->segs[i].seq == seq)
 return &pl->segs[i];
 return NULL;
}

static int
fetch_playlist (QpAbrSrc * self, const char *url,
 HlsPlaylist * pl)
{
 uint8_t *body = NULL;
 size_t len = 0;
 char final_url[8192];
 char *text;
 if (http_get (self, url, 0, 0, &body, &len, NULL,
 final_url) < 0)
 return -1;
 text = malloc (len + 1);
 memcpy (text, body, len);
 text[len] = '\0';
 free (body);
 parse_media_playlist (text, final_url, pl);
 free (text);
 return 0;
}

static void
hls_producer (QpAbrSrc * self, Prod * prod)
{
 char video_url[8192], audio_url[8192];
 HlsState st;
 long next_seq = -1;
 long audio_delta = 0;
 int have_audio_delta = 0;
 int separate_audio = 0;
 int audio_muxed_detected = 0;
 int started = 0;
 memset (&st, 0, sizeof (st));
 if (hls_resolve (self, self->location, video_url,
 audio_url) < 0) {
 Batch *b = batch_new ();
 b->eos = 1;
 b->error = 1;
 queue_push (self, b);
 return;
 }
 separate_audio = audio_url[0] != '\0';
 while (!self->stop) {
 HlsPlaylist vpl, apl;
 int live, progressed = 0;
 memset (&apl, 0, sizeof (apl));
 if (fetch_playlist (self, video_url, &vpl) < 0) {
 dlog ("hls playlist fetch failed");
 if (!started)
 break;
 sleep_stop (self, 2000);
 continue;
 }
 live = !vpl.endlist;
 if (separate_audio && !audio_muxed_detected) {
 if (fetch_playlist (self, audio_url, &apl) < 0)
 memset (&apl, 0, sizeof (apl));
 }
 if (vpl.n == 0) {
 hls_playlist_free (&vpl);
 hls_playlist_free (&apl);
 if (!live)
 break;
 sleep_stop (self, 1000);
 continue;
 }
 if (!started) {
 long first = vpl.segs[0].seq;
 long last = vpl.segs[vpl.n - 1].seq;
 next_seq = live ? (last - 2 > first ? last - 2 :
 first) : first;
 if (apl.n > 0) {
 audio_delta = apl.segs[0].seq - first;
 have_audio_delta = 1;
 }
 started = 1;
 dlog ("hls start seq=%ld live=%d segs=%d",
 next_seq, live, vpl.n);
 }
 if (next_seq < vpl.segs[0].seq) {
 /* fell behind the window: jump near the edge */
 long last = vpl.segs[vpl.n - 1].seq;
 next_seq = last - 2 > vpl.segs[0].seq ?
 last - 2 : vpl.segs[0].seq;
 dlog ("hls window jump to seq=%ld", next_seq);
 }
 while (!self->stop) {
 HlsSeg *vseg = playlist_find_seq (&vpl, next_seq);
 Batch *batch;
 int before_audio, i, rc;
 if (!vseg)
 break;
 batch = batch_new ();
 rc = hls_fetch_segment (self, prod, &st, vseg,
 batch, 0, live);
 if (rc < 0) {
 batch_free (batch);
 if (!live) {
 hls_playlist_free (&vpl);
 hls_playlist_free (&apl);
 goto done;
 }
 next_seq++;
 progressed = 1;
 continue;
 }
 before_audio = 0;
 for (i = 0; i < batch->n; i++)
 if (!batch->aus[i].video)
 before_audio++;
 if (separate_audio && !audio_muxed_detected) {
 if (before_audio > 0) {
 audio_muxed_detected = 1;
 dlog ("hls audio is muxed after all, "
 "ignoring rendition");
 } else if (apl.n > 0) {
 long aseq = next_seq +
 (have_audio_delta ? audio_delta : 0);
 HlsSeg *aseg =
 playlist_find_seq (&apl, aseq);
 if (!aseg && apl.n > 0) {
 /* clamp to nearest available */
 if (aseq < apl.segs[0].seq)
 aseg = &apl.segs[0];
 else if (aseq >
 apl.segs[apl.n - 1].seq)
 aseg = NULL;
 }
 if (aseg)
 hls_fetch_segment (self, prod, &st,
 aseg, batch, 1, live);
 }
 }
 batch_normalize (prod, batch);
 queue_push (self, batch);
 next_seq++;
 progressed = 1;
 }
 {
 int endlist = vpl.endlist;
 double target = vpl.target_dur;
 long last = vpl.n ? vpl.segs[vpl.n - 1].seq : -1;
 hls_playlist_free (&vpl);
 hls_playlist_free (&apl);
 if (endlist && next_seq > last)
 break;
 if (!progressed || next_seq > last) {
 int wait_ms = (int) (target * 500);
 if (wait_ms < 500)
 wait_ms = 500;
 if (wait_ms > 5000)
 wait_ms = 5000;
 sleep_stop (self, wait_ms);
 }
 }
 }
done:
 {
 Batch *b = batch_new ();
 b->eos = 1;
 if (!started)
 b->error = 1;
 queue_push (self, b);
 }
 free (st.key_uri);
 free (st.map_uri_v);
 free (st.map_uri_a);
}

/* ---------- DASH ---------- */

typedef struct {
 int64_t t;
 int64_t d;
 long r;
 int has_t;
} TlEntry;

typedef struct {
 int is_video; /* 1 video, 0 audio, -1 other */
 char base[8192];
 char init_tmpl[4096];
 char media_tmpl[4096];
 long timescale;
 long duration;
 long start_number;
 long pto;
 TlEntry *tl;
 int tl_n;
 char **list_urls;
 int list_n;
 char list_init[8192];
 char rep_id[256];
 long bandwidth;
 char codecs[256];
 int width;
 int height;
} DashCand;

typedef struct {
 int dynamic;
 double duration_s;
 double period_start_s;
 double period_dur_s;
 double ast_epoch;
 double min_update_s;
 DashCand *cands;
 int n_cands;
} DashMpd;

static double
parse_iso_duration (const char *s)
{
 double total = 0;
 int in_time = 0;
 const char *p = s;
 if (!s || !*s)
 return -1;
 if (*p == 'P')
 p++;
 while (*p) {
 char *end;
 double v;
 if (*p == 'T') {
 in_time = 1;
 p++;
 continue;
 }
 v = strtod (p, &end);
 if (end == p)
 break;
 p = end;
 switch (*p) {
 case 'Y': total += v * 365 * 86400; break;
 case 'M':
 total += in_time ? v * 60 : v * 30 * 86400;
 break;
 case 'W': total += v * 7 * 86400; break;
 case 'D': total += v * 86400; break;
 case 'H': total += v * 3600; break;
 case 'S': total += v; break;
 default: break;
 }
 if (*p)
 p++;
 }
 return total;
}

static int64_t
days_from_civil (int y, int m, int d)
{
 y -= m <= 2;
 {
 int era = (y >= 0 ? y : y - 399) / 400;
 unsigned yoe = y - era * 400;
 unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 +
 d - 1;
 unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
 return (int64_t) era * 146097 + doe - 719468;
 }
}

static double
parse_iso_datetime (const char *s)
{
 int y, mo, d, h = 0, mi = 0;
 double sec = 0;
 const char *p;
 if (!s || sscanf (s, "%d-%d-%dT%d:%d:%lf", &y, &mo, &d,
 &h, &mi, &sec) < 3)
 return 0;
 p = strchr (s, 'T');
 {
 int64_t days = days_from_civil (y, mo, d);
 double epoch = days * 86400.0 + h * 3600 + mi * 60 + sec;
 if (p) {
 const char *tz = p;
 while (*tz && *tz != 'Z' && *tz != '+' &&
 *tz != '-')
 tz++;
 if (*tz == '+' || *tz == '-') {
 int th = 0, tm = 0;
 sscanf (tz + 1, "%d:%d", &th, &tm);
 epoch -= (*tz == '+' ? 1 : -1) *
 (th * 3600 + tm * 60);
 }
 }
 return epoch;
 }
}

/* Extract text of first <BaseURL>...</BaseURL> in [s,end). */
static int
extract_base_url (const char *s, const char *end, char *out,
 size_t cap)
{
 const char *p = strstr (s, "<BaseURL>");
 const char *e;
 size_t n;
 if (!p || p >= end)
 return 0;
 p += 9;
 e = strstr (p, "</BaseURL>");
 if (!e || e > end)
 return 0;
 n = e - p;
 while (n > 0 && isspace ((unsigned char) p[0])) {
 p++;
 n--;
 }
 while (n > 0 && isspace ((unsigned char) p[n - 1]))
 n--;
 if (n >= cap)
 n = cap - 1;
 memcpy (out, p, n);
 out[n] = '\0';
 return n > 0;
}

/* Copy the opening tag starting at p into buf. */
static void
copy_tag (const char *p, char *buf, size_t cap)
{
 const char *e = strchr (p, '>');
 size_t n = e ? (size_t) (e - p + 1) : strlen (p);
 if (n >= cap)
 n = cap - 1;
 memcpy (buf, p, n);
 buf[n] = '\0';
}

static void
parse_segment_template (const char *block, DashCand * cand)
{
 const char *p = strstr (block, "<SegmentTemplate");
 char tag[4096], val[512];
 if (!p)
 return;
 copy_tag (p, tag, sizeof (tag));
 get_attr (tag, "initialization", cand->init_tmpl,
 sizeof (cand->init_tmpl));
 get_attr (tag, "media", cand->media_tmpl,
 sizeof (cand->media_tmpl));
 if (get_attr (tag, "timescale", val, sizeof (val)))
 cand->timescale = strtol (val, NULL, 10);
 if (get_attr (tag, "duration", val, sizeof (val)))
 cand->duration = strtol (val, NULL, 10);
 if (get_attr (tag, "startNumber", val, sizeof (val)))
 cand->start_number = strtol (val, NULL, 10);
 if (get_attr (tag, "presentationTimeOffset", val,
 sizeof (val)))
 cand->pto = strtol (val, NULL, 10);
 /* SegmentTimeline inside this template element */
 {
 const char *tl = strstr (p, "<SegmentTimeline");
 const char *tl_end = tl ? strstr (tl,
 "</SegmentTimeline>") : NULL;
 const char *tmpl_end = strstr (p,
 "</SegmentTemplate>");
 if (tl && tl_end && (!tmpl_end || tl < tmpl_end)) {
 const char *s = tl;
 int cap = 0;
 while ((s = strstr (s, "<S ")) != NULL &&
 s < tl_end) {
 char stag[512];
 TlEntry *e;
 copy_tag (s, stag, sizeof (stag));
 if (cand->tl_n == cap) {
 cap = cap ? cap * 2 : 16;
 cand->tl = realloc (cand->tl,
 cap * sizeof (TlEntry));
 }
 e = &cand->tl[cand->tl_n];
 memset (e, 0, sizeof (*e));
 if (get_attr (stag, "t", val, sizeof (val))) {
 e->t = strtoll (val, NULL, 10);
 e->has_t = 1;
 }
 if (get_attr (stag, "d", val, sizeof (val)))
 e->d = strtoll (val, NULL, 10);
 if (get_attr (stag, "r", val, sizeof (val)))
 e->r = strtol (val, NULL, 10);
 cand->tl_n++;
 s += 3;
 }
 }
 }
}

static void
dash_mpd_free (DashMpd * mpd)
{
 int i, j;
 for (i = 0; i < mpd->n_cands; i++) {
 free (mpd->cands[i].tl);
 for (j = 0; j < mpd->cands[i].list_n; j++)
 free (mpd->cands[i].list_urls[j]);
 free (mpd->cands[i].list_urls);
 }
 free (mpd->cands);
 memset (mpd, 0, sizeof (*mpd));
}

static int
parse_mpd (const char *text, const char *mpd_url, DashMpd * mpd)
{
 const char *p;
 char tag[8192], val[512];
 char mpd_base[8192];
 const char *period, *period_end;
 memset (mpd, 0, sizeof (*mpd));
 mpd->duration_s = -1;
 mpd->period_dur_s = -1;
 mpd->min_update_s = 2;
 p = strstr (text, "<MPD");
 if (!p)
 return -1;
 copy_tag (p, tag, sizeof (tag));
 if (get_attr (tag, "type", val, sizeof (val)))
 mpd->dynamic = strcmp (val, "dynamic") == 0;
 if (get_attr (tag, "mediaPresentationDuration", val,
 sizeof (val)))
 mpd->duration_s = parse_iso_duration (val);
 if (get_attr (tag, "availabilityStartTime", val,
 sizeof (val)))
 mpd->ast_epoch = parse_iso_datetime (val);
 if (get_attr (tag, "minimumUpdatePeriod", val, sizeof (val)))
 mpd->min_update_s = parse_iso_duration (val);
 strncpy (mpd_base, mpd_url, sizeof (mpd_base) - 1);
 mpd_base[sizeof (mpd_base) - 1] = '\0';
 period = strstr (text, "<Period");
 {
 char rel[4096];
 if (extract_base_url (text, period ? period :
 text + strlen (text), rel, sizeof (rel)))
 resolve_url (mpd_url, rel, mpd_base);
 }
 if (!period)
 return -1;
 copy_tag (period, tag, sizeof (tag));
 if (get_attr (tag, "start", val, sizeof (val)))
 mpd->period_start_s = parse_iso_duration (val);
 if (get_attr (tag, "duration", val, sizeof (val)))
 mpd->period_dur_s = parse_iso_duration (val);
 period_end = strstr (period, "</Period>");
 if (!period_end)
 period_end = text + strlen (text);
 if (strstr (period_end, "<Period"))
 dlog ("dash: multiple periods, using first only");
 p = period;
 while ((p = strstr (p, "<AdaptationSet")) != NULL &&
 p < period_end) {
 const char *aset_end = strstr (p, "</AdaptationSet>");
 char *block;
 DashCand base_cand;
 char mime[128], content_type[64], aset_codecs[256];
 char rel[4096];
 const char *rp;
 if (!aset_end || aset_end > period_end)
 aset_end = period_end;
 block = xstrndup (p, aset_end - p);
 memset (&base_cand, 0, sizeof (base_cand));
 base_cand.start_number = 1;
 base_cand.is_video = -1;
 copy_tag (block, tag, sizeof (tag));
 mime[0] = content_type[0] = aset_codecs[0] = '\0';
 get_attr (tag, "mimeType", mime, sizeof (mime));
 get_attr (tag, "contentType", content_type,
 sizeof (content_type));
 get_attr (tag, "codecs", aset_codecs,
 sizeof (aset_codecs));
 if (strcmp (content_type, "video") == 0 ||
 strncmp (mime, "video/", 6) == 0)
 base_cand.is_video = 1;
 else if (strcmp (content_type, "audio") == 0 ||
 strncmp (mime, "audio/", 6) == 0)
 base_cand.is_video = 0;
 strncpy (base_cand.base, mpd_base,
 sizeof (base_cand.base) - 1);
 if (extract_base_url (block, block + strlen (block),
 rel, sizeof (rel))) {
 /* only if it appears before first Representation */
 const char *bu = strstr (block, "<BaseURL>");
 const char *fr = strstr (block, "<Representation");
 if (bu && (!fr || bu < fr))
 resolve_url (mpd_base, rel, base_cand.base);
 }
 /* SegmentTemplate at AdaptationSet level: the part of
 * the block before the first Representation */
 {
 const char *fr = strstr (block, "<Representation");
 char *head = xstrndup (block,
 fr ? (size_t) (fr - block) : strlen (block));
 parse_segment_template (head, &base_cand);
 /* SegmentList at AdaptationSet level */
 {
 const char *sl = strstr (head, "<SegmentList");
 if (sl) {
 const char *init = strstr (sl,
 "<Initialization");
 const char *su = sl;
 if (init) {
 copy_tag (init, tag, sizeof (tag));
 if (get_attr (tag, "sourceURL", rel,
 sizeof (rel)))
 resolve_url (base_cand.base, rel,
 base_cand.list_init);
 }
 while ((su = strstr (su,
 "<SegmentURL")) != NULL) {
 copy_tag (su, tag, sizeof (tag));
 if (get_attr (tag, "media", rel,
 sizeof (rel))) {
 char resolved[8192];
 resolve_url (base_cand.base, rel,
 resolved);
 base_cand.list_urls = realloc (
 base_cand.list_urls,
 (base_cand.list_n + 1) *
 sizeof (char *));
 base_cand.list_urls[
 base_cand.list_n++] =
 xstrdup (resolved);
 }
 su += 11;
 }
 }
 }
 free (head);
 }
 rp = block;
 while ((rp = strstr (rp, "<Representation")) != NULL) {
 const char *rep_end = strstr (rp,
 "</Representation>");
 const char *self_close = strstr (rp, "/>");
 char *rep_block;
 DashCand cand = base_cand;
 /* shallow copy: tl/list shared until duplicated
 * below for the stored candidate */
 if (self_close && (!rep_end ||
 self_close < rep_end))
 rep_end = self_close + 2;
 if (!rep_end)
 rep_end = block + strlen (block);
 rep_block = xstrndup (rp, rep_end - rp);
 copy_tag (rep_block, tag, sizeof (tag));
 get_attr (tag, "id", cand.rep_id,
 sizeof (cand.rep_id));
 if (get_attr (tag, "bandwidth", val, sizeof (val)))
 cand.bandwidth = strtol (val, NULL, 10);
 if (!get_attr (tag, "codecs", cand.codecs,
 sizeof (cand.codecs)))
 strncpy (cand.codecs, aset_codecs,
 sizeof (cand.codecs) - 1);
 if (get_attr (tag, "width", val, sizeof (val)))
 cand.width = atoi (val);
 if (get_attr (tag, "height", val, sizeof (val)))
 cand.height = atoi (val);
 if (get_attr (tag, "mimeType", mime, sizeof (mime))) {
 if (strncmp (mime, "video/", 6) == 0)
 cand.is_video = 1;
 else if (strncmp (mime, "audio/", 6) == 0)
 cand.is_video = 0;
 }
 if (cand.is_video < 0) {
 if (strstr (cand.codecs, "avc1") ||
 strstr (cand.codecs, "hev1") ||
 strstr (cand.codecs, "hvc1"))
 cand.is_video = 1;
 else if (strstr (cand.codecs, "mp4a") ||
 strstr (cand.codecs, "ac-3"))
 cand.is_video = 0;
 }
 /* Representation-level BaseURL / template */
 if (extract_base_url (rep_block,
 rep_block + strlen (rep_block), rel,
 sizeof (rel))) {
 char nb[8192];
 resolve_url (cand.base, rel, nb);
 strncpy (cand.base, nb, sizeof (cand.base) - 1);
 }
 if (strstr (rep_block, "<SegmentTemplate")) {
 /* reset timeline before reparse */
 cand.tl = NULL;
 cand.tl_n = 0;
 parse_segment_template (rep_block, &cand);
 } else if (base_cand.tl_n > 0) {
 cand.tl = malloc (base_cand.tl_n *
 sizeof (TlEntry));
 memcpy (cand.tl, base_cand.tl,
 base_cand.tl_n * sizeof (TlEntry));
 cand.tl_n = base_cand.tl_n;
 } else {
 cand.tl = NULL;
 cand.tl_n = 0;
 }
 if (base_cand.list_n > 0) {
 int j;
 cand.list_urls = malloc (base_cand.list_n *
 sizeof (char *));
 for (j = 0; j < base_cand.list_n; j++)
 cand.list_urls[j] =
 xstrdup (base_cand.list_urls[j]);
 cand.list_n = base_cand.list_n;
 } else {
 cand.list_urls = NULL;
 cand.list_n = 0;
 }
 mpd->cands = realloc (mpd->cands,
 (mpd->n_cands + 1) * sizeof (DashCand));
 mpd->cands[mpd->n_cands++] = cand;
 free (rep_block);
 rp = rep_end;
 }
 free (base_cand.tl);
 {
 int j;
 for (j = 0; j < base_cand.list_n; j++)
 free (base_cand.list_urls[j]);
 free (base_cand.list_urls);
 }
 free (block);
 p = aset_end + 16;
 }
 return mpd->n_cands > 0 ? 0 : -1;
}

static DashCand *
dash_choose (DashMpd * mpd, int video, long cap,
 const char *prefer_id)
{
 DashCand *best = NULL;
 int i;
 for (i = 0; i < mpd->n_cands; i++) {
 DashCand *c = &mpd->cands[i];
 if (c->is_video != video)
 continue;
 if (video) {
 if (c->codecs[0] && !strstr (c->codecs, "avc1") &&
 !strstr (c->codecs, "avc3"))
 continue;
 } else {
 if (c->codecs[0] && !strstr (c->codecs, "mp4a"))
 continue;
 }
 if (prefer_id && prefer_id[0] &&
 strcmp (c->rep_id, prefer_id) == 0)
 return c;
 if (!best) {
 best = c;
 continue;
 }
 if (video && cap > 0) {
 int c_under = c->bandwidth <= cap;
 int b_under = best->bandwidth <= cap;
 if (c_under && b_under) {
 if (c->bandwidth > best->bandwidth)
 best = c;
 } else if (c_under) {
 best = c;
 } else if (!b_under &&
 c->bandwidth < best->bandwidth) {
 best = c;
 }
 } else {
 if (c->bandwidth < best->bandwidth)
 best = c;
 }
 }
 return best;
}

static void
dash_subst (const char *tmpl, DashCand * cand, long number,
 int64_t time_val, char *out, size_t cap)
{
 size_t o = 0;
 const char *p = tmpl;
 while (*p && o + 1 < cap) {
 if (*p == '$') {
 const char *e = strchr (p + 1, '$');
 if (e) {
 char name[64];
 size_t n = e - p - 1;
 char val[512];
 val[0] = '\0';
 if (n >= sizeof (name))
 n = sizeof (name) - 1;
 memcpy (name, p + 1, n);
 name[n] = '\0';
 if (strcmp (name, "RepresentationID") == 0) {
 strncpy (val, cand->rep_id,
 sizeof (val) - 1);
 } else if (strcmp (name, "Bandwidth") == 0) {
 snprintf (val, sizeof (val), "%ld",
 cand->bandwidth);
 } else if (strncmp (name, "Number", 6) == 0) {
 if (name[6] == '%') {
 char fmt[32];
 snprintf (fmt, sizeof (fmt), "%%%s",
 name + 7);
 /* fmt like %05d with l for long */
 {
 char fmt2[32];
 size_t fl = strlen (fmt);
 if (fl > 0 &&
 fmt[fl - 1] == 'd') {
 strncpy (fmt2, fmt,
 sizeof (fmt2) - 3);
 fmt2[sizeof (fmt2) - 3] = '\0';
 strcat (fmt2, "ld");
 snprintf (val, sizeof (val),
 fmt2, number);
 } else {
 snprintf (val, sizeof (val),
 "%ld", number);
 }
 }
 } else {
 snprintf (val, sizeof (val), "%ld",
 number);
 }
 } else if (strncmp (name, "Time", 4) == 0) {
 if (name[4] == '%') {
 char fmt[32], fmt2[32];
 size_t fl;
 snprintf (fmt, sizeof (fmt), "%%%s",
 name + 5);
 fl = strlen (fmt);
 if (fl > 0 && fmt[fl - 1] == 'd') {
 strncpy (fmt2, fmt,
 sizeof (fmt2) - 4);
 fmt2[sizeof (fmt2) - 4] = '\0';
 strcat (fmt2, "lld");
 snprintf (val, sizeof (val), fmt2,
 (long long) time_val);
 } else {
 snprintf (val, sizeof (val),
 "%lld", (long long) time_val);
 }
 } else {
 snprintf (val, sizeof (val), "%lld",
 (long long) time_val);
 }
 } else if (name[0] == '\0') {
 strcpy (val, "$");
 }
 {
 size_t vl = strlen (val);
 if (o + vl >= cap)
 vl = cap - o - 1;
 memcpy (out + o, val, vl);
 o += vl;
 }
 p = e + 1;
 continue;
 }
 }
 out[o++] = *p++;
 }
 out[o] = '\0';
}

typedef struct {
 char *url;
 int64_t key;
} DashSeg;

static void
dash_segs_free (DashSeg * segs, int n)
{
 int i;
 for (i = 0; i < n; i++)
 free (segs[i].url);
 free (segs);
}

/* Build the segment list for a candidate. For dynamic
 * duration-template MPDs this returns 0 segments (the
 * producer computes numbers from the clock instead). */
static int
dash_build_segs (DashMpd * mpd, DashCand * cand,
 DashSeg ** out_segs)
{
 DashSeg *segs = NULL;
 int n = 0, cap = 0;
 *out_segs = NULL;
 if (!cand)
 return 0;
 if (cand->list_n > 0) {
 int i;
 for (i = 0; i < cand->list_n; i++) {
 if (n == cap) {
 cap = cap ? cap * 2 : 16;
 segs = realloc (segs, cap * sizeof (DashSeg));
 }
 segs[n].url = xstrdup (cand->list_urls[i]);
 segs[n].key = i;
 n++;
 }
 } else if (cand->tl_n > 0) {
 int64_t cur_t = cand->pto;
 long number = cand->start_number;
 int i;
 double period_end_units = -1;
 if (cand->timescale > 0) {
 double dur_s = mpd->period_dur_s > 0 ?
 mpd->period_dur_s :
 (mpd->duration_s > 0 ?
 mpd->duration_s - mpd->period_start_s : -1);
 if (dur_s > 0)
 period_end_units = dur_s * cand->timescale +
 cand->pto;
 }
 for (i = 0; i < cand->tl_n && n < 20000; i++) {
 TlEntry *e = &cand->tl[i];
 long repeats = e->r;
 long j;
 if (e->has_t)
 cur_t = e->t;
 if (repeats < 0) {
 if (i + 1 < cand->tl_n && cand->tl[i + 1].has_t)
 repeats = (cand->tl[i + 1].t - cur_t) /
 (e->d ? e->d : 1) - 1;
 else if (period_end_units > 0)
 repeats = (int64_t) ((period_end_units -
 cur_t) / (e->d ? e->d : 1)) - 1;
 else
 repeats = 0;
 if (repeats < 0)
 repeats = 0;
 }
 for (j = 0; j <= repeats && n < 20000; j++) {
 char rel[4096], resolved[8192];
 dash_subst (cand->media_tmpl, cand, number,
 cur_t, rel, sizeof (rel));
 resolve_url (cand->base, rel, resolved);
 if (n == cap) {
 cap = cap ? cap * 2 : 16;
 segs = realloc (segs,
 cap * sizeof (DashSeg));
 }
 segs[n].url = xstrdup (resolved);
 segs[n].key = cur_t;
 n++;
 cur_t += e->d;
 number++;
 }
 }
 } else if (cand->duration > 0 && cand->timescale > 0 &&
 !mpd->dynamic) {
 double seg_dur_s = (double) cand->duration /
 cand->timescale;
 double dur_s = mpd->period_dur_s > 0 ?
 mpd->period_dur_s :
 (mpd->duration_s > 0 ?
 mpd->duration_s - mpd->period_start_s : -1);
 long count, i;
 if (dur_s <= 0 || seg_dur_s <= 0)
 return 0;
 count = (long) (dur_s / seg_dur_s + 0.999);
 for (i = 0; i < count; i++) {
 char rel[4096], resolved[8192];
 long number = cand->start_number + i;
 int64_t time_val = cand->pto + i * cand->duration;
 dash_subst (cand->media_tmpl, cand, number,
 time_val, rel, sizeof (rel));
 resolve_url (cand->base, rel, resolved);
 if (n == cap) {
 cap = cap ? cap * 2 : 16;
 segs = realloc (segs, cap * sizeof (DashSeg));
 }
 segs[n].url = xstrdup (resolved);
 segs[n].key = number;
 n++;
 }
 }
 *out_segs = segs;
 return n;
}

static int
dash_fetch_init (QpAbrSrc * self, Prod * prod, DashCand * cand)
{
 char rel[4096], url[8192];
 uint8_t *body = NULL;
 size_t len = 0;
 if (!cand)
 return 0;
 if (cand->list_init[0]) {
 strncpy (url, cand->list_init, sizeof (url) - 1);
 url[sizeof (url) - 1] = '\0';
 } else if (cand->init_tmpl[0]) {
 dash_subst (cand->init_tmpl, cand, cand->start_number,
 cand->pto, rel, sizeof (rel));
 resolve_url (cand->base, rel, url);
 } else {
 return 0; /* init may be in segments */
 }
 if (http_get_retry (self, url, 0, 0, &body, &len, 2) < 0) {
 dlog ("dash init fetch failed rep=%s", cand->rep_id);
 return -1;
 }
 parse_init (prod, body, len);
 free (body);
 return 0;
}

static void
dash_apply_pto (Prod * prod, DashCand * vcand, DashCand * acand)
{
 if (vcand && vcand->pto != 0) {
 long ts = vcand->timescale ? vcand->timescale :
 prod->vtrack.timescale;
 if (ts > 0)
 prod->vtrack.pto_ns =
 (int64_t) vcand->pto * 1000000000LL / ts;
 }
 if (acand && acand->pto != 0) {
 long ts = acand->timescale ? acand->timescale :
 prod->atrack.timescale;
 if (ts > 0)
 prod->atrack.pto_ns =
 (int64_t) acand->pto * 1000000000LL / ts;
 }
}

static int
dash_fetch_segment (QpAbrSrc * self, Prod * prod,
 const char *url, Batch * batch, int hint, int live)
{
 uint8_t *body = NULL;
 size_t len = 0;
 int64_t t0 = now_us ();
 if (http_get_retry (self, url, 0, 0, &body, &len,
 live ? 10 : 2) < 0) {
 dlog ("dash segment fetch failed");
 return -1;
 }
 if (is_fmp4 (body, len))
 demux_fmp4 (prod, batch, body, len, hint);
 else
 demux_ts (prod, batch, body, len);
 /* Segment fetch time: the producer has to stay ahead of the
 * consumer, otherwise the consumer stalls at the segment
 * boundary and the picture freezes there. */
 dlog ("dash segment %u bytes in %d ms, batch %d AUs",
 (unsigned) len, (int) ((now_us () - t0) / 1000),
 batch->n);
 free (body);
 return 0;
}

static int
fetch_mpd (QpAbrSrc * self, const char *url, DashMpd * mpd)
{
 uint8_t *body = NULL;
 size_t len = 0;
 char final_url[8192];
 char *text;
 int rc;
 if (http_get (self, url, 0, 0, &body, &len, NULL,
 final_url) < 0)
 return -1;
 text = malloc (len + 1);
 memcpy (text, body, len);
 text[len] = '\0';
 free (body);
 rc = parse_mpd (text, final_url, mpd);
 free (text);
 return rc;
}

static void
dash_producer (QpAbrSrc * self, Prod * prod)
{
 DashMpd mpd;
 DashCand *vcand, *acand;
 char vrep[256] = "";
 char arep[256] = "";
 int started = 0;
 if (fetch_mpd (self, self->location, &mpd) < 0) {
 Batch *b = batch_new ();
 b->eos = 1;
 b->error = 1;
 queue_push (self, b);
 return;
 }
 vcand = dash_choose (&mpd, 1, self->max_bitrate, NULL);
 acand = dash_choose (&mpd, 0, 0, NULL);
 if (!vcand) {
 dlog ("dash: no H.264 representation");
 dash_mpd_free (&mpd);
 {
 Batch *b = batch_new ();
 b->eos = 1;
 b->error = 1;
 queue_push (self, b);
 }
 return;
 }
 strncpy (vrep, vcand->rep_id, sizeof (vrep) - 1);
 if (acand)
 strncpy (arep, acand->rep_id, sizeof (arep) - 1);
 dlog ("dash dynamic=%d video rep=%s bw=%ld %dx%d "
 "audio rep=%s bw=%ld", mpd.dynamic, vcand->rep_id,
 vcand->bandwidth, vcand->width, vcand->height,
 acand ? acand->rep_id : "(none)",
 acand ? acand->bandwidth : 0);
 if (dash_fetch_init (self, prod, vcand) < 0 ||
 dash_fetch_init (self, prod, acand) < 0) {
 dash_mpd_free (&mpd);
 {
 Batch *b = batch_new ();
 b->eos = 1;
 b->error = 1;
 queue_push (self, b);
 }
 return;
 }
 dash_apply_pto (prod, vcand, acand);
 started = 1;
 if (!mpd.dynamic) {
 DashSeg *vsegs = NULL, *asegs = NULL;
 int nv = dash_build_segs (&mpd, vcand, &vsegs);
 int na = dash_build_segs (&mpd, acand, &asegs);
 int i, total = nv > na ? nv : na;
 dlog ("dash static segments video=%d audio=%d", nv, na);
 if (total == 0)
 started = 0;
 for (i = 0; i < total && !self->stop; i++) {
 Batch *batch = batch_new ();
 int ok = 1;
 if (i < nv && dash_fetch_segment (self, prod,
 vsegs[i].url, batch, 0, 0) < 0)
 ok = 0;
 if (i < na)
 dash_fetch_segment (self, prod, asegs[i].url,
 batch, 1, 0);
 if (!ok && batch->n == 0) {
 batch_free (batch);
 break;
 }
 batch_normalize (prod, batch);
 queue_push (self, batch);
 }
 dash_segs_free (vsegs, nv);
 dash_segs_free (asegs, na);
 dash_mpd_free (&mpd);
 } else if (vcand->tl_n > 0 || vcand->list_n > 0) {
 /* dynamic with SegmentTimeline / SegmentList:
 * refresh the MPD and take segments newer than the
 * last key fetched, starting 2 behind the edge */
 int64_t last_v_key = 0, last_a_key = 0;
 int have_last = 0;
 while (!self->stop) {
 DashSeg *vsegs = NULL, *asegs = NULL;
 int nv = dash_build_segs (&mpd, vcand, &vsegs);
 int na = dash_build_segs (&mpd, acand, &asegs);
 int vi = 0, ai = 0, progressed = 0;
 if (!have_last) {
 vi = nv > 3 ? nv - 3 : 0;
 ai = na > 3 ? na - 3 : 0;
 have_last = 1;
 dlog ("dash live timeline start v=%d/%d "
 "a=%d/%d", vi, nv, ai, na);
 } else {
 while (vi < nv && vsegs[vi].key <= last_v_key)
 vi++;
 while (ai < na && asegs[ai].key <= last_a_key)
 ai++;
 }
 while (!self->stop && (vi < nv || ai < na)) {
 Batch *batch = batch_new ();
 if (vi < nv) {
 if (dash_fetch_segment (self, prod,
 vsegs[vi].url, batch, 0, 1) < 0)
 dlog ("dash live video segment "
 "failed, skipping");
 last_v_key = vsegs[vi].key;
 vi++;
 }
 if (ai < na) {
 dash_fetch_segment (self, prod,
 asegs[ai].url, batch, 1, 1);
 last_a_key = asegs[ai].key;
 ai++;
 }
 batch_normalize (prod, batch);
 queue_push (self, batch);
 progressed = 1;
 }
 dash_segs_free (vsegs, nv);
 dash_segs_free (asegs, na);
 if (self->stop)
 break;
 {
 int wait_ms = (int) (mpd.min_update_s * 500);
 DashMpd fresh;
 if (wait_ms < 500)
 wait_ms = 500;
 if (wait_ms > 5000)
 wait_ms = 5000;
 if (!progressed)
 sleep_stop (self, wait_ms);
 if (fetch_mpd (self, self->location,
 &fresh) == 0) {
 DashCand *nv2 = dash_choose (&fresh, 1,
 self->max_bitrate, vrep);
 DashCand *na2 = dash_choose (&fresh, 0, 0,
 arep);
 if (nv2) {
 dash_mpd_free (&mpd);
 mpd = fresh;
 vcand = nv2;
 acand = na2;
 dash_apply_pto (prod, vcand, acand);
 } else {
 dash_mpd_free (&fresh);
 }
 } else {
 sleep_stop (self, 2000);
 }
 }
 }
 dash_mpd_free (&mpd);
 } else {
 /* dynamic SegmentTemplate with duration: compute
 * segment numbers from availabilityStartTime */
 double vseg_s = vcand->timescale ?
 (double) vcand->duration / vcand->timescale : 0;
 double aseg_s = (acand && acand->timescale) ?
 (double) acand->duration / acand->timescale : 0;
 long vi, ai;
 double now_epoch = (double) time (NULL);
 if (vseg_s <= 0) {
 dlog ("dash: dynamic without timeline/duration");
 dash_mpd_free (&mpd);
 started = 0;
 goto eos;
 }
 vi = (long) ((now_epoch - mpd.ast_epoch) / vseg_s) - 3;
 if (vi < 0)
 vi = 0;
 ai = aseg_s > 0 ?
 (long) ((now_epoch - mpd.ast_epoch) / aseg_s) - 3 :
 0;
 if (ai < 0)
 ai = 0;
 dlog ("dash live duration start vi=%ld ai=%ld "
 "vseg=%.3fs", vi, ai, vseg_s);
 while (!self->stop) {
 Batch *batch = batch_new ();
 char rel[4096], url[8192];
 int fails = 0;
 dash_subst (vcand->media_tmpl, vcand,
 vcand->start_number + vi,
 vcand->pto + vi * vcand->duration, rel,
 sizeof (rel));
 resolve_url (vcand->base, rel, url);
 while (dash_fetch_segment (self, prod, url, batch,
 0, 1) < 0 && !self->stop && fails < 3) {
 fails++;
 sleep_stop (self, 1000);
 }
 if (acand && aseg_s > 0) {
 dash_subst (acand->media_tmpl, acand,
 acand->start_number + ai,
 acand->pto + ai * acand->duration, rel,
 sizeof (rel));
 resolve_url (acand->base, rel, url);
 dash_fetch_segment (self, prod, url, batch, 1,
 1);
 ai++;
 }
 batch_normalize (prod, batch);
 queue_push (self, batch);
 vi++;
 }
 dash_mpd_free (&mpd);
 }
eos:
 {
 Batch *b = batch_new ();
 b->eos = 1;
 if (!started)
 b->error = 1;
 queue_push (self, b);
 }
}

/* ---------- consumer: pacing + push ---------- */

static void
wake_all (QpAbrSrc * self)
{
 pthread_mutex_lock (&self->lock);
 pthread_cond_broadcast (&self->cond_not_empty);
 pthread_cond_broadcast (&self->cond_not_full);
 pthread_mutex_unlock (&self->lock);
}

/* Sort by DTS: video AUs must reach the decoder in decode
 * order (B-frame reordering is the decoder's job), and
 * audio DTS equals PTS so interleaving still works. */
static int
au_cmp (const void *a, const void *b)
{
 const Au *x = a, *y = b;
 if (x->dts_ns != y->dts_ns)
 return x->dts_ns < y->dts_ns ? -1 : 1;
 if (x->video != y->video)
 return x->video ? -1 : 1;
 return x->seq - y->seq;
}

static void
send_caps_segment (QpAbrSrc * self)
{
 GstCaps *caps;
 GstSegment segment;
 caps = gst_caps_new_simple ("video/x-h264",
 "stream-format", G_TYPE_STRING, "byte-stream",
 "alignment", G_TYPE_STRING, "au", NULL);
 gst_pad_push_event (self->video_pad,
 gst_event_new_caps (caps));
 gst_caps_unref (caps);
 caps = gst_caps_new_simple ("audio/mpeg",
 "mpegversion", G_TYPE_INT, 4,
 "stream-format", G_TYPE_STRING, "adts", NULL);
 gst_pad_push_event (self->audio_pad,
 gst_event_new_caps (caps));
 gst_caps_unref (caps);
 gst_segment_init (&segment, GST_FORMAT_TIME);
 gst_pad_push_event (self->video_pad,
 gst_event_new_segment (&segment));
 gst_pad_push_event (self->audio_pad,
 gst_event_new_segment (&segment));
}

static void *
consumer_thread (void *arg)
{
 QpAbrSrc *self = arg;
 int64_t origin_pts = 0;
 int have_origin = 0;
 int video_dead = 0, audio_dead = 0;
 uint64_t vframes = 0, aframes = 0;
 /* Wall clock pacer (qppace.h): the buffers are pushed at the
 * rate of the media timeline, not at the rate at which they
 * arrive. The old absolute schedule (target = start_mono +
 * rel - lead) had no way to recover from a late segment: the
 * whole backlog was pushed as fast as the pipeline accepted
 * it (fast forward) and the consumer then waited for the next
 * segment (freeze), and once the lag passed 6 s every frame
 * up to the next key frame was dropped, which broke the
 * decoder reference chain and showed up as jumps of tens of
 * frames. The pacer resynchronises the media clock instead:
 * a late buffer is absorbed, nothing is dropped, the picture
 * never jumps, a late segment shows as a short freeze and
 * playback continues at the media rate. Only a pipeline
 * that cannot keep up at all (a drift of more than
 * PACE_HARD_LAG_US) moves the media forward, and then only
 * to the next key frame. */
 QpPacer pacer;
 int64_t first_push_us = 0;
 int64_t last_log_us = 0;
 qp_pace_init (&pacer, PACE_HARD_LAG_US);
 send_caps_segment (self);
 while (!self->stop) {
 Batch *batch = queue_pop (self);
 int i;
 if (!batch)
 break;
 if (batch->eos) {
 if (batch->error && !self->stop) {
 dlog ("producer error, posting element error");
 GST_ELEMENT_ERROR (self, RESOURCE, OPEN_READ,
 ("Failed to open or parse stream"), (NULL));
 }
 gst_pad_push_event (self->video_pad,
 gst_event_new_eos ());
 gst_pad_push_event (self->audio_pad,
 gst_event_new_eos ());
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
 /* A buffer that is a little late is never dropped:
 * the pacer absorbs the lateness, the buffer goes
 * out now and the following ones keep the media
 * rate, so the decoder reference chain stays intact
 * and the picture never jumps.
 *
 * Only a pipeline that cannot keep up at all (a
 * drift of more than PACE_HARD_LAG_US) makes the
 * media skip, because then the audio (played by a
 * real time device) would run away from the video.
 * The skip stops at the next key frame so that the
 * decoder gets a clean start; the audio in between
 * is skipped as well, so the audio and the picture
 * stay on the same media time.
 *
 * The skip only happens when there is a backlog of
 * fetched but unplayed segments: a source that is
 * itself too slow cannot be caught up by dropping
 * frames, and dropping them would only lose
 * content. */
 pace = qp_pace_accept (&pacer, media_us, now,
 au->video && au->key, queue_len (self) > 0);
 if (pace == 0)
 continue;
 if (pace == 2) {
 target = now;
 dlog ("consumer caught up at keyframe, drift was "
 "%.1f s", (double) drift / 1000000.0);
 }
 if (target - now > PACE_HARD_LAG_US) {
 /* The media clock jumped forward (timestamp
 * discontinuity between segments). Waiting
 * for the target would freeze the picture for
 * the whole jump, so re-anchor and push now
 * instead. Same guard as the RTMP source. */
 dlog ("consumer pace discontinuity: wait %.1f s, "
 "resync", (double) (target - now) / 1000000.0);
 qp_pace_resync (&pacer, media_us, now);
 target = now;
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
 GST_BUFFER_PTS (buf) =
 au->pts_ns - origin_pts > 0 ?
 au->pts_ns - origin_pts : 0;
 GST_BUFFER_DTS (buf) =
 au->dts_ns - origin_pts > 0 ?
 (GstClockTime) (au->dts_ns - origin_pts) :
 GST_BUFFER_PTS (buf);
 if (au->dur_ns > 0)
 GST_BUFFER_DURATION (buf) = au->dur_ns;
 if (au->video && !au->key)
 GST_BUFFER_FLAG_SET (buf,
 GST_BUFFER_FLAG_DELTA_UNIT);
 flow = gst_pad_push (au->video ? self->video_pad :
 self->audio_pad, buf);
 if (au->video)
 vframes++;
 else
 aframes++;
 {
 /* Periodic rate and lag report: this is the
 * number to compare against the frame counter
 * on screen (30 fps expected). */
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

static void *
producer_thread (void *arg)
{
 QpAbrSrc *self = arg;
 Prod prod;
 memset (&prod, 0, sizeof (prod));
 prod.self = self;
 prod.pmt_pid = -1;
 prod.vpid = -1;
 prod.apid = -1;
 prod.v_last_raw33 = -1;
 prod.a_last_raw33 = -1;
 prod.vpes.pts_ns = -1;
 prod.apes.pts_ns = -1;
 dlog ("producer start mode=%s location_set=%d",
 self->mode == MODE_HLS ? "hls" : "dash",
 self->location ? 1 : 0);
 if (!self->location ||
 (strncmp (self->location, "http://", 7) != 0 &&
 strncmp (self->location, "https://", 8) != 0)) {
 Batch *b = batch_new ();
 b->eos = 1;
 b->error = 1;
 queue_push (self, b);
 } else if (self->mode == MODE_HLS) {
 hls_producer (self, &prod);
 } else {
 dash_producer (self, &prod);
 }
 http_cache_close (self);
 free (prod.vpes.buf.p);
 free (prod.apes.buf.p);
 free (prod.vtrack.sps);
 free (prod.vtrack.pps);
 free (prod.atrack.sps);
 free (prod.atrack.pps);
 dlog ("producer done");
 return NULL;
}

/* ---------- GObject / element ---------- */

static GstStaticPadTemplate video_template =
 GST_STATIC_PAD_TEMPLATE ("video", GST_PAD_SRC,
 GST_PAD_ALWAYS,
 GST_STATIC_CAPS ("video/x-h264, "
 "stream-format=(string)byte-stream, "
 "alignment=(string)au"));
static GstStaticPadTemplate audio_template =
 GST_STATIC_PAD_TEMPLATE ("audio", GST_PAD_SRC,
 GST_PAD_ALWAYS,
 GST_STATIC_CAPS ("audio/mpeg, mpegversion=(int)4, "
 "stream-format=(string)adts"));

static gpointer parent_class;

static void
qp_abr_src_set_property (GObject * object, guint prop_id,
 const GValue * value, GParamSpec * pspec)
{
 QpAbrSrc *self = (QpAbrSrc *) object;
 (void) pspec;
 switch (prop_id) {
 case PROP_LOCATION:
 g_free (self->location);
 self->location = g_value_dup_string (value);
 break;
 case PROP_MAX_BITRATE:
 self->max_bitrate = g_value_get_int (value);
 break;
 case PROP_USER_AGENT:
 g_free (self->user_agent);
 self->user_agent = g_value_dup_string (value);
 break;
 default:
 break;
 }
}

static void
qp_abr_src_get_property (GObject * object, guint prop_id,
 GValue * value, GParamSpec * pspec)
{
 QpAbrSrc *self = (QpAbrSrc *) object;
 (void) pspec;
 switch (prop_id) {
 case PROP_LOCATION:
 g_value_set_string (value, self->location);
 break;
 case PROP_MAX_BITRATE:
 g_value_set_int (value, self->max_bitrate);
 break;
 case PROP_USER_AGENT:
 g_value_set_string (value, self->user_agent);
 break;
 default:
 break;
 }
}

static GstStateChangeReturn
qp_abr_src_change_state (GstElement * element,
 GstStateChange transition)
{
 QpAbrSrc *self = (QpAbrSrc *) element;
 GstElementClass *parent = GST_ELEMENT_CLASS (parent_class);
 switch (transition) {
 case GST_STATE_CHANGE_READY_TO_PAUSED:
 self->stop = 0;
 self->sock = -1;
 self->q_head = self->q_tail = NULL;
 self->q_len = 0;
 if (pthread_create (&self->consumer, NULL,
 consumer_thread, self) == 0 &&
 pthread_create (&self->producer, NULL,
 producer_thread, self) == 0)
 self->threads_running = TRUE;
 break;
 case GST_STATE_CHANGE_PAUSED_TO_READY:
 self->stop = 1;
 if (self->sock >= 0)
 shutdown (self->sock, SHUT_RDWR);
 wake_all (self);
 if (self->threads_running) {
 pthread_join (self->producer, NULL);
 pthread_join (self->consumer, NULL);
 self->threads_running = FALSE;
 }
 /* drain any queued batches */
 while (self->q_head) {
 Batch *b = self->q_head;
 self->q_head = b->next;
 batch_free (b);
 }
 self->q_tail = NULL;
 self->q_len = 0;
 break;
 default:
 break;
 }
 return parent->change_state (element, transition);
}

static void
qp_abr_src_finalize (GObject * object)
{
 QpAbrSrc *self = (QpAbrSrc *) object;
 g_free (self->location);
 g_free (self->user_agent);
 pthread_mutex_destroy (&self->lock);
 pthread_cond_destroy (&self->cond_not_empty);
 pthread_cond_destroy (&self->cond_not_full);
 G_OBJECT_CLASS (parent_class)->finalize (object);
}

static void
qp_abr_src_class_init_common (GstElementClass * element_class,
 const char *long_name, const char *description)
{
 GObjectClass *gobject_class =
 G_OBJECT_CLASS (element_class);
 parent_class = g_type_class_peek_parent (element_class);
 gobject_class->set_property = qp_abr_src_set_property;
 gobject_class->get_property = qp_abr_src_get_property;
 gobject_class->finalize = qp_abr_src_finalize;
 g_object_class_install_property (gobject_class,
 PROP_LOCATION,
 g_param_spec_string ("location", "Location",
 "HLS playlist or DASH MPD URL (http/https)",
 NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
 g_object_class_install_property (gobject_class,
 PROP_MAX_BITRATE,
 g_param_spec_int ("max-bitrate", "Max bitrate",
 "Pick the highest video variant at or under this "
 "bandwidth (bits/s); 0 picks the lowest",
 0, 100000000, 1000000,
 G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
 g_object_class_install_property (gobject_class,
 PROP_USER_AGENT,
 g_param_spec_string ("user-agent", "User agent",
 "User-Agent header for HTTP requests",
 NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
 element_class->change_state = qp_abr_src_change_state;
 gst_element_class_add_static_pad_template (element_class,
 &video_template);
 gst_element_class_add_static_pad_template (element_class,
 &audio_template);
 gst_element_class_set_static_metadata (element_class,
 long_name, "Source/Video", description, "qingping-home");
}

static void
qp_hls_src_class_init (gpointer klass, gpointer data)
{
 (void) data;
 qp_abr_src_class_init_common (GST_ELEMENT_CLASS (klass),
 "HLS source",
 "Receives H.264/AAC from an HLS playlist");
}

static void
qp_dash_src_class_init (gpointer klass, gpointer data)
{
 (void) data;
 qp_abr_src_class_init_common (GST_ELEMENT_CLASS (klass),
 "DASH source",
 "Receives H.264/AAC from a DASH MPD");
}

static void
qp_abr_src_init_common (QpAbrSrc * self, int mode)
{
 self->mode = mode;
 self->location = NULL;
 self->user_agent = NULL;
 self->max_bitrate = 1000000;
 self->threads_running = FALSE;
 self->stop = 0;
 self->sock = -1;
 self->q_head = self->q_tail = NULL;
 self->q_len = 0;
 /* Producer queue depth in batches. A DASH batch is 4 s of
 * media (video segment + audio segment), so 12 batches are
 * 48 s of look ahead against a slow CDN: the consumer then
 * never stalls at a segment boundary. RAM cost is about
 * 400 kB per batch, 4.8 MB in total. */
 self->q_max = 12;
 pthread_mutex_init (&self->lock, NULL);
 pthread_cond_init (&self->cond_not_empty, NULL);
 pthread_cond_init (&self->cond_not_full, NULL);
 self->video_pad = gst_pad_new_from_static_template (
 &video_template, "video");
 gst_element_add_pad (GST_ELEMENT (self), self->video_pad);
 self->audio_pad = gst_pad_new_from_static_template (
 &audio_template, "audio");
 gst_element_add_pad (GST_ELEMENT (self), self->audio_pad);
}

static void
qp_hls_src_init (GTypeInstance * instance, gpointer klass)
{
 (void) klass;
 qp_abr_src_init_common ((QpAbrSrc *) instance, MODE_HLS);
}

static void
qp_dash_src_init (GTypeInstance * instance, gpointer klass)
{
 (void) klass;
 qp_abr_src_init_common ((QpAbrSrc *) instance, MODE_DASH);
}

static gboolean
plugin_init (GstPlugin * plugin)
{
 GType hls_type, dash_type;
 GST_DEBUG_CATEGORY_INIT (gst_qp_abr_src_debug, "qpabrsrc",
 0, "HLS/DASH source");
 hls_type = g_type_register_static_simple (GST_TYPE_ELEMENT,
 "GstQpHlsSrc", sizeof (GstElementClass),
 qp_hls_src_class_init, sizeof (QpAbrSrc),
 qp_hls_src_init, 0);
 dash_type = g_type_register_static_simple (GST_TYPE_ELEMENT,
 "GstQpDashSrc", sizeof (GstElementClass),
 qp_dash_src_class_init, sizeof (QpAbrSrc),
 qp_dash_src_init, 0);
 return gst_element_register (plugin, "qphlssrc",
 GST_RANK_NONE, hls_type) &&
 gst_element_register (plugin, "qpdashsrc",
 GST_RANK_NONE, dash_type);
}

GST_PLUGIN_DEFINE (GST_VERSION_MAJOR, GST_VERSION_MINOR,
 qpabrsrc, "HLS/DASH source", plugin_init,
 "1.0", "LGPL", "qingping-home", "qingping-home");
