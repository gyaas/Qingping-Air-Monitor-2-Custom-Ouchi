/* KVM-over-IP WebRTC (Janus uStreamer) and generic WHEP source
 * for Qingping.
 * Janus URL: wss://host/janus/ws (auth_token fragment from
 * muse-button login, or userinfo fallback). Signaling:
 * create -> attach janus.plugin.ustreamer -> features ->
 * watch -> SDP offer -> answer + start -> trickle ICE.
 * Media: full ICE (host candidate, controlled role with
 * role-conflict fallback), DTLS-SRTP (we are DTLS client,
 * setup:active), SRTP AES128_CM_SHA1_80/32 decryption,
 * H.264 depacketization to Annex-B AU on the "video" pad,
 * Opus decoding (dlopen libopus) to S16LE 48kHz stereo
 * PCM on the "audio" pad. No webrtcbin/libnice/libsrtp on
 * the device, so STUN/DTLS/SRTP are implemented here on
 * top of the device OpenSSL 1.1. Secrets (token, password,
 * ICE pwd, SRTP keys) are never logged. TLS certificate
 * verification is off for the KVM-over-IP device self-signed cert; the
 * DTLS peer fingerprint is checked against the SDP offer.
 * WHEP URL: http(s)://host/path (stream-type "WHEP").
 * We are the offerer: POST an SDP offer (recvonly H.264 +
 * Opus, host + STUN srflx candidates) with
 * Content-Type application/sdp, parse the 201 answer,
 * then the same ICE/DTLS-SRTP media path runs. DTLS role
 * follows the answer a=setup (active = we are server).
 * Session resource (Location) is DELETEd on cleanup;
 * candidates are gathered before the POST, so no PATCH
 * trickle is normally needed. Bearer token may be given
 * as URL userinfo password (https://:token@host/...),
 * or user:pass for Basic auth.
 * Optional max-bitrate-kbps property (0 = unset, default):
 * when set, the video m-section declares b=AS:<kbps> and
 * a=rtcp-fb goog-remb, and an RTCP REMB cap is sent every
 * second. Unset keeps the previous no-declaration behavior
 * (e.g. Janus KVM-over-IP device).
 * ASCII only. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <pthread.h>
#include <dlfcn.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <stdarg.h>
#include <gst/gst.h>
#include "qppace.h"

#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/x509.h>
#include <openssl/ec.h>

/* Drift that is still absorbed silently. Above it the media is
 * moved forward to the next key frame, so that the picture
 * catches up with the audio (which is played by a real time
 * device). The value has to be at least as large as the GOP of
 * the stream, otherwise the jump would move the picture ahead of
 * the real time reference. The same value is used by the ABR,
 * RTMP and SRT elements. */
#define PACE_HARD_LAG_US 2000000

GST_DEBUG_CATEGORY_STATIC (gst_qp_janus_src_debug);
#define GST_CAT_DEFAULT gst_qp_janus_src_debug

#define GST_TYPE_QP_JANUS_SRC (gst_qp_janus_src_get_type())
G_DECLARE_FINAL_TYPE (GstQpJanusSrc, gst_qp_janus_src, GST,
 QP_JANUS_SRC, GstElement)

enum { PROP_0, PROP_LOCATION, PROP_MAX_BITRATE_KBPS };

struct _GstQpJanusSrc {
 GstElement element;
 GstPad *video_pad;
 GstPad *audio_pad;
 gchar *location;
 gint max_bitrate_kbps;
 pthread_t thread;
 gboolean thread_running;
 volatile int stop;
 volatile int sock;
 volatile int udp_sock;
 gint64 start_us;
 /* Wall clock pacer, WHEP mode only: hands the video over at
 * the rate of the media clock instead of the rate the RTP
 * packets arrive. See qppace.h. */
 QpPacer pacer;
};

G_DEFINE_TYPE (GstQpJanusSrc, gst_qp_janus_src, GST_TYPE_ELEMENT);

static GstStaticPadTemplate video_template =
 GST_STATIC_PAD_TEMPLATE ("video", GST_PAD_SRC, GST_PAD_ALWAYS,
 GST_STATIC_CAPS ("video/x-h264, stream-format=(string)byte-stream, "
 "alignment=(string)au"));
static GstStaticPadTemplate audio_template =
 GST_STATIC_PAD_TEMPLATE ("audio", GST_PAD_SRC, GST_PAD_ALWAYS,
 GST_STATIC_CAPS ("audio/x-raw, format=(string)S16LE, "
 "rate=(int)48000, channels=(int)2, "
 "layout=(string)interleaved"));

/* ---------- small helpers ---------- */

static gint64
now_us (void)
{
 struct timespec ts;
 clock_gettime (CLOCK_MONOTONIC, &ts);
 return (gint64) ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* Diagnostic log: /tmp/qpjanus.log (RAM). Never log
 * token, password, ICE pwd, SDP bodies or SRTP keys. */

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
 FILE *f = fopen ("/tmp/qpjanus.log", "a");
 va_list ap;
 struct timespec ts;
 if (!f)
 return;
 clock_gettime (CLOCK_REALTIME, &ts);
 fprintf (f, "%lld.%03lld qpjanus: ",
 (long long) ts.tv_sec, (long long) (ts.tv_nsec / 1000000));
 va_start (ap, fmt);
 vfprintf (f, fmt, ap);
 va_end (ap);
 fputc ('\n', f);
 fclose (f);
}

static void
rand_bytes (unsigned char *p, int n)
{
 if (RAND_bytes (p, n) == 1)
 return;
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
}

static void
rand_token (char *out, int len)
{
 static const char t[] =
 "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
 unsigned char raw[64];
 int i;
 if (len > 64)
 len = 64;
 rand_bytes (raw, len);
 for (i = 0; i < len; i++)
 out[i] = t[raw[i] % 62];
 out[len] = '\0';
}

static void
b64_encode (const unsigned char *in, int len, char *out)
{
 static const char t[] =
 "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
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

static guint32
get32 (const unsigned char *p)
{
 return ((guint32) p[0] << 24) | ((guint32) p[1] << 16) |
 ((guint32) p[2] << 8) | p[3];
}

static void
put32 (unsigned char *p, guint32 v)
{
 p[0] = (unsigned char) (v >> 24);
 p[1] = (unsigned char) (v >> 16);
 p[2] = (unsigned char) (v >> 8);
 p[3] = (unsigned char) v;
}

static void
put16 (unsigned char *p, unsigned v)
{
 p[0] = (unsigned char) (v >> 8);
 p[1] = (unsigned char) v;
}

/* ---------- minimal JSON ---------- */

/* Find "key" : "value" and unescape value into out.
 * Returns 1 on success. Searches from json start. */
static int
json_get_string (const char *json, const char *key,
 char *out, int cap)
{
 char pat[64];
 const char *p;
 int o = 0;
 snprintf (pat, sizeof (pat), "\"%s\"", key);
 p = strstr (json, pat);
 if (!p)
 return 0;
 p += strlen (pat);
 while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
 p++;
 if (*p != ':')
 return 0;
 p++;
 while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
 p++;
 if (*p != '"')
 return 0;
 p++;
 while (*p && *p != '"') {
 char c = *p++;
 if (c == '\\' && *p) {
 char e = *p++;
 switch (e) {
 case 'n': c = '\n'; break;
 case 'r': c = '\r'; break;
 case 't': c = '\t'; break;
 case 'b': c = '\b'; break;
 case 'f': c = '\f'; break;
 case 'u': {
 int v = 0, i;
 for (i = 0; i < 4 && hexval (p[i]) >= 0; i++)
 v = v * 16 + hexval (p[i]);
 p += i;
 if (v < 0x80) {
 c = (char) v;
 } else if (v < 0x800) {
 if (o < cap - 2) {
 out[o++] = (char) (0xc0 | (v >> 6));
 c = (char) (0x80 | (v & 0x3f));
 } else {
 c = '?';
 }
 } else {
 if (o < cap - 3) {
 out[o++] = (char) (0xe0 | (v >> 12));
 out[o++] =
 (char) (0x80 | ((v >> 6) & 0x3f));
 c = (char) (0x80 | (v & 0x3f));
 } else {
 c = '?';
 }
 }
 break;
 }
 default: c = e; break;
 }
 }
 if (o < cap - 1)
 out[o++] = c;
 }
 out[o] = '\0';
 return 1;
}

/* Find "key" : number (or "number"). Returns 1 on success. */
static int
json_get_u64 (const char *json, const char *key, guint64 * out)
{
 char pat[64];
 const char *p;
 snprintf (pat, sizeof (pat), "\"%s\"", key);
 p = strstr (json, pat);
 if (!p)
 return 0;
 p += strlen (pat);
 while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
 p++;
 if (*p != ':')
 return 0;
 p++;
 while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
 p++;
 if (*p == '"')
 p++;
 if (*p < '0' || *p > '9')
 return 0;
 *out = strtoull (p, NULL, 10);
 return 1;
}

/* Escape s as a JSON string body into a malloc'd buffer. */
static char *
json_escape (const char *s)
{
 size_t cap = strlen (s) * 2 + 16;
 char *out = malloc (cap);
 size_t o = 0;
 const unsigned char *p = (const unsigned char *) s;
 if (!out)
 return NULL;
 while (*p) {
 unsigned char c = *p++;
 const char *esc = NULL;
 char tmp[8];
 switch (c) {
 case '"': esc = "\\\""; break;
 case '\\': esc = "\\\\"; break;
 case '\n': esc = "\\n"; break;
 case '\r': esc = "\\r"; break;
 case '\t': esc = "\\t"; break;
 default:
 if (c < 0x20) {
 snprintf (tmp, sizeof (tmp), "\\u%04x", c);
 esc = tmp;
 }
 break;
 }
 if (esc) {
 size_t l = strlen (esc);
 memcpy (out + o, esc, l);
 o += l;
 } else {
 out[o++] = (char) c;
 }
 }
 out[o] = '\0';
 return out;
}

/* ---------- URL ---------- */

typedef struct {
 int tls;
 int whep;
 char host[256];
 char port[16];
 char path[1024];
 char user[256];
 char pass[256];
 char token[512];
} Url;

static int
parse_url (const char *url, Url * u)
{
 const char *p;
 const char *slash;
 const char *at;
 const char *colon;
 memset (u, 0, sizeof (*u));
 if (strncmp (url, "wss://", 6) == 0) {
 u->tls = 1;
 p = url + 6;
 strcpy (u->port, "443");
 } else if (strncmp (url, "ws://", 5) == 0) {
 u->tls = 0;
 p = url + 5;
 strcpy (u->port, "80");
 } else if (strncmp (url, "https://", 8) == 0) {
 u->tls = 1;
 u->whep = 1;
 p = url + 8;
 strcpy (u->port, "443");
 } else if (strncmp (url, "http://", 7) == 0) {
 u->tls = 0;
 u->whep = 1;
 p = url + 7;
 strcpy (u->port, "80");
 } else {
 return -1;
 }
 slash = strchr (p, '/');
 if (!slash) {
 strcpy (u->path, u->whep ? "/" : "/janus/ws");
 slash = p + strlen (p);
 } else {
 char *hash;
 strncpy (u->path, slash, sizeof (u->path) - 1);
 hash = strchr (u->path, '#');
 if (hash) {
 const char *t = strstr (hash, "auth_token=");
 if (t) {
 size_t tl;
 t += strlen ("auth_token=");
 tl = strcspn (t, "&#");
 if (tl >= sizeof (u->token))
 tl = sizeof (u->token) - 1;
 memcpy (u->token, t, tl);
 u->token[tl] = '\0';
 pct_decode (u->token);
 }
 *hash = '\0';
 }
 if (!u->whep &&
 (u->path[0] == '\0' || strcmp (u->path, "/") == 0))
 strcpy (u->path, "/janus/ws");
 }
 at = NULL;
 {
 const char *q;
 for (q = p; q < slash; q++)
 if (*q == '@')
 at = q;
 }
 if (at) {
 colon = NULL;
 {
 const char *q;
 for (q = p; q < at; q++)
 if (*q == ':') {
 colon = q;
 break;
 }
 }
 if (colon) {
 int ul = (int) (colon - p);
 int pl = (int) (at - colon - 1);
 if (ul >= (int) sizeof (u->user))
 ul = sizeof (u->user) - 1;
 if (pl >= (int) sizeof (u->pass))
 pl = sizeof (u->pass) - 1;
 memcpy (u->user, p, ul);
 memcpy (u->pass, colon + 1, pl);
 } else {
 int ul = (int) (at - p);
 if (ul >= (int) sizeof (u->user))
 ul = sizeof (u->user) - 1;
 memcpy (u->user, p, ul);
 }
 pct_decode (u->user);
 pct_decode (u->pass);
 p = at + 1;
 }
 if (p < slash && *p == '[') {
 /* IPv6 literal */
 const char *closeb = memchr (p, ']', slash - p);
 if (!closeb)
 return -1;
 {
 int hl = (int) (closeb - p - 1);
 if (hl >= (int) sizeof (u->host))
 hl = sizeof (u->host) - 1;
 memcpy (u->host, p + 1, hl);
 }
 if (closeb + 1 < slash && closeb[1] == ':') {
 int pl = (int) (slash - closeb - 2);
 if (pl >= (int) sizeof (u->port))
 pl = sizeof (u->port) - 1;
 memcpy (u->port, closeb + 2, pl);
 u->port[pl] = '\0';
 }
 } else {
 colon = NULL;
 {
 const char *q;
 for (q = p; q < slash; q++)
 if (*q == ':')
 colon = q;
 }
 if (colon) {
 int hl = (int) (colon - p);
 int pl = (int) (slash - colon - 1);
 if (hl >= (int) sizeof (u->host))
 hl = sizeof (u->host) - 1;
 if (pl >= (int) sizeof (u->port))
 pl = sizeof (u->port) - 1;
 memcpy (u->host, p, hl);
 memcpy (u->port, colon + 1, pl);
 u->port[pl] = '\0';
 } else {
 int hl = (int) (slash - p);
 if (hl >= (int) sizeof (u->host))
 hl = sizeof (u->host) - 1;
 memcpy (u->host, p, hl);
 }
 }
 if (u->host[0] == '\0')
 return -1;
 return 0;
}

/* ---------- TCP/TLS connection (WebSocket) ---------- */

typedef struct {
 int fd;
 SSL *ssl;
 SSL_CTX *ctx;
 unsigned char *buf;
 int buf_len;
 int buf_cap;
} Conn;

static int
conn_write_all (Conn * c, const unsigned char *data, int len)
{
 int sent = 0;
 while (sent < len) {
 int r;
 if (c->ssl)
 r = SSL_write (c->ssl, data + sent, len - sent);
 else
 r = (int) send (c->fd, data + sent, len - sent, 0);
 if (r <= 0)
 return -1;
 sent += r;
 }
 return 0;
}

static void
conn_close (Conn * c)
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
 close (c->fd);
 c->fd = -1;
 }
 free (c->buf);
 c->buf = NULL;
 c->buf_len = c->buf_cap = 0;
}

/* Read whatever is available into the buffer.
 * Returns 1 data, 0 would-block, -1 closed/error. */
static int
conn_fill (Conn * c)
{
 unsigned char chunk[16384];
 int r;
 if (c->ssl) {
 r = SSL_read (c->ssl, chunk, sizeof (chunk));
 if (r <= 0) {
 int e = SSL_get_error (c->ssl, r);
 if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE)
 return 0;
 return -1;
 }
 } else {
 r = (int) recv (c->fd, chunk, sizeof (chunk), 0);
 if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
 return 0;
 if (r <= 0)
 return -1;
 }
 if (c->buf_len + r > c->buf_cap) {
 c->buf_cap = (c->buf_len + r) * 2 + 4096;
 c->buf = realloc (c->buf, c->buf_cap);
 if (!c->buf)
 return -1;
 }
 memcpy (c->buf + c->buf_len, chunk, r);
 c->buf_len += r;
 return 1;
}

static int
ws_send (Conn * c, int opcode, const unsigned char *data, int len)
{
 unsigned char hdr[14];
 unsigned char mask[4];
 unsigned char *masked;
 int hlen = 0;
 int i, rc;
 hdr[hlen++] = (unsigned char) (0x80 | opcode);
 if (len < 126) {
 hdr[hlen++] = (unsigned char) (0x80 | len);
 } else if (len < 65536) {
 hdr[hlen++] = 0x80 | 126;
 hdr[hlen++] = (unsigned char) (len >> 8);
 hdr[hlen++] = (unsigned char) len;
 } else {
 int j;
 hdr[hlen++] = 0x80 | 127;
 for (j = 7; j >= 0; j--)
 hdr[hlen++] = (unsigned char) ((guint64) len >> (j * 8));
 }
 rand_bytes (mask, 4);
 memcpy (hdr + hlen, mask, 4);
 hlen += 4;
 if (conn_write_all (c, hdr, hlen) < 0)
 return -1;
 if (len == 0)
 return 0;
 masked = malloc (len);
 if (!masked)
 return -1;
 for (i = 0; i < len; i++)
 masked[i] = data[i] ^ mask[i % 4];
 rc = conn_write_all (c, masked, len);
 free (masked);
 return rc;
}

/* ---------- STUN / ICE ---------- */

#define STUN_MAGIC 0x2112a442u

static guint32
crc32_stun (const unsigned char *data, int len)
{
 guint32 crc = 0xffffffffu;
 int i, j;
 for (i = 0; i < len; i++) {
 crc ^= data[i];
 for (j = 0; j < 8; j++)
 crc = (crc >> 1) ^ (0xedb88320u & (guint32) - (gint32) (crc & 1));
 }
 return crc ^ 0xffffffffu;
}

static void
hmac_sha1 (const unsigned char *key, int key_len,
 const unsigned char *data, int len, unsigned char out[20])
{
 unsigned int olen = 20;
 HMAC (EVP_sha1 (), key, key_len, data, len, out, &olen);
}

/* Append a STUN attribute; returns new length. */
static int
stun_attr (unsigned char *msg, int len, int type,
 const unsigned char *val, int vlen)
{
 int padded = (vlen + 3) & ~3;
 put16 (msg + len, (unsigned) type);
 put16 (msg + len + 2, (unsigned) vlen);
 memcpy (msg + len + 4, val, vlen);
 memset (msg + len + 4 + vlen, 0, padded - vlen);
 return len + 4 + padded;
}

/* Finish a STUN message: set length, add MESSAGE-INTEGRITY
 * (key = password, may be NULL to skip) and FINGERPRINT. */
static int
stun_finish (unsigned char *msg, int len, const char *password)
{
 if (password && password[0]) {
 unsigned char mac[20];
 /* Length field must cover up to and including the
 * integrity attribute for the HMAC computation. */
 put16 (msg + 2, (unsigned) (len - 20 + 24));
 hmac_sha1 ((const unsigned char *) password,
 (int) strlen (password), msg, len, mac);
 len = stun_attr (msg, len, 0x0008, mac, 20);
 }
 put16 (msg + 2, (unsigned) (len - 20 + 8));
 {
 guint32 fp = crc32_stun (msg, len) ^ 0x5354554eu;
 unsigned char fpb[4];
 put32 (fpb, fp);
 len = stun_attr (msg, len, 0x8028, fpb, 4);
 }
 put16 (msg + 2, (unsigned) (len - 20));
 return len;
}

static int
stun_verify_integrity (const unsigned char *msg, int len,
 const char *password)
{
 int pos = 20;
 if (!password || !password[0])
 return 1;
 while (pos + 4 <= len) {
 int type = (msg[pos] << 8) | msg[pos + 1];
 int vlen = (msg[pos + 2] << 8) | msg[pos + 3];
 if (type == 0x0008 && vlen == 20 && pos + 24 <= len) {
 unsigned char hdr[20];
 unsigned char mac[20];
 memcpy (hdr, msg, 20);
 put16 (hdr + 2, (unsigned) (pos - 20 + 24));
 /* HMAC over header (adjusted length) + attrs
 * before integrity. Compute in two parts via a
 * temporary copy (messages are small). */
 {
 unsigned char *tmp = malloc (pos);
 if (!tmp)
 return 0;
 memcpy (tmp, hdr, 20);
 memcpy (tmp + 20, msg + 20, pos - 20);
 hmac_sha1 ((const unsigned char *) password,
 (int) strlen (password), tmp, pos, mac);
 free (tmp);
 }
 return memcmp (mac, msg + pos + 4, 20) == 0;
 }
 pos += 4 + ((vlen + 3) & ~3);
 }
 return 0;
}

/* Find attribute value; returns pointer/length or NULL. */
static const unsigned char *
stun_find (const unsigned char *msg, int len, int type, int *vlen)
{
 int pos = 20;
 while (pos + 4 <= len) {
 int t = (msg[pos] << 8) | msg[pos + 1];
 int l = (msg[pos + 2] << 8) | msg[pos + 3];
 if (pos + 4 + l > len)
 return NULL;
 if (t == type) {
 *vlen = l;
 return msg + pos + 4;
 }
 pos += 4 + ((l + 3) & ~3);
 }
 return NULL;
}

typedef struct {
 struct sockaddr_in addr;
 int validated;
 unsigned char txn[12];
 gint64 last_check_us;
} IceCandidate;

#define MAX_CANDIDATES 16

/* ---------- SRTP ---------- */

typedef struct {
 unsigned char enc_key[16];
 unsigned char auth_key[20];
 unsigned char salt[14];
 int auth_tag_len;
 int ready;
} SrtpCtx;

typedef struct {
 guint32 ssrc;
 guint32 roc;
 guint16 last_seq;
 int init;
} RocEntry;

#define MAX_ROC 8

/* AES-128 single block encrypt (for key derivation). */
static void
aes128_block (const unsigned char key[16],
 const unsigned char in[16], unsigned char out[16])
{
 EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new ();
 int olen = 0;
 EVP_EncryptInit_ex (ctx, EVP_aes_128_ecb (), NULL, key, NULL);
 EVP_CIPHER_CTX_set_padding (ctx, 0);
 EVP_EncryptUpdate (ctx, out, &olen, in, 16);
 EVP_CIPHER_CTX_free (ctx);
}

/* RFC 3711 key derivation, kdr = 0. */
static void
srtp_derive (const unsigned char master_key[16],
 const unsigned char master_salt[14], int auth_tag_len,
 SrtpCtx * out)
{
 unsigned char iv[16];
 unsigned char block[16];
 int label;
 memset (out, 0, sizeof (*out));
 out->auth_tag_len = auth_tag_len;
 for (label = 0; label < 3; label++) {
 memset (iv, 0, sizeof (iv));
 memcpy (iv, master_salt, 14);
 iv[7] ^= (unsigned char) label;
 aes128_block (master_key, iv, block);
 if (label == 0) {
 memcpy (out->enc_key, block, 16);
 } else if (label == 1) {
 memcpy (out->auth_key, block, 16);
 /* Auth key is 20 bytes: second block with
 * counter 1 in the last byte. */
 iv[15] ^= 1;
 aes128_block (master_key, iv, block);
 memcpy (out->auth_key + 16, block, 4);
 } else {
 memcpy (out->salt, block, 14);
 }
 }
 out->ready = 1;
}

/* AES-CM XOR over data in place. index is the 48-bit
 * packet index (ROC<<16 | seq) or SRTCP index. */
static void
srtp_crypt (const SrtpCtx * ctx, guint32 ssrc, guint64 index,
 unsigned char *data, int len)
{
 unsigned char iv[16];
 EVP_CIPHER_CTX *ectx;
 int olen = 0;
 if (len <= 0)
 return;
 memset (iv, 0, sizeof (iv));
 memcpy (iv, ctx->salt, 14);
 iv[4] ^= (unsigned char) (ssrc >> 24);
 iv[5] ^= (unsigned char) (ssrc >> 16);
 iv[6] ^= (unsigned char) (ssrc >> 8);
 iv[7] ^= (unsigned char) ssrc;
 iv[8] ^= (unsigned char) (index >> 40);
 iv[9] ^= (unsigned char) (index >> 32);
 iv[10] ^= (unsigned char) (index >> 24);
 iv[11] ^= (unsigned char) (index >> 16);
 iv[12] ^= (unsigned char) (index >> 8);
 iv[13] ^= (unsigned char) index;
 ectx = EVP_CIPHER_CTX_new ();
 EVP_EncryptInit_ex (ectx, EVP_aes_128_ctr (), NULL,
 ctx->enc_key, iv);
 EVP_EncryptUpdate (ectx, data, &olen, data, len);
 EVP_CIPHER_CTX_free (ectx);
}

static guint64
roc_index (RocEntry * entries, guint32 ssrc, guint16 seq)
{
 int i;
 RocEntry *e = NULL;
 for (i = 0; i < MAX_ROC; i++) {
 if (entries[i].init && entries[i].ssrc == ssrc) {
 e = &entries[i];
 break;
 }
 if (!entries[i].init && !e)
 e = &entries[i];
 }
 if (!e)
 e = &entries[0];
 if (!e->init || e->ssrc != ssrc) {
 e->ssrc = ssrc;
 e->roc = 0;
 e->last_seq = seq;
 e->init = 1;
 return seq;
 }
 {
 guint32 roc = e->roc;
 if (e->last_seq < 0x8000) {
 if (seq > e->last_seq + 0x8000)
 roc = e->roc - 1;
 } else {
 if (seq < e->last_seq - 0x8000)
 roc = e->roc + 1;
 }
 if (roc == e->roc + 1 ||
 (roc == e->roc && seq > e->last_seq)) {
 e->roc = roc;
 e->last_seq = seq;
 }
 return ((guint64) roc << 16) | seq;
 }
}

/* Verify and decrypt an SRTP packet in place.
 * Returns payload offset (>=12) and sets *out_len to the
 * decrypted packet length, or -1 on auth failure. */
static int
srtp_unprotect (const SrtpCtx * ctx, RocEntry * rocs,
 unsigned char *pkt, int len, int *out_len)
{
 int tag = ctx->auth_tag_len;
 int hdr_len;
 guint32 ssrc;
 guint16 seq;
 guint64 index;
 unsigned char mac[20];
 unsigned char roc_be[4];
 int cc, ext;
 if (len < 12 + tag)
 return -1;
 cc = pkt[0] & 0x0f;
 ext = (pkt[0] >> 4) & 1;
 hdr_len = 12 + cc * 4;
 if (ext) {
 int ext_words;
 if (len < hdr_len + 4 + tag)
 return -1;
 ext_words = (pkt[hdr_len + 2] << 8) | pkt[hdr_len + 3];
 hdr_len += 4 + ext_words * 4;
 }
 if (len < hdr_len + tag)
 return -1;
 ssrc = get32 (pkt + 8);
 seq = (guint16) ((pkt[2] << 8) | pkt[3]);
 index = roc_index (rocs, ssrc, seq);
 /* Auth: HMAC-SHA1 over header+ciphertext+ROC. */
 {
 /* Two-part HMAC via a temporary buffer. */
 int auth_len = len - tag;
 unsigned char *tmp = malloc (auth_len + 4);
 if (!tmp)
 return -1;
 memcpy (tmp, pkt, auth_len);
 put32 (roc_be, (guint32) (index >> 16));
 memcpy (tmp + auth_len, roc_be, 4);
 hmac_sha1 (ctx->auth_key, 20, tmp, auth_len + 4, mac);
 free (tmp);
 }
 if (memcmp (mac, pkt + len - tag, tag) != 0)
 return -1;
 srtp_crypt (ctx, ssrc, index, pkt + hdr_len,
 len - tag - hdr_len);
 *out_len = len - tag;
 return hdr_len;
}

/* Encrypt and authenticate an SRTCP packet.
 * pkt holds the plain RTCP (len bytes), capacity must
 * allow +4 (index) +auth tag. Returns total length. */
static int
srtcp_protect (const SrtpCtx * ctx, guint32 ssrc, guint32 index,
 unsigned char *pkt, int len)
{
 unsigned char mac[20];
 if (len < 8)
 return -1;
 if (len > 8)
 srtp_crypt (ctx, ssrc, index, pkt + 8, len - 8);
 put32 (pkt + len, 0x80000000u | (index & 0x7fffffffu));
 hmac_sha1 (ctx->auth_key, 20, pkt, len + 4, mac);
 memcpy (pkt + len + 4, mac, ctx->auth_tag_len);
 return len + 4 + ctx->auth_tag_len;
}

/* Verify/decrypt SRTCP in place; returns plain length or -1. */
static int
srtcp_unprotect (const SrtpCtx * ctx, unsigned char *pkt, int len)
{
 int tag = ctx->auth_tag_len;
 guint32 ssrc, index_word, index;
 unsigned char mac[20];
 if (len < 8 + 4 + tag)
 return -1;
 ssrc = get32 (pkt + 4);
 index_word = get32 (pkt + len - tag - 4);
 index = index_word & 0x7fffffffu;
 hmac_sha1 (ctx->auth_key, 20, pkt, len - tag, mac);
 if (memcmp (mac, pkt + len - tag, tag) != 0)
 return -1;
 if ((index_word & 0x80000000u) && len - tag - 4 > 8)
 srtp_crypt (ctx, ssrc, index, pkt + 8,
 len - tag - 4 - 8);
 return len - tag - 4;
}

/* ---------- SDP ---------- */

typedef struct {
 char ufrag[64];
 char pwd[128];
 char fingerprint[160];
 char setup[16];
 int has_video;
 int has_audio;
 int video_pt;
 int audio_pt;
 char video_mid[16];
 char audio_mid[16];
 char video_extmap[4][160];
 int video_extmap_n;
 char audio_extmap[4][160];
 int audio_extmap_n;
 guint32 video_ssrc;
 guint32 audio_ssrc;
 int first_media; /* 1 video first, 2 audio first */
 int video_mline;
 int audio_mline;
} Offer;

static void
copy_token (char *out, int cap, const char *p)
{
 int o = 0;
 while (*p && *p != ' ' && *p != '\t' && *p != '\r' &&
 *p != '\n' && o < cap - 1)
 out[o++] = *p++;
 out[o] = '\0';
}

/* Parse "candidate:..." (without a= prefix). Fills addr for
 * UDP IPv4 candidates. Returns 1 if usable. */
static int
parse_candidate (const char *s, struct sockaddr_in *addr)
{
 char buf[512];
 char *save = NULL;
 char *tok;
 int field = 0;
 char ip[64] = "";
 int port = 0;
 int udp = 0;
 strncpy (buf, s, sizeof (buf) - 1);
 buf[sizeof (buf) - 1] = '\0';
 tok = strtok_r (buf, " ", &save);
 while (tok) {
 field++;
 if (field == 3 && strcasecmp (tok, "udp") == 0)
 udp = 1;
 if (field == 5)
 strncpy (ip, tok, sizeof (ip) - 1);
 if (field == 6)
 port = atoi (tok);
 tok = strtok_r (NULL, " ", &save);
 }
 if (!udp || port <= 0 || port > 65535)
 return 0;
 memset (addr, 0, sizeof (*addr));
 addr->sin_family = AF_INET;
 addr->sin_port = htons ((unsigned short) port);
 if (inet_pton (AF_INET, ip, &addr->sin_addr) != 1)
 return 0;
 return 1;
}

static void
parse_offer (const char *sdp, Offer * o,
 IceCandidate * cands, int *cand_n)
{
 char *copy = strdup (sdp);
 char *save = NULL;
 char *line;
 int media = 0; /* 0 none, 1 video, 2 audio */
 int mline = -1;
 memset (o, 0, sizeof (*o));
 o->video_pt = 96;
 o->audio_pt = 111;
 strcpy (o->video_mid, "v");
 strcpy (o->audio_mid, "a");
 if (!copy)
 return;
 line = strtok_r (copy, "\r\n", &save);
 while (line) {
 if (strncmp (line, "m=video", 7) == 0) {
 media = 1;
 o->has_video = 1;
 mline++;
 o->video_mline = mline;
 if (!o->first_media)
 o->first_media = 1;
 } else if (strncmp (line, "m=audio", 7) == 0) {
 media = 2;
 o->has_audio = 1;
 mline++;
 o->audio_mline = mline;
 if (!o->first_media)
 o->first_media = 2;
 } else if (strncmp (line, "m=", 2) == 0) {
 media = 0;
 mline++;
 } else if (strncmp (line, "a=ice-ufrag:", 12) == 0) {
 if (!o->ufrag[0])
 copy_token (o->ufrag, sizeof (o->ufrag), line + 12);
 } else if (strncmp (line, "a=ice-pwd:", 10) == 0) {
 if (!o->pwd[0])
 copy_token (o->pwd, sizeof (o->pwd), line + 10);
 } else if (strncmp (line, "a=fingerprint:", 14) == 0) {
 if (!o->fingerprint[0]) {
 const char *p = line + 14;
 while (*p && *p != ' ')
 p++;
 while (*p == ' ')
 p++;
 strncpy (o->fingerprint, p,
 sizeof (o->fingerprint) - 1);
 }
 } else if (strncmp (line, "a=setup:", 8) == 0) {
 copy_token (o->setup, sizeof (o->setup), line + 8);
 } else if (strncmp (line, "a=mid:", 6) == 0) {
 if (media == 1)
 copy_token (o->video_mid, sizeof (o->video_mid),
 line + 6);
 else if (media == 2)
 copy_token (o->audio_mid, sizeof (o->audio_mid),
 line + 6);
 } else if (strncmp (line, "a=rtpmap:", 9) == 0) {
 int pt = atoi (line + 9);
 const char *sp = strchr (line + 9, ' ');
 if (sp && pt > 0) {
 if (strncasecmp (sp + 1, "H264/", 5) == 0)
 o->video_pt = pt;
 else if (strncasecmp (sp + 1, "opus/", 5) == 0 ||
 strncasecmp (sp + 1, "OPUS/", 5) == 0)
 o->audio_pt = pt;
 }
 } else if (strncmp (line, "a=ssrc:", 7) == 0) {
 guint32 ssrc = (guint32) strtoul (line + 7, NULL, 10);
 if (media == 1 && !o->video_ssrc)
 o->video_ssrc = ssrc;
 else if (media == 2 && !o->audio_ssrc)
 o->audio_ssrc = ssrc;
 } else if (strncmp (line, "a=extmap:", 9) == 0) {
 /* Echo without direction: offer /sendonly means
 * the sender uses it; our answer is recvonly. */
 char clean[160];
 const char *sp = strchr (line, ' ');
 const char *slash = strchr (line, '/');
 if (slash && sp && slash < sp) {
 int head = (int) (slash - line);
 snprintf (clean, sizeof (clean), "%.*s%s",
 head, line, sp);
 } else {
 strncpy (clean, line, sizeof (clean) - 1);
 clean[sizeof (clean) - 1] = '\0';
 }
 if (media == 1 && o->video_extmap_n < 4) {
 strncpy (o->video_extmap[o->video_extmap_n],
 clean, 159);
 o->video_extmap_n++;
 } else if (media == 2 && o->audio_extmap_n < 4) {
 strncpy (o->audio_extmap[o->audio_extmap_n],
 clean, 159);
 o->audio_extmap_n++;
 }
 } else if (strncmp (line, "a=candidate:", 12) == 0) {
 struct sockaddr_in addr;
 if (parse_candidate (line + 2, &addr) &&
 *cand_n < MAX_CANDIDATES) {
 int i, dup = 0;
 for (i = 0; i < *cand_n; i++) {
 if (cands[i].addr.sin_addr.s_addr ==
 addr.sin_addr.s_addr &&
 cands[i].addr.sin_port == addr.sin_port)
 dup = 1;
 }
 if (!dup) {
 memset (&cands[*cand_n], 0,
 sizeof (IceCandidate));
 cands[*cand_n].addr = addr;
 (*cand_n)++;
 }
 }
 }
 line = strtok_r (NULL, "\r\n", &save);
 }
 free (copy);
}

/* ---------- session state ---------- */

typedef struct {
 GstQpJanusSrc *self;
 Url url;
 Conn ws;
 int udp;
 char local_ip[64];
 int local_port;
 guint64 session_id;
 guint64 handle_id;
 int txn;
 int state; /* 0 create,1 attach,2 features,
 3 offer,4 connected */
 gint64 state_since_us;
 gint64 last_keepalive_us;
 gint64 last_consent_us;
 gint64 last_rr_us;
 gint64 last_remb_us;
 gint64 last_key_req_us;
 int key_req_count;
 /* ICE */
 char local_ufrag[16];
 char local_pwd[32];
 guint64 tie_breaker;
 int controlling;
 Offer offer;
 int have_offer;
 IceCandidate cands[MAX_CANDIDATES];
 int cand_n;
 struct sockaddr_in selected;
 int have_selected;
 int nominated;
 gint64 answer_sent_us;
 /* DTLS */
 SSL_CTX *dtls_ctx;
 SSL *dtls;
 BIO *rbio;
 BIO *wbio;
 EVP_PKEY *pkey;
 X509 *cert;
 char fingerprint[160];
 int dtls_started;
 int dtls_done;
 SrtpCtx srtp_recv;
 SrtpCtx srtp_send;
 RocEntry rocs[MAX_ROC];
 guint32 srtcp_index;
 guint32 our_video_ssrc;
 guint32 our_audio_ssrc;
 /* H.264 depay */
 unsigned char *au;
 int au_len;
 int au_cap;
 guint32 au_ts;
 int au_have;
 int au_key;
 int fu_active;
 guint16 video_expect_seq;
 int video_seq_init;
 guint16 video_last_seq;
 guint32 video_last_ts;
 int got_keyframe;
 gint64 last_video_us;
 /* RTP-timestamp PTS mapping (jitter smoothing) */
 int vid_pts_init;
 guint32 vid_base_ts;
 guint64 vid_base_pts;
 guint64 vid_last_pts;
 int aud_pts_init;
 guint32 aud_base_ts;
 guint64 aud_base_pts;
 guint64 aud_last_pts;
 int pts_epoch_init;
 guint64 pts_epoch;
 /* Pacer anchor: first video RTP timestamp of the session */
 int pace_anchor_valid;
 guint32 pace_ts_anchor;
 /* Opus */
 void *opus_lib;
 void *opus_dec;
 void *(*opus_create) (int, int, int *);
 int (*opus_decode) (void *, const unsigned char *, int,
 short *, int, int);
 void (*opus_destroy) (void *);
 guint16 audio_last_seq;
 int audio_seq_init;
 gint64 last_audio_us;
 int sent_events;
 int fatal_auth;
 /* WHEP */
 char whep_location[1024];
 char whep_etag[256];
 int dtls_server;
 char srflx_ip[64];
 int srflx_port;
 /* diagnostics */
 long diag_ws_msgs;
 long diag_udp_rx;
 long diag_stun_rx;
 long diag_stun_tx;
 long diag_dtls_rx;
 long diag_srtp_rx;
 long diag_srtp_fail;
 long diag_rtcp_rx;
 long diag_video_pkts;
 long diag_audio_pkts;
 long diag_au_pushed;
 long diag_au_dropped;
 long diag_au_paced_dropped;
 gint64 diag_last_summary_us;
 int diag_dtls_logged;
} Session;

static int
make_cert (Session * s)
{
 EC_KEY *ec = EC_KEY_new_by_curve_name (NID_X9_62_prime256v1);
 unsigned char digest[EVP_MAX_MD_SIZE];
 unsigned int dlen = 0;
 int i, o = 0;
 if (!ec)
 return -1;
 if (EC_KEY_generate_key (ec) != 1) {
 EC_KEY_free (ec);
 return -1;
 }
 s->pkey = EVP_PKEY_new ();
 if (!s->pkey || EVP_PKEY_assign_EC_KEY (s->pkey, ec) != 1) {
 EC_KEY_free (ec);
 return -1;
 }
 s->cert = X509_new ();
 if (!s->cert)
 return -1;
 X509_set_version (s->cert, 2);
 ASN1_INTEGER_set (X509_get_serialNumber (s->cert), 1);
 X509_gmtime_adj (X509_get_notBefore (s->cert), 0);
 X509_gmtime_adj (X509_get_notAfter (s->cert), 60 * 60 * 24 * 365);
 X509_set_pubkey (s->cert, s->pkey);
 {
 X509_NAME *name = X509_get_subject_name (s->cert);
 X509_NAME_add_entry_by_txt (name, "CN", MBSTRING_ASC,
 (const unsigned char *) "qpjanussrc", -1, -1, 0);
 X509_set_issuer_name (s->cert, name);
 }
 if (X509_sign (s->cert, s->pkey, EVP_sha256 ()) == 0)
 return -1;
 if (X509_digest (s->cert, EVP_sha256 (), digest, &dlen) != 1)
 return -1;
 for (i = 0; i < (int) dlen; i++) {
 o += snprintf (s->fingerprint + o,
 sizeof (s->fingerprint) - o, "%s%02X",
 i ? ":" : "", digest[i]);
 }
 return 0;
}

static void
free_dtls (Session * s)
{
 if (s->dtls) {
 SSL_free (s->dtls);
 s->dtls = NULL;
 s->rbio = s->wbio = NULL;
 }
 if (s->dtls_ctx) {
 SSL_CTX_free (s->dtls_ctx);
 s->dtls_ctx = NULL;
 }
 if (s->cert) {
 X509_free (s->cert);
 s->cert = NULL;
 }
 if (s->pkey) {
 EVP_PKEY_free (s->pkey);
 s->pkey = NULL;
 }
 s->dtls_started = 0;
 s->dtls_done = 0;
 s->srtp_recv.ready = 0;
 s->srtp_send.ready = 0;
}

static int
dtls_start (Session * s)
{
 s->dtls_ctx = SSL_CTX_new (s->dtls_server ?
 DTLS_server_method () : DTLS_client_method ());
 if (!s->dtls_ctx)
 return -1;
 /* Server role must request the peer certificate so the
 * fingerprint can be checked; verification itself is
 * the fingerprint comparison, not CA validation. */
 SSL_CTX_set_verify (s->dtls_ctx,
 s->dtls_server ? SSL_VERIFY_PEER : SSL_VERIFY_NONE,
 NULL);
 SSL_CTX_set_min_proto_version (s->dtls_ctx, DTLS1_2_VERSION);
 SSL_CTX_set_max_proto_version (s->dtls_ctx, DTLS1_2_VERSION);
 if (SSL_CTX_use_certificate (s->dtls_ctx, s->cert) != 1)
 return -1;
 if (SSL_CTX_use_PrivateKey (s->dtls_ctx, s->pkey) != 1)
 return -1;
 if (SSL_CTX_set_tlsext_use_srtp (s->dtls_ctx,
 "SRTP_AES128_CM_SHA1_80:SRTP_AES128_CM_SHA1_32") != 0)
 return -1;
 s->dtls = SSL_new (s->dtls_ctx);
 if (!s->dtls)
 return -1;
 s->rbio = BIO_new (BIO_s_mem ());
 s->wbio = BIO_new (BIO_s_mem ());
 BIO_set_mem_eof_return (s->rbio, -1);
 BIO_set_mem_eof_return (s->wbio, -1);
 SSL_set_bio (s->dtls, s->rbio, s->wbio);
 SSL_set_mtu (s->dtls, 1200);
 if (s->dtls_server)
 SSL_set_accept_state (s->dtls);
 else
 SSL_set_connect_state (s->dtls);
 s->dtls_started = 1;
 dlog ("dtls start selected=%s:%d nominated=%d",
 inet_ntoa (s->selected.sin_addr),
 ntohs (s->selected.sin_port), s->nominated);
 return 0;
}

/* Drain DTLS output BIO to the selected UDP peer. */
static void
dtls_flush (Session * s)
{
 unsigned char buf[4096];
 int r;
 if (!s->dtls || !s->have_selected)
 return;
 while ((r = BIO_read (s->wbio, buf, sizeof (buf))) > 0) {
 sendto (s->udp, buf, r, 0,
 (struct sockaddr *) &s->selected, sizeof (s->selected));
 }
}

/* Drive handshake; returns 1 done, 0 in progress, -1 error. */
static int
dtls_drive (Session * s)
{
 int r;
 if (!s->dtls)
 return -1;
 if (s->dtls_done)
 return 1;
 r = SSL_do_handshake (s->dtls);
 dtls_flush (s);
 if (r == 1) {
 /* Verify fingerprint against SDP offer. */
 /* SSL_get_peer_certificate was renamed in OpenSSL
 * 3.0; the cert chain API exists in both 1.1 and
 * 3.0 and its first entry is the peer leaf. */
 STACK_OF (X509) *chain = SSL_get_peer_cert_chain (s->dtls);
 X509 *peer = chain ? sk_X509_value (chain, 0) : NULL;
 unsigned char digest[EVP_MAX_MD_SIZE];
 unsigned int dlen = 0;
 char fp[160];
 int i, o = 0;
 const SRTP_PROTECTION_PROFILE *prof;
 unsigned char material[60];
 int tag_len;
 if (!peer) {
 dlog ("dtls done but no peer cert");
 return -1;
 }
 if (X509_digest (peer, EVP_sha256 (), digest, &dlen) != 1)
 return -1;
 for (i = 0; i < (int) dlen; i++)
 o += snprintf (fp + o, sizeof (fp) - o, "%s%02X",
 i ? ":" : "", digest[i]);
 if (s->offer.fingerprint[0] &&
 strcasecmp (fp, s->offer.fingerprint) != 0) {
 dlog ("dtls fingerprint MISMATCH");
 return -1;
 }
 prof = SSL_get_selected_srtp_profile (s->dtls);
 if (!prof) {
 dlog ("dtls done but no srtp profile");
 return -1;
 }
 if (strcmp (prof->name, "SRTP_AES128_CM_SHA1_80") == 0)
 tag_len = 10;
 else if (strcmp (prof->name, "SRTP_AES128_CM_SHA1_32") == 0)
 tag_len = 4;
 else
 return -1;
 if (SSL_export_keying_material (s->dtls, material,
 sizeof (material), "EXTRACTOR-dtls_srtp", 19,
 NULL, 0, 0) != 1)
 return -1;
 /* client key, server key, client salt, server salt.
 * DTLS client receives with server keys; DTLS
 * server (WHEP answer setup:active) the reverse. */
 if (s->dtls_server) {
 srtp_derive (material, material + 32,
 tag_len, &s->srtp_recv);
 srtp_derive (material + 16, material + 32 + 14,
 tag_len, &s->srtp_send);
 } else {
 srtp_derive (material + 16, material + 32 + 14,
 tag_len, &s->srtp_recv);
 srtp_derive (material, material + 32,
 tag_len, &s->srtp_send);
 }
 memset (material, 0, sizeof (material));
 s->dtls_done = 1;
 dlog ("dtls done profile=%s tag=%d", prof->name, tag_len);
 return 1;
 }
 {
 int e = SSL_get_error (s->dtls, r);
 if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE)
 return 0;
 dlog ("dtls handshake error ssl_err=%d r=%d", e, r);
 ERR_clear_error ();
 return -1;
 }
}

/* ---------- Opus (dlopen) ---------- */

static void
opus_open (Session * s)
{
 static const char *paths[] = {
 "libopus.so.0",
 "/userdata/musegadget-bundle/musegadget-voice/lib/libopus.so.0",
 "/usr/lib/libopus.so.0",
 NULL
 };
 int i, err = 0;
 for (i = 0; paths[i] && !s->opus_lib; i++)
 s->opus_lib = dlopen (paths[i], RTLD_NOW);
 if (!s->opus_lib)
 return;
 s->opus_create = dlsym (s->opus_lib, "opus_decoder_create");
 s->opus_decode = dlsym (s->opus_lib, "opus_decode");
 s->opus_destroy = dlsym (s->opus_lib, "opus_decoder_destroy");
 if (s->opus_create && s->opus_decode)
 s->opus_dec = s->opus_create (48000, 2, &err);
}

static void
opus_close (Session * s)
{
 if (s->opus_dec && s->opus_destroy)
 s->opus_destroy (s->opus_dec);
 s->opus_dec = NULL;
 if (s->opus_lib)
 dlclose (s->opus_lib);
 s->opus_lib = NULL;
}

/* ---------- pad output ---------- */

static void
send_events (Session * s)
{
 GstCaps *caps;
 GstSegment segment;
 if (s->sent_events)
 return;
 caps = gst_caps_new_simple ("video/x-h264",
 "stream-format", G_TYPE_STRING, "byte-stream",
 "alignment", G_TYPE_STRING, "au", NULL);
 gst_pad_push_event (s->self->video_pad, gst_event_new_caps (caps));
 gst_caps_unref (caps);
 caps = gst_caps_new_simple ("audio/x-raw",
 "format", G_TYPE_STRING, "S16LE",
 "rate", G_TYPE_INT, 48000,
 "channels", G_TYPE_INT, 2,
 "layout", G_TYPE_STRING, "interleaved", NULL);
 gst_pad_push_event (s->self->audio_pad, gst_event_new_caps (caps));
 gst_caps_unref (caps);
 gst_segment_init (&segment, GST_FORMAT_TIME);
 gst_pad_push_event (s->self->video_pad,
 gst_event_new_segment (&segment));
 gst_segment_init (&segment, GST_FORMAT_TIME);
 gst_pad_push_event (s->self->audio_pad,
 gst_event_new_segment (&segment));
 s->sent_events = 1;
 /* Initial silence so alsasink can preroll. */
 {
 GstBuffer *buf = gst_buffer_new_allocate (NULL, 48000 / 50 * 4,
 NULL);
 GstMapInfo map;
 if (gst_buffer_map (buf, &map, GST_MAP_WRITE)) {
 memset (map.data, 0, map.size);
 gst_buffer_unmap (buf, &map);
 }
 GST_BUFFER_PTS (buf) = 0;
 GST_BUFFER_DURATION (buf) = 20 * GST_MSECOND;
 gst_pad_push (s->self->audio_pad, buf);
 }
}

static GstClockTime
pts_now (Session * s)
{
 gint64 d = now_us () - s->self->start_us;
 if (d < 0)
 d = 0;
 return (GstClockTime) (d * 1000);
}

/* Map an RTP timestamp to a smooth Gst PTS. Arrival-time
 * PTS (the old behaviour) passed network jitter straight
 * to the sinks, making playback choppy even at a steady
 * 30fps. Advance strictly by RTP timestamp from a common
 * zero epoch (sinks run sync=false, so no jitter offset
 * is added; measured cleanup). Re-anchor only on
 * large drift (>500ms behind arrival or >1s ahead), e.g.
 * after a stall or an encoder clock jump.
 * PTS must start near zero, NOT at elapsed-since-worker-
 * start: the sinks' running time starts at zero when the
 * pipeline reaches PLAYING (after Janus connect + preroll,
 * seconds later), and alsasink provides the pipeline clock,
 * which only advances while audio plays. Elapsed-based PTS
 * therefore sat seconds in the future of a clock that
 * could never advance to reach it, freezing the picture
 * on one frame while AU/audio kept arriving at 30fps
 * (real KVM-over-IP device; fakesink mock counts hid it
 * because they did not sync to the audio clock).
 * Anchor a common epoch at the first media packet of
 * either stream so audio/video keep their relative
 * offset and both start near zero. */
static GstClockTime
rtp_pts (Session * s, guint32 ts, guint32 rate,
 int *init, guint32 *base_ts, guint64 *base_pts,
 guint64 *last_pts)
{
 GstClockTime now = pts_now (s);
 GstClockTime target;
 if (!s->pts_epoch_init) {
 s->pts_epoch_init = 1;
 s->pts_epoch = now;
 }
 target = now - s->pts_epoch;
 gint64 delta, pts;
 if (!*init) {
 *init = 1;
 *base_ts = ts;
 *base_pts = target;
 *last_pts = target;
 dlog ("pts init rate=%u first_pts_ms=%llu",
 rate, (unsigned long long) (target / GST_MSECOND));
 return target;
 }
 delta = (gint64) (gint32) (ts - *base_ts);
 pts = (gint64) *base_pts +
 delta * (gint64) GST_SECOND / (gint64) rate;
 if (pts + 500 * (gint64) GST_MSECOND < (gint64) target ||
 pts > (gint64) target + (gint64) GST_SECOND) {
 *base_ts = ts;
 *base_pts = target;
 pts = (gint64) target;
 dlog ("pts reanchor rate=%u pts_ms=%llu",
 rate, (unsigned long long) (target / GST_MSECOND));
 }
 if (pts < (gint64) *last_pts)
 pts = (gint64) *last_pts;
 *last_pts = (guint64) pts;
 return (GstClockTime) pts;
}

static void
au_append_nal (Session * s, const unsigned char *nal, int len)
{
 static const unsigned char sc[4] = { 0, 0, 0, 1 };
 if (len <= 0)
 return;
 if (s->au_len + 4 + len > s->au_cap) {
 s->au_cap = (s->au_len + 4 + len) * 2 + 4096;
 s->au = realloc (s->au, s->au_cap);
 if (!s->au) {
 s->au_len = s->au_cap = 0;
 return;
 }
 }
 memcpy (s->au + s->au_len, sc, 4);
 s->au_len += 4;
 memcpy (s->au + s->au_len, nal, len);
 s->au_len += len;
 {
 int type = nal[0] & 0x1f;
 if (type == 5 || type == 7)
 s->au_key = 1;
 }
}

/* WHEP only: hold the video back until the media clock says it
 * is time to show it. The sinks run with sync=false, so the
 * picture advances at the rate the buffers are handed over and
 * not at the rate of the RTP timestamps. A WHEP server delivers
 * the frames of a second in a few bursts, so without this the
 * picture plays back as fast forward inside a burst and freezes
 * in front of it. The KVM-over-IP WebRTC path is left untouched: it
 * is paced by the same arrival rate as before.
 *
 * Returns 1 when the AU may be pushed, 0 when it has to be
 * skipped: a stream that is more than PACE_HARD_LAG_US behind
 * the wall clock moves its media forward to the next key frame,
 * so that the picture catches up with the audio (which is played
 * by a real time device) instead of running away from it. */
static int
janus_pace_wait (Session * s)
{
 GstQpJanusSrc *self = s->self;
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

static void
au_flush (Session * s)
{
 GstBuffer *buf;
 GstMapInfo map;
 if (!s->au_have || s->au_len <= 0) {
 s->au_len = 0;
 s->au_have = 0;
 s->au_key = 0;
 return;
 }
 s->last_video_us = now_us ();
 if (!s->got_keyframe && !s->au_key) {
 /* Decoder cannot use frames before the first
 * keyframe, and pushing them can block this worker
 * thread in a full downstream queue during preroll,
 * freezing signaling/ICE/DTLS/media reception.
 * Drop until a keyframe arrives. */
 if (s->diag_au_dropped == 0)
 dlog ("dropping non-key AU bytes=%d until keyframe",
 s->au_len);
 s->diag_au_dropped++;
 s->au_len = 0;
 s->au_have = 0;
 s->au_key = 0;
 return;
 }
 buf = gst_buffer_new_allocate (NULL, s->au_len, NULL);
 if (gst_buffer_map (buf, &map, GST_MAP_WRITE)) {
 memcpy (map.data, s->au, s->au_len);
 gst_buffer_unmap (buf, &map);
 }
 GST_BUFFER_PTS (buf) = rtp_pts (s, s->au_ts, 90000,
 &s->vid_pts_init, &s->vid_base_ts,
 &s->vid_base_pts, &s->vid_last_pts);
 GST_BUFFER_DTS (buf) = GST_BUFFER_PTS (buf);
 if (!s->au_key)
 GST_BUFFER_FLAG_SET (buf, GST_BUFFER_FLAG_DELTA_UNIT);
 else
 s->got_keyframe = 1;
 if (s->url.whep && !janus_pace_wait (s)) {
 /* The media is too far behind: the picture is moved
 * forward to the next key frame. */
 s->au_len = 0;
 s->au_have = 0;
 s->au_key = 0;
 s->diag_au_paced_dropped++;
 return;
 }
 gst_pad_push (s->self->video_pad, buf);
 if (s->diag_au_pushed == 0)
 dlog ("first video AU pushed bytes=%d key=%d",
 s->au_len, s->au_key);
 s->diag_au_pushed++;
 s->au_len = 0;
 s->au_have = 0;
 s->au_key = 0;
 s->last_video_us = now_us ();
}

/* Forward declarations for keyframe requests. */
static void janus_send_key_required (Session * s);
static void send_rtcp_pli (Session * s);

static void
request_keyframe (Session * s, int force)
{
 gint64 now = now_us ();
 if (!force && now - s->last_key_req_us < 2000000)
 return;
 s->last_key_req_us = now;
 s->key_req_count++;
 janus_send_key_required (s);
 send_rtcp_pli (s);
}

/* H.264 RTP depacketization (single NAL, STAP-A, FU-A). */
static void
h264_rtp (Session * s, const unsigned char *pkt, int len,
 int hdr_len)
{
 int marker = (pkt[1] >> 7) & 1;
 guint16 seq = (guint16) ((pkt[2] << 8) | pkt[3]);
 guint32 ts = get32 (pkt + 4);
 const unsigned char *p = pkt + hdr_len;
 int plen = len - hdr_len;
 int nal_type;
 if (plen <= 0)
 return;
 if (s->video_seq_init) {
 guint16 expect = (guint16) (s->video_last_seq + 1);
 if (seq != expect && seq != s->video_last_seq) {
 s->fu_active = 0;
 request_keyframe (s, 0);
 }
 }
 s->video_seq_init = 1;
 s->video_last_seq = seq;
 if (s->au_have && ts != s->au_ts)
 au_flush (s);
 if (!s->au_have) {
 s->au_have = 1;
 s->au_ts = ts;
 s->au_len = 0;
 s->au_key = 0;
 }
 nal_type = p[0] & 0x1f;
 if (nal_type >= 1 && nal_type <= 23) {
 au_append_nal (s, p, plen);
 } else if (nal_type == 24) { /* STAP-A */
 int pos = 1;
 while (pos + 2 <= plen) {
 int n = (p[pos] << 8) | p[pos + 1];
 pos += 2;
 if (n <= 0 || pos + n > plen)
 break;
 au_append_nal (s, p + pos, n);
 pos += n;
 }
 } else if (nal_type == 28 && plen >= 2) { /* FU-A */
 int start = (p[1] >> 7) & 1;
 int end = (p[1] >> 6) & 1;
 if (start) {
 unsigned char hdr = (p[0] & 0xe0) | (p[1] & 0x1f);
 /* Append header as a 1-byte NAL start, then
 * following fragments extend the same NAL:
 * emulate by appending header + payload as one
 * NAL and remembering fu_active so continuation
 * payloads are appended without a start code. */
 if (s->au_len + 4 + 1 + plen - 2 > s->au_cap) {
 s->au_cap = (s->au_len + plen + 4096) * 2;
 s->au = realloc (s->au, s->au_cap);
 }
 if (s->au) {
 static const unsigned char sc[4] = { 0, 0, 0, 1 };
 memcpy (s->au + s->au_len, sc, 4);
 s->au_len += 4;
 s->au[s->au_len++] = hdr;
 memcpy (s->au + s->au_len, p + 2, plen - 2);
 s->au_len += plen - 2;
 if ((hdr & 0x1f) == 5 || (hdr & 0x1f) == 7)
 s->au_key = 1;
 }
 s->fu_active = !end;
 } else if (s->fu_active) {
 if (s->au_len + plen - 2 > s->au_cap) {
 s->au_cap = (s->au_len + plen + 4096) * 2;
 s->au = realloc (s->au, s->au_cap);
 }
 if (s->au) {
 memcpy (s->au + s->au_len, p + 2, plen - 2);
 s->au_len += plen - 2;
 }
 if (end)
 s->fu_active = 0;
 }
 }
 /* Other types (STAP-B, MTAP, FU-B) are not used by
 * uStreamer packetization-mode=1; ignore. */
 if (marker) {
 s->fu_active = 0;
 au_flush (s);
 }
}

static void
opus_rtp (Session * s, const unsigned char *pkt, int len,
 int hdr_len)
{
 const unsigned char *p = pkt + hdr_len;
 int plen = len - hdr_len;
 short pcm[5760 * 2];
 int frames;
 GstBuffer *buf;
 GstMapInfo map;
 if (plen <= 0 || !s->opus_dec)
 return;
 frames = s->opus_decode (s->opus_dec, p, plen, pcm, 5760, 0);
 if (frames <= 0)
 return;
 buf = gst_buffer_new_allocate (NULL, frames * 2 * 2, NULL);
 if (gst_buffer_map (buf, &map, GST_MAP_WRITE)) {
 memcpy (map.data, pcm, frames * 4);
 gst_buffer_unmap (buf, &map);
 }
 GST_BUFFER_PTS (buf) = rtp_pts (s, get32 (pkt + 4), 48000,
 &s->aud_pts_init, &s->aud_base_ts,
 &s->aud_base_pts, &s->aud_last_pts);
 GST_BUFFER_DURATION (buf) =
 (GstClockTime) frames * GST_SECOND / 48000;
 gst_pad_push (s->self->audio_pad, buf);
 s->last_audio_us = now_us ();
}

/* ---------- Janus signaling ---------- */

static int
janus_send_json (Session * s, const char *json)
{
 return ws_send (&s->ws, 1, (const unsigned char *) json,
 (int) strlen (json));
}

static void
next_txn (Session * s, char *out, int cap)
{
 snprintf (out, cap, "qp%d", ++s->txn);
}

static void
janus_send_create (Session * s)
{
 char txn[32], msg[256];
 next_txn (s, txn, sizeof (txn));
 snprintf (msg, sizeof (msg),
 "{\"janus\":\"create\",\"transaction\":\"%s\"}", txn);
 dlog ("send create");
 janus_send_json (s, msg);
}

static void
janus_send_attach (Session * s)
{
 char txn[32], msg[512];
 char opaque[32];
 rand_token (opaque, 12);
 next_txn (s, txn, sizeof (txn));
 snprintf (msg, sizeof (msg),
 "{\"janus\":\"attach\",\"plugin\":\"janus.plugin.ustreamer\","
 "\"opaque_id\":\"oid-%s\",\"transaction\":\"%s\","
 "\"session_id\":%" G_GUINT64_FORMAT "}",
 opaque, txn, s->session_id);
 dlog ("send attach plugin=janus.plugin.ustreamer");
 janus_send_json (s, msg);
}

static void
janus_send_message (Session * s, const char *body_json,
 const char *jsep_json)
{
 char txn[32];
 char *msg;
 int cap = 1024 + (int) strlen (body_json) +
 (jsep_json ? (int) strlen (jsep_json) : 0);
 next_txn (s, txn, sizeof (txn));
 msg = malloc (cap);
 if (!msg)
 return;
 if (jsep_json) {
 snprintf (msg, cap,
 "{\"janus\":\"message\",\"body\":%s,\"jsep\":%s,"
 "\"transaction\":\"%s\",\"session_id\":%" G_GUINT64_FORMAT
 ",\"handle_id\":%" G_GUINT64_FORMAT "}",
 body_json, jsep_json, txn, s->session_id, s->handle_id);
 } else {
 snprintf (msg, cap,
 "{\"janus\":\"message\",\"body\":%s,"
 "\"transaction\":\"%s\",\"session_id\":%" G_GUINT64_FORMAT
 ",\"handle_id\":%" G_GUINT64_FORMAT "}",
 body_json, txn, s->session_id, s->handle_id);
 }
 {
 char req[48] = "?";
 json_get_string (body_json, "request", req, sizeof (req));
 dlog ("send message request=%s jsep=%s", req,
 jsep_json ? "answer" : "none");
 }
 janus_send_json (s, msg);
 free (msg);
}

static void
janus_send_key_required (Session * s)
{
 if (!s->session_id || !s->handle_id)
 return;
 janus_send_message (s, "{\"request\":\"key_required\"}", NULL);
}

static void
janus_send_keepalive (Session * s)
{
 char txn[32], msg[256];
 if (!s->session_id)
 return;
 next_txn (s, txn, sizeof (txn));
 snprintf (msg, sizeof (msg),
 "{\"janus\":\"keepalive\",\"transaction\":\"%s\","
 "\"session_id\":%" G_GUINT64_FORMAT "}", txn, s->session_id);
 janus_send_json (s, msg);
 s->last_keepalive_us = now_us ();
}

static void
janus_send_trickle (Session * s)
{
 char txn[32], msg[1024];
 const char *mid = s->offer.has_video ? s->offer.video_mid
 : s->offer.audio_mid;
 int mline = s->offer.has_video ? s->offer.video_mline : 0;
 next_txn (s, txn, sizeof (txn));
 snprintf (msg, sizeof (msg),
 "{\"janus\":\"trickle\",\"candidate\":{"
 "\"candidate\":\"candidate:1 1 udp 2130706431 %s %d typ host\","
 "\"sdpMid\":\"%s\",\"sdpMLineIndex\":%d},"
 "\"transaction\":\"%s\",\"session_id\":%" G_GUINT64_FORMAT
 ",\"handle_id\":%" G_GUINT64_FORMAT "}",
 s->local_ip, s->local_port, mid, mline, txn,
 s->session_id, s->handle_id);
 dlog ("send trickle host=%s:%d mid=%s mline=%d",
 s->local_ip, s->local_port, mid, mline);
 janus_send_json (s, msg);
 next_txn (s, txn, sizeof (txn));
 snprintf (msg, sizeof (msg),
 "{\"janus\":\"trickle\",\"candidate\":{\"completed\":true},"
 "\"transaction\":\"%s\",\"session_id\":%" G_GUINT64_FORMAT
 ",\"handle_id\":%" G_GUINT64_FORMAT "}",
 txn, s->session_id, s->handle_id);
 janus_send_json (s, msg);
}

/* Build the SDP answer mirroring the offer m-sections.
 * The m-line order must match the offer exactly; Janus
 * offers audio first in some versions. */
static int
answer_video (Session * s, char *sdp, int o)
{
 Offer *of = &s->offer;
 int i;
 o += snprintf (sdp + o, 8192 - o,
 "m=video 9 UDP/TLS/RTP/SAVPF %d\r\n"
 "c=IN IP4 0.0.0.0\r\n",
 of->video_pt);
 if (s->self->max_bitrate_kbps > 0)
 o += snprintf (sdp + o, 8192 - o, "b=AS:%d\r\n",
 s->self->max_bitrate_kbps);
 o += snprintf (sdp + o, 8192 - o,
 "a=rtcp:9 IN IP4 0.0.0.0\r\n"
 "a=candidate:1 1 udp 2130706431 %s %d typ host\r\n"
 "a=ice-ufrag:%s\r\n"
 "a=ice-pwd:%s\r\n"
 "a=ice-options:trickle\r\n"
 "a=fingerprint:sha-256 %s\r\n"
 "a=setup:active\r\n"
 "a=mid:%s\r\n",
 s->local_ip, s->local_port,
 s->local_ufrag, s->local_pwd, s->fingerprint,
 of->video_mid);
 for (i = 0; i < of->video_extmap_n; i++)
 o += snprintf (sdp + o, 8192 - o, "%s\r\n",
 of->video_extmap[i]);
 o += snprintf (sdp + o, 8192 - o,
 "a=recvonly\r\n"
 "a=rtcp-mux\r\n"
 "a=rtcp-rsize\r\n"
 "a=rtpmap:%d H264/90000\r\n"
 "a=rtcp-fb:%d ccm fir\r\n"
 "a=rtcp-fb:%d nack\r\n"
 "a=rtcp-fb:%d nack pli\r\n"
 "a=fmtp:%d profile-level-id=42e01f;"
 "packetization-mode=1\r\n"
 "a=msid:video v\r\n"
 "a=ssrc:%u cname:qpjanussrc\r\n"
 "a=end-of-candidates\r\n",
 of->video_pt, of->video_pt, of->video_pt,
 of->video_pt, of->video_pt,
 s->our_video_ssrc);
 if (s->self->max_bitrate_kbps > 0)
 o += snprintf (sdp + o, 8192 - o,
 "a=rtcp-fb:%d goog-remb\r\n", of->video_pt);
 return o;
}

static int
answer_audio (Session * s, char *sdp, int o)
{
 Offer *of = &s->offer;
 int i;
 o += snprintf (sdp + o, 8192 - o,
 "m=audio 9 UDP/TLS/RTP/SAVPF %d\r\n"
 "c=IN IP4 0.0.0.0\r\n"
 "a=rtcp:9 IN IP4 0.0.0.0\r\n"
 "a=candidate:1 1 udp 2130706431 %s %d typ host\r\n"
 "a=ice-ufrag:%s\r\n"
 "a=ice-pwd:%s\r\n"
 "a=ice-options:trickle\r\n"
 "a=fingerprint:sha-256 %s\r\n"
 "a=setup:active\r\n"
 "a=mid:%s\r\n",
 of->audio_pt, s->local_ip, s->local_port,
 s->local_ufrag, s->local_pwd, s->fingerprint,
 of->audio_mid);
 for (i = 0; i < of->audio_extmap_n; i++)
 o += snprintf (sdp + o, 8192 - o, "%s\r\n",
 of->audio_extmap[i]);
 o += snprintf (sdp + o, 8192 - o,
 "a=recvonly\r\n"
 "a=rtcp-mux\r\n"
 "a=rtcp-rsize\r\n"
 "a=rtpmap:%d opus/48000/2\r\n"
 "a=fmtp:%d minptime=10;useinbandfec=1;"
 "stereo=1;sprop-stereo=1\r\n"
 "a=msid:audio a\r\n"
 "a=ssrc:%u cname:qpjanussrc\r\n"
 "a=end-of-candidates\r\n",
 of->audio_pt, of->audio_pt, s->our_audio_ssrc);
 return o;
}

static char *
build_answer (Session * s)
{
 char *sdp = malloc (8192);
 int o = 0;
 Offer *of = &s->offer;
 unsigned char raw[4];
 guint32 sess;
 if (!sdp)
 return NULL;
 rand_bytes (raw, 4);
 sess = get32 (raw) & 0x7fffffffu;
 o += snprintf (sdp + o, 8192 - o,
 "v=0\r\n"
 "o=- %u 2 IN IP4 127.0.0.1\r\n"
 "s=-\r\n"
 "t=0 0\r\n", sess);
 if (of->has_video && of->has_audio) {
 if (of->first_media == 2)
 o += snprintf (sdp + o, 8192 - o,
 "a=group:BUNDLE %s %s\r\n",
 of->audio_mid, of->video_mid);
 else
 o += snprintf (sdp + o, 8192 - o,
 "a=group:BUNDLE %s %s\r\n",
 of->video_mid, of->audio_mid);
 }
 o += snprintf (sdp + o, 8192 - o,
 "a=msid-semantic: WMS *\r\n");
 if (of->first_media == 2) {
 if (of->has_audio)
 o = answer_audio (s, sdp, o);
 if (of->has_video)
 o = answer_video (s, sdp, o);
 } else {
 if (of->has_video)
 o = answer_video (s, sdp, o);
 if (of->has_audio)
 o = answer_audio (s, sdp, o);
 }
 return sdp;
}

/* ---------- ICE checks ---------- */

static void
ice_send_check (Session * s, IceCandidate * cand, int consent)
{
 unsigned char msg[1024];
 int len = 20;
 char username[160];
 unsigned char tb[8];
 int i;
 memset (msg, 0, sizeof (msg));
 put16 (msg, 0x0001); /* binding request */
 put32 (msg + 4, STUN_MAGIC);
 rand_bytes (cand->txn, 12);
 memcpy (msg + 8, cand->txn, 12);
 snprintf (username, sizeof (username), "%s:%s",
 s->offer.ufrag, s->local_ufrag);
 len = stun_attr (msg, len, 0x0006,
 (const unsigned char *) username, (int) strlen (username));
 if (s->controlling) {
 for (i = 0; i < 8; i++)
 tb[i] = (unsigned char) (s->tie_breaker >> (56 - i * 8));
 len = stun_attr (msg, len, 0x802a, tb, 8);
 if (!consent)
 len = stun_attr (msg, len, 0x0025, NULL, 0);
 } else {
 for (i = 0; i < 8; i++)
 tb[i] = (unsigned char) (s->tie_breaker >> (56 - i * 8));
 len = stun_attr (msg, len, 0x8029, tb, 8);
 }
 {
 unsigned char prio[4];
 put32 (prio, consent ? 2130706431u : 1862270975u);
 len = stun_attr (msg, len, 0x0024, prio, 4);
 }
 len = stun_finish (msg, len, s->offer.pwd);
 sendto (s->udp, msg, len, 0,
 (struct sockaddr *) &cand->addr, sizeof (cand->addr));
 cand->last_check_us = now_us ();
 s->diag_stun_tx++;
 if (s->diag_stun_tx <= 4 || consent)
 dlog ("ice check tx to=%s:%d controlling=%d consent=%d",
 inet_ntoa (cand->addr.sin_addr),
 ntohs (cand->addr.sin_port), s->controlling, consent);
}

static void
ice_respond (Session * s, const unsigned char *req, int reqlen,
 struct sockaddr_in *from, int error_code)
{
 unsigned char msg[1024];
 int len = 20;
 put16 (msg, (unsigned) (error_code ? 0x0111 : 0x0101));
 put32 (msg + 4, STUN_MAGIC);
 memcpy (msg + 8, req + 8, 12);
 if (error_code) {
 unsigned char ec[8];
 const char *reason = error_code == 487 ?
 "Role Conflict" : "Unauthorized";
 int rl = (int) strlen (reason);
 memset (ec, 0, sizeof (ec));
 ec[2] = (unsigned char) (error_code / 100);
 ec[3] = (unsigned char) (error_code % 100);
 memcpy (ec + 4, reason, rl < 4 ? rl : 4);
 len = stun_attr (msg, len, 0x0009, ec, 4 + (rl < 4 ? rl : 4));
 } else {
 unsigned char xma[8];
 guint32 ip = ntohl (from->sin_addr.s_addr);
 unsigned port = ntohs (from->sin_port);
 memset (xma, 0, sizeof (xma));
 xma[1] = 0x01;
 put16 (xma + 2, (unsigned) (port ^ (STUN_MAGIC >> 16)));
 put32 (xma + 4, ip ^ STUN_MAGIC);
 len = stun_attr (msg, len, 0x0020, xma, 8);
 }
 len = stun_finish (msg, len, s->local_pwd);
 sendto (s->udp, msg, len, 0,
 (struct sockaddr *) from, sizeof (*from));
 (void) reqlen;
}

/* ---------- RTCP ---------- */

static void
send_rtcp (Session * s, unsigned char *pkt, int len)
{
 unsigned char buf[512];
 int total;
 if (!s->dtls_done || !s->have_selected || len > 400)
 return;
 memcpy (buf, pkt, len);
 total = srtcp_protect (&s->srtp_send, s->our_video_ssrc,
 ++s->srtcp_index, buf, len);
 if (total > 0)
 sendto (s->udp, buf, total, 0,
 (struct sockaddr *) &s->selected, sizeof (s->selected));
}

static void
send_rtcp_pli (Session * s)
{
 unsigned char pkt[12];
 if (!s->offer.video_ssrc)
 return;
 pkt[0] = 0x81; /* V=2, FMT=1 (PLI) */
 pkt[1] = 206; /* PSFB */
 put16 (pkt + 2, 2);
 put32 (pkt + 4, s->our_video_ssrc);
 put32 (pkt + 8, s->offer.video_ssrc);
 send_rtcp (s, pkt, 12);
}

static void
send_rtcp_rr (Session * s)
{
 unsigned char pkt[64];
 int blocks = 0;
 int len;
 pkt[1] = 201; /* RR */
 put32 (pkt + 4, s->our_video_ssrc);
 len = 8;
 if (s->offer.video_ssrc) {
 memset (pkt + len, 0, 24);
 put32 (pkt + len, s->offer.video_ssrc);
 put32 (pkt + len + 8,
 ((guint32) 0 << 16) | s->video_last_seq);
 len += 24;
 blocks++;
 }
 if (s->offer.audio_ssrc) {
 memset (pkt + len, 0, 24);
 put32 (pkt + len, s->offer.audio_ssrc);
 put32 (pkt + len + 8,
 ((guint32) 0 << 16) | s->audio_last_seq);
 len += 24;
 blocks++;
 }
 pkt[0] = (unsigned char) (0x80 | blocks);
 put16 (pkt + 2, (unsigned) (len / 4 - 1));
 send_rtcp (s, pkt, len);
 s->last_rr_us = now_us ();
}

/* RTCP REMB (PSFB FMT=15) receiver bitrate cap, only when
 * max-bitrate-kbps is set. Sent every second from the main
 * loop and once when DTLS completes. */
static void
send_rtcp_remb (Session * s)
{
 unsigned char pkt[24];
 guint32 bps, mantissa;
 int exp = 0;
 if (s->self->max_bitrate_kbps <= 0 || !s->offer.video_ssrc)
 return;
 bps = (guint32) s->self->max_bitrate_kbps * 1000u;
 mantissa = bps;
 while (mantissa > 0x3ffffu) {
 mantissa >>= 1;
 exp++;
 }
 pkt[0] = 0x8f; /* V=2, FMT=15 (REMB) */
 pkt[1] = 206; /* PSFB */
 put16 (pkt + 2, 5);
 put32 (pkt + 4, s->our_video_ssrc);
 put32 (pkt + 8, s->offer.video_ssrc);
 memcpy (pkt + 12, "REMB", 4);
 put32 (pkt + 16, (1u << 24) | ((guint32) exp << 18)
 | mantissa);
 put32 (pkt + 20, s->offer.video_ssrc);
 send_rtcp (s, pkt, 24);
 s->last_remb_us = now_us ();
}

/* ---------- UDP demux ---------- */

static void
handle_stun (Session * s, unsigned char *pkt, int len,
 struct sockaddr_in *from)
{
 int type = (pkt[0] << 8) | pkt[1];
 s->diag_stun_rx++;
 if (s->diag_stun_rx <= 8)
 dlog ("stun rx type=0x%04x from=%s:%d len=%d", type,
 inet_ntoa (from->sin_addr), ntohs (from->sin_port),
 len);
 if (type == 0x0001) { /* binding request */
 int vlen = 0;
 const unsigned char *use =
 stun_find (pkt, len, 0x0025, &vlen);
 const unsigned char *ctrl =
 stun_find (pkt, len, 0x802a, &vlen);
 if (!stun_verify_integrity (pkt, len, s->local_pwd)) {
 dlog ("stun integrity FAIL from=%s:%d",
 inet_ntoa (from->sin_addr),
 ntohs (from->sin_port));
 ice_respond (s, pkt, len, from, 401);
 return;
 }
 if (ctrl && s->controlling) {
 /* Role conflict: compare tie-breakers. */
 guint64 theirs = 0;
 int i;
 for (i = 0; i < 8 && i < vlen; i++)
 theirs = (theirs << 8) | ctrl[i];
 if (s->tie_breaker >= theirs) {
 ice_respond (s, pkt, len, from, 487);
 return;
 }
 s->controlling = 0;
 }
 ice_respond (s, pkt, len, from, 0);
 dlog ("stun request ok use_candidate=%d controlling=%d",
 use ? 1 : 0, s->controlling);
 if (use || !s->have_selected) {
 s->selected = *from;
 s->have_selected = 1;
 if (use && !s->nominated) {
 s->nominated = 1;
 dlog ("ice nominated selected=%s:%d",
 inet_ntoa (s->selected.sin_addr),
 ntohs (s->selected.sin_port));
 }
 }
 } else if (type == 0x0101) { /* success response */
 int i;
 for (i = 0; i < s->cand_n; i++) {
 if (memcmp (pkt + 8, s->cands[i].txn, 12) == 0) {
 if (!s->cands[i].validated)
 dlog ("ice pair validated %s:%d",
 inet_ntoa (s->cands[i].addr.sin_addr),
 ntohs (s->cands[i].addr.sin_port));
 s->cands[i].validated = 1;
 if (s->controlling && !s->nominated) {
 s->nominated = 1;
 s->selected = s->cands[i].addr;
 s->have_selected = 1;
 dlog ("ice nominated (controlling) %s:%d",
 inet_ntoa (s->selected.sin_addr),
 ntohs (s->selected.sin_port));
 }
 if (!s->have_selected) {
 s->selected = s->cands[i].addr;
 s->have_selected = 1;
 }
 }
 }
 } else if (type == 0x0111) { /* error response */
 int vlen = 0;
 const unsigned char *ec = stun_find (pkt, len, 0x0009, &vlen);
 if (ec && vlen >= 4) {
 int code = ec[2] * 100 + ec[3];
 dlog ("stun error response code=%d from=%s:%d", code,
 inet_ntoa (from->sin_addr),
 ntohs (from->sin_port));
 if (code == 487 && !s->controlling) {
 s->controlling = 1;
 {
 int i;
 for (i = 0; i < s->cand_n; i++)
 s->cands[i].last_check_us = 0;
 }
 }
 }
 }
}

static void
handle_udp (Session * s, unsigned char *pkt, int len,
 struct sockaddr_in *from)
{
 if (len < 1)
 return;
 s->diag_udp_rx++;
 if (s->diag_udp_rx == 1)
 dlog ("first udp rx len=%d first_byte=%d from=%s:%d",
 len, pkt[0], inet_ntoa (from->sin_addr),
 ntohs (from->sin_port));
 if (len >= 20 && (pkt[0] & 0xc0) == 0 &&
 get32 (pkt + 4) == STUN_MAGIC) {
 handle_stun (s, pkt, len, from);
 return;
 }
 if (pkt[0] >= 20 && pkt[0] <= 63) { /* DTLS record */
 s->diag_dtls_rx++;
 if (s->diag_dtls_rx <= 4)
 dlog ("dtls record rx len=%d type=%d done=%d",
 len, pkt[0], s->dtls_done);
 if (s->dtls && s->rbio) {
 BIO_write (s->rbio, pkt, len);
 if (!s->dtls_done) {
 if (dtls_drive (s) == 1) {
 /* key_required sent before DTLS (on the
 * started event) may be ignored; ask again
 * now that media can flow, plus PLI. */
 request_keyframe (s, 1);
 send_rtcp_rr (s);
 send_rtcp_remb (s);
 }
 }
 else {
 unsigned char buf[2048];
 while (SSL_read (s->dtls, buf, sizeof (buf)) > 0)
 ;
 ERR_clear_error ();
 dtls_flush (s);
 }
 }
 return;
 }
 if ((pkt[0] & 0xc0) == 0x80 && len >= 12) {
 int pt = pkt[1] & 0x7f;
 if (pkt[1] >= 192 && pkt[1] <= 223) { /* RTCP */
 s->diag_rtcp_rx++;
 if (s->srtp_recv.ready) {
 int plain = srtcp_unprotect (&s->srtp_recv,
 pkt, len);
 (void) plain;
 }
 return;
 }
 /* RTP */
 s->diag_srtp_rx++;
 if (s->diag_srtp_rx == 1)
 dlog ("first srtp rx pt=%d len=%d ready=%d", pt, len,
 s->srtp_recv.ready);
 if (!s->srtp_recv.ready)
 return;
 {
 int out_len = 0;
 int hdr = srtp_unprotect (&s->srtp_recv, s->rocs,
 pkt, len, &out_len);
 if (hdr < 0) {
 s->diag_srtp_fail++;
 if (s->diag_srtp_fail <= 4)
 dlog ("srtp unprotect FAIL pt=%d len=%d",
 pt, len);
 return;
 }
 if (pt == s->offer.video_pt) {
 s->diag_video_pkts++;
 h264_rtp (s, pkt, out_len, hdr);
 } else if (pt == s->offer.audio_pt) {
 s->diag_audio_pkts++;
 s->audio_last_seq =
 (guint16) ((pkt[2] << 8) | pkt[3]);
 s->audio_seq_init = 1;
 opus_rtp (s, pkt, out_len, hdr);
 }
 }
 }
}

/* ---------- Janus message handling ---------- */

/* Returns 0 ok, -1 fatal (reconnect). */
static int
handle_janus_msg (Session * s, char *msg)
{
 char janus[32] = "";
 json_get_string (msg, "janus", janus, sizeof (janus));
 s->diag_ws_msgs++;
 dlog ("janus rx type=%s state=%d len=%d features=%d "
 "jsep=%d started=%d plugindata=%d",
 janus[0] ? janus : "?", s->state, (int) strlen (msg),
 strstr (msg, "features") ? 1 : 0,
 strstr (msg, "\"jsep\"") ? 1 : 0,
 strstr (msg, "started") ? 1 : 0,
 strstr (msg, "plugindata") ? 1 : 0);

 if (strcmp (janus, "success") == 0) {
 const char *data = strstr (msg, "\"data\"");
 guint64 id = 0;
 if (data && json_get_u64 (data, "id", &id)) {
 if (s->state == 0) {
 s->session_id = id;
 dlog ("janus session created");
 s->state = 1;
 s->state_since_us = now_us ();
 janus_send_attach (s);
 janus_send_keepalive (s);
 } else if (s->state == 1) {
 s->handle_id = id;
 dlog ("janus handle attached");
 s->state = 2;
 s->state_since_us = now_us ();
 janus_send_message (s,
 "{\"request\":\"features\"}", NULL);
 }
 }
 return 0;
 }
 if (strcmp (janus, "error") == 0) {
 guint64 code = 0;
 char reason[128] = "";
 json_get_u64 (msg, "code", &code);
 json_get_string (msg, "reason", reason, sizeof (reason));
 dlog ("janus ERROR code=%llu reason=%s",
 (unsigned long long) code, reason);
 return -1;
 }
 if (strcmp (janus, "trickle") == 0) {
 /* candidate is an object holding a candidate string:
 * {"candidate":{"candidate":"candidate:1 ...",...}} */
 const char *cand = strstr (msg, "\"candidate\":\"");
 if (cand) {
 char cstr[512];
 if (json_get_string (cand, "candidate", cstr,
 sizeof (cstr))) {
 struct sockaddr_in addr;
 if (parse_candidate (cstr, &addr) &&
 s->cand_n < MAX_CANDIDATES) {
 int i, dup = 0;
 for (i = 0; i < s->cand_n; i++) {
 if (s->cands[i].addr.sin_addr.s_addr ==
 addr.sin_addr.s_addr &&
 s->cands[i].addr.sin_port ==
 addr.sin_port)
 dup = 1;
 }
 if (!dup) {
 memset (&s->cands[s->cand_n], 0,
 sizeof (IceCandidate));
 s->cands[s->cand_n].addr = addr;
 s->cand_n++;
 dlog ("janus trickle candidate %s:%d total=%d",
 inet_ntoa (addr.sin_addr),
 ntohs (addr.sin_port), s->cand_n);
 }
 }
 }
 }
 return 0;
 }
 if (strcmp (janus, "hangup") == 0 ||
 strcmp (janus, "detached") == 0 ||
 strcmp (janus, "timeout") == 0) {
 dlog ("janus terminal type=%s state=%d", janus, s->state);
 return -1;
 }
 if (0 && strcmp (janus, "hangup") == 0 ||
 strcmp (janus, "detached") == 0 ||
 strcmp (janus, "timeout") == 0) {
 return -1;
 }
 if (strcmp (janus, "event") == 0 ||
 strcmp (janus, "ack") == 0 ||
 strcmp (janus, "webrtcup") == 0 ||
 strcmp (janus, "media") == 0 ||
 strcmp (janus, "slowlink") == 0) {
 /* Offer? */
 if (strstr (msg, "\"jsep\"") && strstr (msg, "\"sdp\"")) {
 char *sdp = malloc (65536);
 if (!sdp)
 return -1;
 if (json_get_string (msg, "sdp", sdp, 65536)) {
 char *answer;
 char *esc;
 char *jsep;
 parse_offer (sdp, &s->offer, s->cands, &s->cand_n);
 s->have_offer = 1;
 dlog ("offer parsed video=%d audio=%d first=%d "
 "vpt=%d apt=%d vmid=%s amid=%s vmline=%d "
 "amline=%d cands=%d ufrag=%d pwd_len=%d "
 "fp=%d setup=%s vssrc=%d assrc=%d",
 s->offer.has_video, s->offer.has_audio,
 s->offer.first_media, s->offer.video_pt,
 s->offer.audio_pt, s->offer.video_mid,
 s->offer.audio_mid, s->offer.video_mline,
 s->offer.audio_mline, s->cand_n,
 s->offer.ufrag[0] ? 1 : 0,
 (int) strlen (s->offer.pwd),
 s->offer.fingerprint[0] ? 1 : 0,
 s->offer.setup,
 s->offer.video_ssrc ? 1 : 0,
 s->offer.audio_ssrc ? 1 : 0);
 answer = build_answer (s);
 if (!answer) {
 free (sdp);
 return -1;
 }
 esc = json_escape (answer);
 jsep = malloc (strlen (esc) + 64);
 snprintf (jsep, strlen (esc) + 64,
 "{\"type\":\"answer\",\"sdp\":\"%s\"}", esc);
 janus_send_message (s, "{\"request\":\"start\"}",
 jsep);
 free (jsep);
 free (esc);
 free (answer);
 s->answer_sent_us = now_us ();
 s->state = 4;
 janus_send_trickle (s);
 /* Start ICE checks immediately. */
 {
 int i;
 for (i = 0; i < s->cand_n; i++)
 ice_send_check (s, &s->cands[i], 0);
 }
 }
 free (sdp);
 return 0;
 }
 if (s->state == 2 &&
 (strstr (msg, "\"features\"") ||
 strstr (msg, "features"))) {
 s->state = 3;
 s->state_since_us = now_us ();
 janus_send_message (s,
 "{\"request\":\"watch\",\"params\":{"
 "\"orientation\":0,\"audio\":true,\"mic\":false,"
 "\"cam\":false,\"camera\":false}}", NULL);
 return 0;
 }
 if (strstr (msg, "\"started\"")) {
 request_keyframe (s, 1);
 }
 return 0;
 }
 return 0;
}

/* ---------- connection setup ---------- */

static int
ws_connect (Session * s, int *http_status)
{
 Url *u = &s->url;
 struct addrinfo hints;
 struct addrinfo *res = NULL;
 struct addrinfo *ai;
 char req[4096];
 unsigned char key_raw[16];
 char key_b64[64];
 char resp[8192];
 int rlen = 0;
 Conn *c = &s->ws;
 *http_status = 0;
 memset (c, 0, sizeof (*c));
 c->fd = -1;
 memset (&hints, 0, sizeof (hints));
 hints.ai_family = AF_UNSPEC;
 hints.ai_socktype = SOCK_STREAM;
 if (getaddrinfo (u->host, u->port, &hints, &res) != 0)
 return -1;
 for (ai = res; ai; ai = ai->ai_next) {
 c->fd = socket (ai->ai_family, ai->ai_socktype,
 ai->ai_protocol);
 if (c->fd < 0)
 continue;
 s->self->sock = c->fd;
 if (connect (c->fd, ai->ai_addr, ai->ai_addrlen) == 0)
 break;
 close (c->fd);
 c->fd = -1;
 s->self->sock = -1;
 }
 freeaddrinfo (res);
 if (c->fd < 0)
 return -1;
 if (u->tls) {
 c->ctx = SSL_CTX_new (TLS_client_method ());
 if (!c->ctx)
 goto fail;
 SSL_CTX_set_verify (c->ctx, SSL_VERIFY_NONE, NULL);
 c->ssl = SSL_new (c->ctx);
 if (!c->ssl)
 goto fail;
 SSL_set_fd (c->ssl, c->fd);
 SSL_set_tlsext_host_name (c->ssl, u->host);
 if (SSL_connect (c->ssl) != 1)
 goto fail;
 }
 rand_bytes (key_raw, 16);
 b64_encode (key_raw, 16, key_b64);
 {
 int off = snprintf (req, sizeof (req),
 "GET %s HTTP/1.1\r\n"
 "Host: %s:%s\r\n"
 "Upgrade: websocket\r\n"
 "Connection: Upgrade\r\n"
 "Sec-WebSocket-Key: %s\r\n"
 "Sec-WebSocket-Version: 13\r\n"
 "Sec-WebSocket-Protocol: janus-protocol\r\n",
 u->path, u->host, u->port, key_b64);
 if (u->token[0]) {
 off += snprintf (req + off, sizeof (req) - off,
 "Cookie: auth_token=%s\r\n", u->token);
 }
 if (u->user[0]) {
 off += snprintf (req + off, sizeof (req) - off,
 "X-KVMD-User: %s\r\nX-KVMD-Passwd: %s\r\n",
 u->user, u->pass);
 }
 off += snprintf (req + off, sizeof (req) - off, "\r\n");
 if (conn_write_all (c, (unsigned char *) req, off) < 0)
 goto fail;
 }
 /* Read response headers with stop checks. */
 while (rlen < (int) sizeof (resp) - 1) {
 fd_set rf;
 struct timeval tv;
 int ready;
 if (s->self->stop)
 goto fail;
 if (c->buf_len == 0) {
 FD_ZERO (&rf);
 FD_SET (c->fd, &rf);
 tv.tv_sec = 0;
 tv.tv_usec = 200000;
 ready = select (c->fd + 1, &rf, NULL, NULL, &tv);
 if (ready < 0)
 goto fail;
 if (ready == 0)
 continue;
 if (conn_fill (c) < 0)
 goto fail;
 }
 {
 int take = c->buf_len;
 int room = (int) sizeof (resp) - 1 - rlen;
 if (take > room)
 take = room;
 memcpy (resp + rlen, c->buf, take);
 rlen += take;
 memmove (c->buf, c->buf + take, c->buf_len - take);
 c->buf_len -= take;
 }
 resp[rlen] = '\0';
 if (strstr (resp, "\r\n\r\n"))
 break;
 }
 resp[rlen] = '\0';
 if (sscanf (resp, "HTTP/%*s %d", http_status) != 1) {
 dlog ("ws upgrade bad response len=%d", rlen);
 goto fail;
 }
 dlog ("ws upgrade status=%d", *http_status);
 if (*http_status != 101)
 goto fail;
 /* Any bytes after the header belong to WS frames; keep
 * them in the Conn buffer. The header terminator may be
 * inside resp; frames after it were already moved out
 * of c->buf, so put the tail back. */
 {
 char *end = strstr (resp, "\r\n\r\n");
 if (end) {
 int tail = rlen - (int) (end + 4 - resp);
 if (tail > 0) {
 if (c->buf_len + tail > c->buf_cap) {
 c->buf_cap = (c->buf_len + tail) * 2 + 4096;
 c->buf = realloc (c->buf, c->buf_cap);
 }
 memmove (c->buf + tail, c->buf, c->buf_len);
 memcpy (c->buf, end + 4, tail);
 c->buf_len += tail;
 }
 }
 }
 /* Nonblocking for the poll loop. */
 {
 int flags = fcntl (c->fd, F_GETFL, 0);
 fcntl (c->fd, F_SETFL, flags | O_NONBLOCK);
 }
 return 0;
fail:
 conn_close (c);
 s->self->sock = -1;
 return -1;
}

/* Determine local IPv4 for the host candidate by routing
 * toward the KVM-over-IP device host. */
static int
setup_udp (Session * s)
{
 struct addrinfo hints;
 struct addrinfo *res = NULL;
 struct sockaddr_in local;
 socklen_t llen = sizeof (local);
 int probe;
 s->udp = socket (AF_INET, SOCK_DGRAM, 0);
 if (s->udp < 0)
 return -1;
 memset (&local, 0, sizeof (local));
 local.sin_family = AF_INET;
 local.sin_addr.s_addr = htonl (INADDR_ANY);
 local.sin_port = 0;
 if (bind (s->udp, (struct sockaddr *) &local,
 sizeof (local)) < 0)
 return -1;
 if (getsockname (s->udp, (struct sockaddr *) &local, &llen) < 0)
 return -1;
 s->local_port = ntohs (local.sin_port);
 {
 int flags = fcntl (s->udp, F_GETFL, 0);
 fcntl (s->udp, F_SETFL, flags | O_NONBLOCK);
 }
 s->self->udp_sock = s->udp;
 /* Route probe for the local address. */
 strcpy (s->local_ip, "127.0.0.1");
 memset (&hints, 0, sizeof (hints));
 hints.ai_family = AF_INET;
 hints.ai_socktype = SOCK_DGRAM;
 if (getaddrinfo (s->url.host, "9", &hints, &res) == 0 && res) {
 probe = socket (AF_INET, SOCK_DGRAM, 0);
 if (probe >= 0) {
 if (connect (probe, res->ai_addr, res->ai_addrlen) == 0) {
 struct sockaddr_in mine;
 socklen_t mlen = sizeof (mine);
 if (getsockname (probe,
 (struct sockaddr *) &mine, &mlen) == 0) {
 inet_ntop (AF_INET, &mine.sin_addr,
 s->local_ip, sizeof (s->local_ip));
 }
 }
 close (probe);
 }
 freeaddrinfo (res);
 }
 return 0;
}

/* ---------- WHEP signaling ---------- */

/* Minimal HTTP(S) request. Returns malloc'd body (may be
 * empty) and fills status/location/etag, or NULL. */
static char *
http_request (Session * s, const char *method, const char *path,
 const char *content_type, const char *body, int body_len,
 int *status, char *location, int loc_cap,
 char *etag, int etag_cap)
{
 Url *u = &s->url;
 struct addrinfo hints;
 struct addrinfo *res = NULL;
 struct addrinfo *ai;
 Conn c;
 char *req;
 int req_cap = 4096 + body_len;
 int off;
 char *resp = NULL;
 int resp_len = 0, resp_cap = 0;
 char *hdr_end;
 *status = 0;
 if (location && loc_cap > 0)
 location[0] = '\0';
 if (etag && etag_cap > 0)
 etag[0] = '\0';
 memset (&c, 0, sizeof (c));
 c.fd = -1;
 memset (&hints, 0, sizeof (hints));
 hints.ai_family = AF_UNSPEC;
 hints.ai_socktype = SOCK_STREAM;
 if (getaddrinfo (u->host, u->port, &hints, &res) != 0)
 return NULL;
 for (ai = res; ai; ai = ai->ai_next) {
 c.fd = socket (ai->ai_family, ai->ai_socktype,
 ai->ai_protocol);
 if (c.fd < 0)
 continue;
 {
 struct timeval tv;
 tv.tv_sec = 10;
 tv.tv_usec = 0;
 setsockopt (c.fd, SOL_SOCKET, SO_RCVTIMEO, &tv,
 sizeof (tv));
 setsockopt (c.fd, SOL_SOCKET, SO_SNDTIMEO, &tv,
 sizeof (tv));
 }
 if (connect (c.fd, ai->ai_addr, ai->ai_addrlen) == 0)
 break;
 close (c.fd);
 c.fd = -1;
 }
 freeaddrinfo (res);
 if (c.fd < 0)
 return NULL;
 if (u->tls) {
 c.ctx = SSL_CTX_new (TLS_client_method ());
 if (!c.ctx)
 goto fail;
 SSL_CTX_set_verify (c.ctx, SSL_VERIFY_NONE, NULL);
 c.ssl = SSL_new (c.ctx);
 if (!c.ssl)
 goto fail;
 SSL_set_fd (c.ssl, c.fd);
 SSL_set_tlsext_host_name (c.ssl, u->host);
 if (SSL_connect (c.ssl) != 1)
 goto fail;
 }
 req = malloc (req_cap);
 if (!req)
 goto fail;
 off = snprintf (req, req_cap,
 "%s %s HTTP/1.1\r\n"
 "Host: %s:%s\r\n"
 "Connection: close\r\n"
 "User-Agent: qingping-home\r\n",
 method, path, u->host, u->port);
 if (u->pass[0] && !u->user[0]) {
 off += snprintf (req + off, req_cap - off,
 "Authorization: Bearer %s\r\n", u->pass);
 } else if (u->user[0]) {
 char plain[560];
 char enc[800];
 snprintf (plain, sizeof (plain), "%s:%s",
 u->user, u->pass);
 b64_encode ((const unsigned char *) plain,
 (int) strlen (plain), enc);
 off += snprintf (req + off, req_cap - off,
 "Authorization: Basic %s\r\n", enc);
 }
 if (content_type)
 off += snprintf (req + off, req_cap - off,
 "Content-Type: %s\r\n", content_type);
 if (s->whep_etag[0] && strcmp (method, "PATCH") == 0)
 off += snprintf (req + off, req_cap - off,
 "If-Match: %s\r\n", s->whep_etag);
 off += snprintf (req + off, req_cap - off,
 "Content-Length: %d\r\n\r\n", body_len);
 if (body_len > 0) {
 memcpy (req + off, body, body_len);
 off += body_len;
 }
 if (conn_write_all (&c, (unsigned char *) req, off) < 0) {
 free (req);
 goto fail;
 }
 free (req);
 /* Read to EOF (Connection: close). */
 for (;;) {
 unsigned char chunk[16384];
 int r;
 if (s->self->stop)
 goto fail;
 if (c.ssl)
 r = SSL_read (c.ssl, chunk, sizeof (chunk));
 else
 r = (int) recv (c.fd, chunk, sizeof (chunk), 0);
 if (r <= 0)
 break;
 if (resp_len + r + 1 > resp_cap) {
 resp_cap = (resp_len + r) * 2 + 4096;
 resp = realloc (resp, resp_cap);
 if (!resp)
 goto fail;
 }
 memcpy (resp + resp_len, chunk, r);
 resp_len += r;
 if (resp_len > 1024 * 1024)
 break;
 }
 if (!resp) {
 resp = malloc (1);
 resp_len = 0;
 }
 resp[resp_len] = '\0';
 if (sscanf (resp, "HTTP/%*s %d", status) != 1)
 goto fail;
 hdr_end = strstr (resp, "\r\n\r\n");
 if (!hdr_end)
 goto fail;
 /* Location / ETag (case-insensitive, header block). */
 {
 char *save = NULL;
 char *copy = strndup (resp, hdr_end - resp);
 char *line = strtok_r (copy, "\r\n", &save);
 while (line) {
 if (location && strncasecmp (line, "Location:", 9) == 0) {
 const char *v = line + 9;
 while (*v == ' ')
 v++;
 strncpy (location, v, loc_cap - 1);
 location[loc_cap - 1] = '\0';
 } else if (etag &&
 strncasecmp (line, "ETag:", 5) == 0) {
 const char *v = line + 5;
 while (*v == ' ')
 v++;
 strncpy (etag, v, etag_cap - 1);
 etag[etag_cap - 1] = '\0';
 }
 line = strtok_r (NULL, "\r\n", &save);
 }
 free (copy);
 }
 /* Body: dechunk if needed. */
 {
 char *b = hdr_end + 4;
 int blen = resp_len - (int) (b - resp);
 char *out;
 if (strcasestr (resp, "Transfer-Encoding: chunked") &&
 strcasestr (resp, "Transfer-Encoding: chunked") <
 hdr_end) {
 int o = 0;
 char *p = b;
 out = malloc (blen + 1);
 while (p < b + blen) {
 char *eol = strstr (p, "\r\n");
 long n;
 if (!eol)
 break;
 n = strtol (p, NULL, 16);
 if (n <= 0)
 break;
 p = eol + 2;
 if (p + n > b + blen)
 n = b + blen - p;
 memcpy (out + o, p, n);
 o += (int) n;
 p += n + 2;
 }
 out[o] = '\0';
 } else {
 out = malloc (blen + 1);
 memcpy (out, b, blen);
 out[blen] = '\0';
 }
 free (resp);
 conn_close (&c);
 return out;
 }
fail:
 free (resp);
 conn_close (&c);
 return NULL;
}

/* STUN binding request to discover our srflx candidate
 * (needed for public WHEP servers behind NAT). Best
 * effort; host candidate alone suffices on a LAN. */
static void
stun_srflx (Session * s)
{
 struct addrinfo hints;
 struct addrinfo *res = NULL;
 unsigned char msg[64];
 int len = 20;
 int tries;
 s->srflx_ip[0] = '\0';
 s->srflx_port = 0;
 memset (&hints, 0, sizeof (hints));
 hints.ai_family = AF_INET;
 hints.ai_socktype = SOCK_DGRAM;
 if (getaddrinfo ("stun.l.google.com", "19302",
 &hints, &res) != 0 || !res)
 return;
 memset (msg, 0, sizeof (msg));
 put16 (msg, 0x0001);
 put32 (msg + 4, STUN_MAGIC);
 rand_bytes (msg + 8, 12);
 for (tries = 0; tries < 2 && !s->srflx_port; tries++) {
 fd_set rf;
 struct timeval tv;
 sendto (s->udp, msg, len, 0, res->ai_addr,
 res->ai_addrlen);
 FD_ZERO (&rf);
 FD_SET (s->udp, &rf);
 tv.tv_sec = 0;
 tv.tv_usec = 800000;
 if (select (s->udp + 1, &rf, NULL, NULL, &tv) > 0) {
 unsigned char pkt[512];
 ssize_t r = recv (s->udp, pkt, sizeof (pkt), 0);
 if (r >= 20 && memcmp (pkt + 8, msg + 8, 12) == 0) {
 int vlen = 0;
 const unsigned char *xma =
 stun_find (pkt, (int) r, 0x0020, &vlen);
 if (xma && vlen >= 8 && xma[1] == 0x01) {
 struct in_addr a;
 a.s_addr = htonl (get32 (xma + 4) ^
 STUN_MAGIC);
 inet_ntop (AF_INET, &a, s->srflx_ip,
 sizeof (s->srflx_ip));
 s->srflx_port =
 ((xma[2] << 8) | xma[3]) ^
 (STUN_MAGIC >> 16);
 }
 }
 }
 }
 freeaddrinfo (res);
 dlog ("whep srflx=%s:%d",
 s->srflx_ip[0] ? s->srflx_ip : "none", s->srflx_port);
}

static char *
build_whep_offer (Session * s)
{
 char *sdp = malloc (8192);
 int o = 0;
 unsigned char raw[4];
 guint32 sess;
 const char *media[2] = { "video", "audio" };
 int i;
 if (!sdp)
 return NULL;
 rand_bytes (raw, 4);
 sess = get32 (raw) & 0x7fffffffu;
 o += snprintf (sdp + o, 8192 - o,
 "v=0\r\n"
 "o=- %u 2 IN IP4 127.0.0.1\r\n"
 "s=-\r\n"
 "t=0 0\r\n"
 "a=group:BUNDLE 0 1\r\n"
 "a=msid-semantic: WMS\r\n", sess);
 for (i = 0; i < 2; i++) {
 int is_video = i == 0;
 o += snprintf (sdp + o, 8192 - o,
 "m=%s 9 UDP/TLS/RTP/SAVPF %d\r\n"
 "c=IN IP4 0.0.0.0\r\n",
 media[i], is_video ? 96 : 111);
 if (is_video && s->self->max_bitrate_kbps > 0)
 o += snprintf (sdp + o, 8192 - o, "b=AS:%d\r\n",
 s->self->max_bitrate_kbps);
 o += snprintf (sdp + o, 8192 - o,
 "a=rtcp:9 IN IP4 0.0.0.0\r\n"
 "a=candidate:1 1 udp 2130706431 %s %d typ host\r\n",
 s->local_ip, s->local_port);
 if (s->srflx_port)
 o += snprintf (sdp + o, 8192 - o,
 "a=candidate:2 1 udp 1694498815 %s %d "
 "typ srflx raddr %s rport %d\r\n",
 s->srflx_ip, s->srflx_port,
 s->local_ip, s->local_port);
 o += snprintf (sdp + o, 8192 - o,
 "a=ice-ufrag:%s\r\n"
 "a=ice-pwd:%s\r\n"
 "a=ice-options:trickle\r\n"
 "a=fingerprint:sha-256 %s\r\n"
 "a=setup:actpass\r\n"
 "a=mid:%d\r\n"
 "a=recvonly\r\n"
 "a=rtcp-mux\r\n"
 "a=rtcp-rsize\r\n",
 s->local_ufrag, s->local_pwd, s->fingerprint, i);
 if (is_video) {
 o += snprintf (sdp + o, 8192 - o,
 "a=rtpmap:96 H264/90000\r\n"
 "a=rtcp-fb:96 ccm fir\r\n"
 "a=rtcp-fb:96 nack\r\n"
 "a=rtcp-fb:96 nack pli\r\n"
 "a=fmtp:96 profile-level-id=42e01f;"
 "packetization-mode=1;"
 "level-asymmetry-allowed=1\r\n");
 if (s->self->max_bitrate_kbps > 0)
 o += snprintf (sdp + o, 8192 - o,
 "a=rtcp-fb:96 goog-remb\r\n");
 } else {
 o += snprintf (sdp + o, 8192 - o,
 "a=rtpmap:111 opus/48000/2\r\n"
 "a=fmtp:111 minptime=10;useinbandfec=1\r\n");
 }
 o += snprintf (sdp + o, 8192 - o,
 "a=end-of-candidates\r\n");
 }
 return sdp;
}

/* WHEP connect: POST offer, parse answer. Returns 0 ok,
 * -1 retry, -2 fatal auth. */
static int
whep_connect (Session * s)
{
 char *offer;
 char *answer;
 int status = 0;
 offer = build_whep_offer (s);
 if (!offer)
 return -1;
 answer = http_request (s, "POST", s->url.path,
 "application/sdp", offer, (int) strlen (offer),
 &status, s->whep_location, sizeof (s->whep_location),
 s->whep_etag, sizeof (s->whep_etag));
 free (offer);
 dlog ("whep POST status=%d location=%d etag=%d",
 status, s->whep_location[0] ? 1 : 0,
 s->whep_etag[0] ? 1 : 0);
 if (!answer)
 return -1;
 if (status == 401 || status == 403) {
 free (answer);
 return -2;
 }
 if (status < 200 || status >= 300) {
 free (answer);
 return -1;
 }
 parse_offer (answer, &s->offer, s->cands, &s->cand_n);
 free (answer);
 s->have_offer = 1;
 s->controlling = 1;
 s->dtls_server =
 strcmp (s->offer.setup, "active") == 0;
 dlog ("whep answer video=%d audio=%d vpt=%d apt=%d "
 "cands=%d setup=%s dtls_server=%d",
 s->offer.has_video, s->offer.has_audio,
 s->offer.video_pt, s->offer.audio_pt, s->cand_n,
 s->offer.setup, s->dtls_server);
 if (!s->offer.has_video || !s->cand_n ||
 !s->offer.ufrag[0])
 return -1;
 s->answer_sent_us = now_us ();
 s->state = 4;
 {
 int i;
 for (i = 0; i < s->cand_n; i++)
 ice_send_check (s, &s->cands[i], 0);
 }
 return 0;
}

static void
whep_delete_session (Session * s)
{
 char path[1024];
 int status = 0;
 char *body;
 if (!s->whep_location[0])
 return;
 if (strncmp (s->whep_location, "http://", 7) == 0 ||
 strncmp (s->whep_location, "https://", 8) == 0) {
 const char *slash = strchr (s->whep_location + 8, '/');
 strncpy (path, slash ? slash : "/",
 sizeof (path) - 1);
 } else {
 strncpy (path, s->whep_location, sizeof (path) - 1);
 }
 path[sizeof (path) - 1] = '\0';
 body = http_request (s, "DELETE", path, NULL, NULL, 0,
 &status, NULL, 0, NULL, 0);
 dlog ("whep DELETE status=%d", status);
 free (body);
 s->whep_location[0] = '\0';
}

/* Process complete WS frames in the Conn buffer.
 * Returns 0 ok, -1 closed/fatal. */
static int
ws_process (Session * s, unsigned char **frag, int *frag_len,
 int *frag_cap, int *frag_opcode)
{
 Conn *c = &s->ws;
 for (;;) {
 int fin, opcode, masked;
 guint64 plen;
 int hdr_len;
 unsigned char mask[4] = { 0, 0, 0, 0 };
 if (c->buf_len < 2)
 return 0;
 fin = (c->buf[0] & 0x80) != 0;
 opcode = c->buf[0] & 0x0f;
 masked = (c->buf[1] & 0x80) != 0;
 plen = c->buf[1] & 0x7f;
 hdr_len = 2;
 if (plen == 126) {
 if (c->buf_len < 4)
 return 0;
 plen = (c->buf[2] << 8) | c->buf[3];
 hdr_len = 4;
 } else if (plen == 127) {
 int j;
 if (c->buf_len < 10)
 return 0;
 plen = 0;
 for (j = 0; j < 8; j++)
 plen = (plen << 8) | c->buf[2 + j];
 hdr_len = 10;
 }
 if (masked) {
 if (c->buf_len < hdr_len + 4)
 return 0;
 memcpy (mask, c->buf + hdr_len, 4);
 hdr_len += 4;
 }
 if (plen > 4 * 1024 * 1024)
 return -1;
 if (c->buf_len < hdr_len + (int) plen)
 return 0;
 {
 unsigned char *payload = c->buf + hdr_len;
 guint64 j;
 if (masked) {
 for (j = 0; j < plen; j++)
 payload[j] ^= mask[j % 4];
 }
 if (opcode == 9) {
 ws_send (c, 10, payload, (int) plen);
 } else if (opcode == 8) {
 return -1;
 } else if (opcode == 1 || opcode == 2 || opcode == 0) {
 if (opcode != 0) {
 *frag_opcode = opcode;
 *frag_len = 0;
 }
 if (*frag_len + (int) plen + 1 > *frag_cap) {
 *frag_cap = (*frag_len + (int) plen) * 2 + 4096;
 *frag = realloc (*frag, *frag_cap);
 if (!*frag)
 return -1;
 }
 memcpy (*frag + *frag_len, payload, plen);
 *frag_len += (int) plen;
 if (fin) {
 (*frag)[*frag_len] = '\0';
 if (*frag_opcode == 1) {
 if (handle_janus_msg (s,
 (char *) *frag) < 0) {
 /* Consume frame first. */
 memmove (c->buf,
 c->buf + hdr_len + plen,
 c->buf_len - hdr_len - (int) plen);
 c->buf_len -= hdr_len + (int) plen;
 return -1;
 }
 }
 *frag_len = 0;
 }
 }
 memmove (c->buf, c->buf + hdr_len + plen,
 c->buf_len - hdr_len - (int) plen);
 c->buf_len -= hdr_len + (int) plen;
 }
 }
}

static void
session_cleanup (Session * s)
{
 if (s->url.whep)
 whep_delete_session (s);
 free_dtls (s);
 opus_close (s);
 conn_close (&s->ws);
 s->self->sock = -1;
 if (s->udp >= 0) {
 close (s->udp);
 s->udp = -1;
 s->self->udp_sock = -1;
 }
 free (s->au);
 s->au = NULL;
}

/* One Janus session attempt. Returns 0 to retry, -1 fatal. */
static int
run_session (Session * s)
{
 int status = 0;
 unsigned char *frag = NULL;
 int frag_len = 0, frag_cap = 0, frag_opcode = 0;
 int rc = 0;

 /* Reset per-session state. */
 s->session_id = s->handle_id = 0;
 s->state = 0;
 s->have_offer = 0;
 s->cand_n = 0;
 s->have_selected = 0;
 s->nominated = 0;
 s->controlling = 0;
 s->au_len = 0;
 s->au_have = 0;
 s->fu_active = 0;
 s->video_seq_init = 0;
 s->got_keyframe = 0;
 s->vid_pts_init = 0;
 s->aud_pts_init = 0;
 s->pts_epoch_init = 0;
 s->pace_anchor_valid = 0;
 qp_pace_reset (&s->self->pacer);
 s->key_req_count = 0;
 memset (s->rocs, 0, sizeof (s->rocs));
 memset (&s->offer, 0, sizeof (s->offer));
 rand_token (s->local_ufrag, 8);
 rand_token (s->local_pwd, 24);
 {
 unsigned char raw[8];
 rand_bytes (raw, 8);
 s->tie_breaker = 0;
 {
 int i;
 for (i = 0; i < 8; i++)
 s->tie_breaker = (s->tie_breaker << 8) | raw[i];
 }
 rand_bytes (raw, 4);
 s->our_video_ssrc = get32 (raw);
 rand_bytes (raw, 4);
 s->our_audio_ssrc = get32 (raw);
 }
 s->diag_ws_msgs = s->diag_udp_rx = s->diag_stun_rx = 0;
 s->diag_stun_tx = s->diag_dtls_rx = s->diag_srtp_rx = 0;
 s->diag_srtp_fail = s->diag_rtcp_rx = 0;
 s->diag_video_pkts = s->diag_audio_pkts = 0;
 s->diag_au_pushed = 0;
 s->diag_au_dropped = 0;
 s->diag_au_paced_dropped = 0;
 s->diag_last_summary_us = now_us ();
 s->whep_location[0] = '\0';
 s->whep_etag[0] = '\0';
 s->dtls_server = 0;
 s->srflx_ip[0] = '\0';
 s->srflx_port = 0;
 dlog ("session start host=%s port=%s path=%s tls=%d "
 "token=%d user=%d", s->url.host, s->url.port,
 s->url.path, s->url.tls, s->url.token[0] ? 1 : 0,
 s->url.user[0] ? 1 : 0);
 if (make_cert (s) < 0) {
 dlog ("make_cert failed");
 return 0;
 }
 if (setup_udp (s) < 0) {
 dlog ("setup_udp failed");
 free_dtls (s);
 return 0;
 }
 opus_open (s);
 dlog ("opus dec=%d", s->opus_dec ? 1 : 0);
 send_events (s);
 if (s->url.whep) {
 int wr;
 stun_srflx (s);
 wr = whep_connect (s);
 if (wr < 0) {
 if (wr == -2) {
 GST_ELEMENT_ERROR (s->self, RESOURCE,
 OPEN_READ,
 ("WHEP authentication failed"), (NULL));
 s->fatal_auth = 1;
 rc = -1;
 }
 goto out;
 }
 dlog ("whep connected local=%s:%d",
 s->local_ip, s->local_port);
 } else {
 if (ws_connect (s, &status) < 0) {
 if (status == 401 || status == 403) {
 GST_ELEMENT_ERROR (s->self, RESOURCE,
 OPEN_READ,
 ("Authentication failed (HTTP %d)",
 status),
 (NULL));
 s->fatal_auth = 1;
 rc = -1;
 }
 goto out;
 }
 dlog ("ws connected local=%s:%d opus_next=1",
 s->local_ip, s->local_port);
 janus_send_create (s);
 }
 s->state_since_us = now_us ();
 s->last_keepalive_us = now_us ();
 s->last_video_us = now_us ();

 while (!s->self->stop) {
 fd_set rf;
 struct timeval tv;
 int maxfd;
 int ready;
 gint64 now = now_us ();

 /* Timers. */
 if (s->session_id &&
 now - s->last_keepalive_us > 25000000)
 janus_send_keepalive (s);
 if (s->state == 2 && now - s->state_since_us > 5000000) {
 /* No features reply: try watch anyway. */
 s->state = 3;
 s->state_since_us = now;
 janus_send_message (s,
 "{\"request\":\"watch\",\"params\":{"
 "\"orientation\":0,\"audio\":true,\"mic\":false,"
 "\"cam\":false,\"camera\":false}}", NULL);
 }
 if ((s->state == 0 || s->state == 1 || s->state == 3) &&
 now - s->state_since_us > 15000000) {
 dlog ("signaling timeout state=%d ws_msgs=%ld",
 s->state, s->diag_ws_msgs);
 rc = 0; /* signaling timeout: retry */
 break;
 }
 if (now - s->diag_last_summary_us > 5000000) {
 s->diag_last_summary_us = now;
 dlog ("summary state=%d ws=%ld udp=%ld stun_rx=%ld "
 "stun_tx=%ld cands=%d selected=%d nominated=%d "
 "dtls_started=%d dtls_done=%d dtls_rx=%ld "
 "srtp=%ld srtp_fail=%ld rtcp=%ld video=%ld "
 "audio=%ld au=%ld au_drop=%ld au_skip=%ld "
 "keyframe=%d "
 "vpts_ms=%llu apts_ms=%llu pace_resyncs=%lld "
 "pace_skips=%lld pace_lag_ms=%lld "
 "pace_drift_ms=%lld",
 s->state, s->diag_ws_msgs, s->diag_udp_rx,
 s->diag_stun_rx, s->diag_stun_tx, s->cand_n,
 s->have_selected, s->nominated,
 s->dtls_started, s->dtls_done, s->diag_dtls_rx,
 s->diag_srtp_rx, s->diag_srtp_fail,
 s->diag_rtcp_rx, s->diag_video_pkts,
 s->diag_audio_pkts, s->diag_au_pushed,
 s->diag_au_dropped, s->diag_au_paced_dropped,
 s->got_keyframe,
 (unsigned long long) (s->vid_last_pts / GST_MSECOND),
 (unsigned long long) (s->aud_last_pts / GST_MSECOND),
 (long long) s->self->pacer.resyncs,
 (long long) s->self->pacer.skips,
 (long long) (s->self->pacer.total_lag_us / 1000),
 (long long) (s->self->pacer.drift_us / 1000));
 }
 if (s->state == 4) {
 int i;
 /* ICE checks until nominated. */
 if (!s->nominated) {
 for (i = 0; i < s->cand_n; i++) {
 if (now - s->cands[i].last_check_us > 500000)
 ice_send_check (s, &s->cands[i], 0);
 }
 }
 /* Start DTLS once nominated, or as a fallback
 * 5s after the answer if a pair validated. */
 if (!s->dtls_started && s->have_selected &&
 (s->nominated ||
 now - s->answer_sent_us > 5000000)) {
 if (dtls_start (s) < 0) {
 rc = 0;
 break;
 }
 dtls_drive (s);
 }
 if (s->dtls_started && !s->dtls_done) {
 int d = dtls_drive (s);
 if (d < 0) {
 rc = 0;
 break;
 }
 if (d == 1) {
 request_keyframe (s, 1);
 send_rtcp_rr (s);
 }
 /* DTLS retransmit timer. */
 if (!s->dtls_done) {
 struct timeval timeout;
 if (DTLSv1_get_timeout (s->dtls, &timeout) &&
 timeout.tv_sec == 0 &&
 timeout.tv_usec == 0) {
 DTLSv1_handle_timeout (s->dtls);
 dtls_flush (s);
 }
 }
 }
 if (s->dtls_done) {
 if (now - s->last_consent_us > 5000000 &&
 s->have_selected) {
 IceCandidate consent;
 memset (&consent, 0, sizeof (consent));
 consent.addr = s->selected;
 ice_send_check (s, &consent, 1);
 s->last_consent_us = now;
 }
 if (now - s->last_rr_us > 5000000)
 send_rtcp_rr (s);
 if (s->self->max_bitrate_kbps > 0 &&
 now - s->last_remb_us > 1000000)
 send_rtcp_remb (s);
 if (!s->got_keyframe &&
 now - s->last_key_req_us > 3000000 &&
 s->key_req_count < 10)
 request_keyframe (s, 0);
 }
 /* No video for 20s (never arrived, or stopped
 * after playing): retry the whole session. */
 if (now - s->answer_sent_us > 20000000 &&
 now - s->last_video_us > 20000000) {
 dlog ("no video 20s: retry");
 rc = 0;
 break;
 }
 }

 FD_ZERO (&rf);
 maxfd = 0;
 if (s->ws.fd >= 0) {
 FD_SET (s->ws.fd, &rf);
 maxfd = s->ws.fd;
 }
 if (s->udp >= 0) {
 FD_SET (s->udp, &rf);
 if (s->udp > maxfd)
 maxfd = s->udp;
 }
 tv.tv_sec = 0;
 tv.tv_usec = 50000;
 ready = select (maxfd + 1, &rf, NULL, NULL, &tv);
 if (ready < 0) {
 if (errno == EINTR)
 continue;
 break;
 }
 if (s->udp >= 0 && FD_ISSET (s->udp, &rf)) {
 for (;;) {
 unsigned char pkt[65536];
 struct sockaddr_in from;
 socklen_t flen = sizeof (from);
 ssize_t r = recvfrom (s->udp, pkt, sizeof (pkt),
 0, (struct sockaddr *) &from, &flen);
 if (r < 0)
 break;
 handle_udp (s, pkt, (int) r, &from);
 if (s->self->stop)
 break;
 }
 }
 if (s->ws.fd >= 0 &&
 (FD_ISSET (s->ws.fd, &rf) ||
 (s->ws.ssl && SSL_pending (s->ws.ssl) > 0) ||
 s->ws.buf_len > 0)) {
 int filled = 1;
 if (s->ws.buf_len == 0 ||
 FD_ISSET (s->ws.fd, &rf) ||
 (s->ws.ssl && SSL_pending (s->ws.ssl) > 0))
 filled = conn_fill (&s->ws);
 if (filled < 0) {
 rc = 0;
 break;
 }
 if (ws_process (s, &frag, &frag_len, &frag_cap,
 &frag_opcode) < 0) {
 rc = 0;
 break;
 }
 }
 }
out:
 dlog ("session end rc=%d state=%d ws=%ld udp=%ld "
 "srtp=%ld video=%ld au=%ld", rc, s->state,
 s->diag_ws_msgs, s->diag_udp_rx, s->diag_srtp_rx,
 s->diag_video_pkts, s->diag_au_pushed);
 free (frag);
 session_cleanup (s);
 return rc;
}

static void *
worker (void *arg)
{
 GstQpJanusSrc *self = GST_QP_JANUS_SRC (arg);
 Session s;
 memset (&s, 0, sizeof (s));
 s.self = self;
 s.udp = -1;
 s.ws.fd = -1;
 dlog ("worker start location_set=%d max_bitrate_kbps=%d",
 self->location ? 1 : 0, self->max_bitrate_kbps);
 if (!self->location || parse_url (self->location, &s.url) < 0) {
 dlog ("worker bad location");
 GST_ELEMENT_ERROR (self, RESOURCE, OPEN_READ,
 ("Invalid URL (expected ws://, wss://, http:// or https://)"),
 (NULL));
 return NULL;
 }
 self->start_us = now_us ();
 while (!self->stop) {
 int rc = run_session (&s);
 if (rc < 0 || self->stop)
 break;
 {
 int i;
 for (i = 0; i < 10 && !self->stop; i++)
 usleep (100000);
 }
 }
 return NULL;
}

/* ---------- GObject / element ---------- */

static void
gst_qp_janus_src_set_property (GObject * object, guint prop_id,
 const GValue * value, GParamSpec * pspec)
{
 GstQpJanusSrc *self = GST_QP_JANUS_SRC (object);
 (void) pspec;
 if (prop_id == PROP_LOCATION) {
 g_free (self->location);
 self->location = g_value_dup_string (value);
 } else if (prop_id == PROP_MAX_BITRATE_KBPS) {
 self->max_bitrate_kbps = g_value_get_int (value);
 }
}

static void
gst_qp_janus_src_get_property (GObject * object, guint prop_id,
 GValue * value, GParamSpec * pspec)
{
 GstQpJanusSrc *self = GST_QP_JANUS_SRC (object);
 (void) pspec;
 if (prop_id == PROP_LOCATION)
 g_value_set_string (value, self->location);
 else if (prop_id == PROP_MAX_BITRATE_KBPS)
 g_value_set_int (value, self->max_bitrate_kbps);
}

static GstStateChangeReturn
gst_qp_janus_src_change_state (GstElement * element,
 GstStateChange transition)
{
 GstQpJanusSrc *self = GST_QP_JANUS_SRC (element);
 GstElementClass *parent =
 GST_ELEMENT_CLASS (gst_qp_janus_src_parent_class);
 switch (transition) {
 case GST_STATE_CHANGE_READY_TO_PAUSED:
 self->stop = 0;
 self->sock = -1;
 self->udp_sock = -1;
 if (pthread_create (&self->thread, NULL, worker,
 self) == 0)
 self->thread_running = TRUE;
 break;
 case GST_STATE_CHANGE_PAUSED_TO_READY:
 self->stop = 1;
 if (self->sock >= 0)
 shutdown (self->sock, SHUT_RDWR);
 if (self->udp_sock >= 0)
 shutdown (self->udp_sock, SHUT_RDWR);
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
gst_qp_janus_src_finalize (GObject * object)
{
 GstQpJanusSrc *self = GST_QP_JANUS_SRC (object);
 g_free (self->location);
 G_OBJECT_CLASS (gst_qp_janus_src_parent_class)->finalize (object);
}

static void
gst_qp_janus_src_class_init (GstQpJanusSrcClass * klass)
{
 GObjectClass *gobject_class = G_OBJECT_CLASS (klass);
 GstElementClass *element_class = GST_ELEMENT_CLASS (klass);
 gobject_class->set_property = gst_qp_janus_src_set_property;
 gobject_class->get_property = gst_qp_janus_src_get_property;
 gobject_class->finalize = gst_qp_janus_src_finalize;
 g_object_class_install_property (gobject_class, PROP_LOCATION,
 g_param_spec_string ("location", "Location",
 "Janus WebSocket URL (wss://host/janus/ws) or WHEP URL (https://host/path)",
 NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
 g_object_class_install_property (gobject_class,
 PROP_MAX_BITRATE_KBPS,
 g_param_spec_int ("max-bitrate-kbps", "Max bitrate kbps",
 "Receiver bitrate cap in kbit/s declared as SDP "
 "b=AS and RTCP REMB; 0 = no declaration",
 0, 100000, 0,
 G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
 element_class->change_state = gst_qp_janus_src_change_state;
 gst_element_class_add_static_pad_template (element_class,
 &video_template);
 gst_element_class_add_static_pad_template (element_class,
 &audio_template);
 gst_element_class_set_static_metadata (element_class,
 "WebRTC Janus/WHEP source", "Source/Video",
 "Receives H.264/Opus from KVM-over-IP device Janus or WHEP",
 "qingping-home");
}

static void
gst_qp_janus_src_init (GstQpJanusSrc * self)
{
 self->location = NULL;
 self->max_bitrate_kbps = 0;
 self->thread_running = FALSE;
 self->stop = 0;
 self->sock = -1;
 self->udp_sock = -1;
 /* Media rate delivery (WHEP): the lag that is still absorbed
 * before the media clock is pulled back is 400 ms. */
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
 GST_DEBUG_CATEGORY_INIT (gst_qp_janus_src_debug, "qpjanussrc",
 0, "KVM-over-IP WebRTC Janus source");
 return gst_element_register (plugin, "qpjanussrc",
 GST_RANK_NONE, GST_TYPE_QP_JANUS_SRC);
}

GST_PLUGIN_DEFINE (GST_VERSION_MAJOR, GST_VERSION_MINOR,
 qpjanussrc, "KVM-over-IP WebRTC Janus source", plugin_init,
 "1.0", "LGPL", "qingping-home", "qingping-home");
