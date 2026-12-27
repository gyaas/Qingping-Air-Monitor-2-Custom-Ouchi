/* KVM-over-IP direct H.264 source for Qingping Air Monitor 2.
 * Connects to kvmd media WebSocket:
 * wss://user:pass@host/api/media/ws?video=h264 (pure mode:
 * binary messages are raw H.264 access units, no header)
 * wss://user:pass@host/api/media/ws (regular mode:
 * server sends a JSON "media" event, client replies with a
 * JSON "start" event, binary frames are [1, key, data...],
 * [255] is pong; client sends binary [0] ping every second)
 * Protocol confirmed from pikvm/kvmd stream_media.js and
 * kvmd/apps/media/server.py. Auth: a #auth_token= fragment
 * (session token from POST /api/auth/login, appended by
 * muse-button) is stripped and sent as a Cookie header;
 * X-KVMD-User / X-KVMD-Passwd headers from URL userinfo are
 * the fallback. Secrets are never logged. TLS certificate verification is off because
 * KVM-over-IP device uses a self-signed certificate (same LAN trust level
 * as the MJPEG path with ssl-strict=false).
 * Output caps: video/x-h264 byte-stream, alignment=au.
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
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <gst/gst.h>
#include <openssl/ssl.h>
#include <openssl/err.h>

GST_DEBUG_CATEGORY_STATIC (gst_qp_kvmd_src_debug);
#define GST_CAT_DEFAULT gst_qp_kvmd_src_debug

#define GST_TYPE_QP_KVMD_SRC (gst_qp_kvmd_src_get_type())
G_DECLARE_FINAL_TYPE (GstQpKvmdSrc, gst_qp_kvmd_src, GST,
 QP_KVMD_SRC, GstElement)

enum { PROP_0, PROP_LOCATION };

struct _GstQpKvmdSrc {
 GstElement element;
 GstPad *srcpad;
 gchar *location;
 pthread_t thread;
 gboolean thread_running;
 volatile int stop;
 volatile int sock;
 gint64 start_us;
};

G_DEFINE_TYPE (GstQpKvmdSrc, gst_qp_kvmd_src, GST_TYPE_ELEMENT);

static GstStaticPadTemplate src_template = GST_STATIC_PAD_TEMPLATE ("src",
 GST_PAD_SRC, GST_PAD_ALWAYS,
 GST_STATIC_CAPS ("video/x-h264, stream-format=(string)byte-stream, "
 "alignment=(string)au"));

/* ---------- small helpers ---------- */

static gint64
now_us (void)
{
 struct timespec ts;
 clock_gettime (CLOCK_MONOTONIC, &ts);
 return (gint64) ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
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

/* ---------- connection ---------- */

typedef struct {
 int fd;
 SSL *ssl;
 SSL_CTX *ctx;
 unsigned char buf[16384];
 int buf_pos;
 int buf_len;
} Conn;

static int
conn_read (Conn * c, unsigned char *out, int want)
{
 int got = 0;
 while (got < want) {
 if (c->buf_pos < c->buf_len) {
 int avail = c->buf_len - c->buf_pos;
 int take = avail < want - got ? avail : want - got;
 memcpy (out + got, c->buf + c->buf_pos, take);
 c->buf_pos += take;
 got += take;
 continue;
 }
 c->buf_pos = 0;
 c->buf_len = 0;
 {
 int r;
 if (c->ssl)
 r = SSL_read (c->ssl, c->buf, sizeof (c->buf));
 else
 r = (int) recv (c->fd, c->buf, sizeof (c->buf), 0);
 if (r <= 0)
 return got > 0 ? got : -1;
 c->buf_len = r;
 }
 }
 return got;
}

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
}

/* Send one masked client WebSocket frame. */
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

/* ---------- H.264 frame handling ---------- */

/* Detect keyframe (IDR or SPS) in an Annex-B access unit. */
static gboolean
annexb_is_key (const unsigned char *p, int len)
{
 int i;
 for (i = 0; i + 4 < len; i++) {
 if (p[i] == 0 && p[i + 1] == 0 &&
 ((p[i + 2] == 1) ||
 (p[i + 2] == 0 && p[i + 3] == 1))) {
 int nal = (p[i + 2] == 1) ? p[i + 3] : p[i + 4];
 int type = nal & 0x1f;
 if (type == 5 || type == 7)
 return TRUE;
 }
 }
 return FALSE;
}

/* Convert AVCC (4-byte lengths) to Annex-B in a new buffer.
 * Returns NULL if the data does not look like AVCC. */
static unsigned char *
avcc_to_annexb (const unsigned char *p, int len, int *out_len)
{
 unsigned char *out = malloc (len + 1024);
 int pos = 0, opos = 0;
 if (!out)
 return NULL;
 while (pos + 4 <= len) {
 guint32 n = ((guint32) p[pos] << 24) | (p[pos + 1] << 16) |
 (p[pos + 2] << 8) | p[pos + 3];
 pos += 4;
 if (n == 0 || pos + (int) n > len) {
 free (out);
 return NULL;
 }
 out = realloc (out, opos + 4 + n + 64);
 if (!out)
 return NULL;
 out[opos++] = 0;
 out[opos++] = 0;
 out[opos++] = 0;
 out[opos++] = 1;
 memcpy (out + opos, p + pos, n);
 opos += (int) n;
 pos += (int) n;
 }
 if (pos != len || opos == 0) {
 free (out);
 return NULL;
 }
 *out_len = opos;
 return out;
}

static GstFlowReturn
push_frame (GstQpKvmdSrc * self, const unsigned char *data, int len,
 int key_hint)
{
 const unsigned char *p = data;
 int plen = len;
 unsigned char *converted = NULL;
 GstBuffer *buf;
 GstMapInfo map;
 gboolean key;

 if (len <= 0)
 return GST_FLOW_OK;
 if (!(len >= 4 && p[0] == 0 && p[1] == 0 &&
 (p[2] == 1 || (p[2] == 0 && p[3] == 1)))) {
 int clen = 0;
 converted = avcc_to_annexb (p, len, &clen);
 if (converted) {
 p = converted;
 plen = clen;
 }
 }
 key = key_hint >= 0 ? (key_hint != 0) : annexb_is_key (p, plen);
 buf = gst_buffer_new_allocate (NULL, plen, NULL);
 if (gst_buffer_map (buf, &map, GST_MAP_WRITE)) {
 memcpy (map.data, p, plen);
 gst_buffer_unmap (buf, &map);
 }
 GST_BUFFER_PTS (buf) =
 (GstClockTime) ((now_us () - self->start_us) * 1000);
 GST_BUFFER_DTS (buf) = GST_BUFFER_PTS (buf);
 if (!key)
 GST_BUFFER_FLAG_SET (buf, GST_BUFFER_FLAG_DELTA_UNIT);
 free (converted);
 return gst_pad_push (self->srcpad, buf);
}

/* ---------- URL parsing ---------- */

typedef struct {
 int tls;
 char host[256];
 char port[16];
 char path[1024];
 char user[256];
 char pass[256];
 char token[512];
 int pure;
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
 p = url + 8;
 strcpy (u->port, "443");
 } else if (strncmp (url, "http://", 7) == 0) {
 u->tls = 0;
 p = url + 7;
 strcpy (u->port, "80");
 } else {
 return -1;
 }
 slash = strchr (p, '/');
 if (!slash) {
 strcpy (u->path, "/api/media/ws?video=h264");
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
 }
 /* authority is p..slash */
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
 /* host[:port], IPv6 literal not expected on this LAN */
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
 if (u->host[0] == '\0')
 return -1;
 u->pure = strstr (u->path, "video=") != NULL;
 return 0;
}

/* ---------- worker thread ---------- */

static int
connect_once (GstQpKvmdSrc * self, const Url * u, Conn * c,
 int *http_status)
{
 struct addrinfo hints;
 struct addrinfo *res = NULL;
 struct addrinfo *ai;
 char req[4096];
 unsigned char key_raw[16];
 char key_b64[64];
 char resp[8192];
 int rlen = 0;
 *http_status = 0;
 memset (c, 0, sizeof (*c));
 c->fd = -1;
 memset (&hints, 0, sizeof (hints));
 hints.ai_family = AF_UNSPEC;
 hints.ai_socktype = SOCK_STREAM;
 if (getaddrinfo (u->host, u->port, &hints, &res) != 0)
 return -1;
 for (ai = res; ai; ai = ai->ai_next) {
 c->fd = socket (ai->ai_family, ai->ai_socktype, ai->ai_protocol);
 if (c->fd < 0)
 continue;
 self->sock = c->fd;
 if (connect (c->fd, ai->ai_addr, ai->ai_addrlen) == 0)
 break;
 close (c->fd);
 c->fd = -1;
 self->sock = -1;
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
 "Sec-WebSocket-Version: 13\r\n",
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
 /* Read response headers. */
 while (rlen < (int) sizeof (resp) - 1) {
 unsigned char ch;
 if (conn_read (c, &ch, 1) != 1)
 goto fail;
 resp[rlen++] = (char) ch;
 if (rlen >= 4 && memcmp (resp + rlen - 4, "\r\n\r\n", 4) == 0)
 break;
 }
 resp[rlen] = '\0';
 if (sscanf (resp, "HTTP/%*s %d", http_status) != 1)
 goto fail;
 if (*http_status != 101)
 goto fail;
 return 0;
fail:
 conn_close (c);
 self->sock = -1;
 return -1;
}

static void *
worker (void *arg)
{
 GstQpKvmdSrc *self = GST_QP_KVMD_SRC (arg);
 Url u;
 GstCaps *caps;
 GstSegment segment;
 int sent_events = 0;

 if (!self->location || parse_url (self->location, &u) < 0) {
 GST_ELEMENT_ERROR (self, RESOURCE, OPEN_READ,
 ("Invalid kvmd URL (expected ws:// or wss://)"), (NULL));
 return NULL;
 }
 self->start_us = now_us ();

 while (!self->stop) {
 Conn c;
 int status = 0;
 int started = u.pure;
 gint64 next_ping;
 unsigned char *frag = NULL;
 int frag_len = 0, frag_cap = 0, frag_opcode = 0;

 if (connect_once (self, &u, &c, &status) < 0) {
 if (self->stop)
 break;
 if (status == 401 || status == 403) {
 GST_ELEMENT_ERROR (self, RESOURCE, OPEN_READ,
 ("Authentication failed (HTTP %d)", status),
 (NULL));
 break;
 }
 /* Transient failure: retry after a second. */
 {
 int i;
 for (i = 0; i < 10 && !self->stop; i++)
 usleep (100000);
 }
 continue;
 }

 if (!sent_events) {
 caps = gst_caps_new_simple ("video/x-h264",
 "stream-format", G_TYPE_STRING, "byte-stream",
 "alignment", G_TYPE_STRING, "au", NULL);
 gst_pad_push_event (self->srcpad, gst_event_new_caps (caps));
 gst_caps_unref (caps);
 gst_segment_init (&segment, GST_FORMAT_TIME);
 gst_pad_push_event (self->srcpad,
 gst_event_new_segment (&segment));
 sent_events = 1;
 }

 next_ping = now_us ();
 while (!self->stop) {
 unsigned char h[2];
 int fin, opcode, masked;
 guint64 plen;
 unsigned char mask[4];
 unsigned char *payload;
 gint64 now = now_us ();

 if (now >= next_ping) {
 unsigned char ping_byte = 0;
 if (ws_send (&c, 2, &ping_byte, 1) < 0)
 break;
 next_ping = now + 1000000;
 }
 /* Poll with a short timeout so ping/stop stay live. */
 {
 fd_set rf;
 struct timeval tv;
 int ready;
 if (c.buf_pos < c.buf_len) {
 ready = 1;
 } else if (c.ssl && SSL_pending (c.ssl) > 0) {
 ready = 1;
 } else {
 FD_ZERO (&rf);
 FD_SET (c.fd, &rf);
 tv.tv_sec = 0;
 tv.tv_usec = 200000;
 ready = select (c.fd + 1, &rf, NULL, NULL, &tv);
 if (ready < 0)
 break;
 if (ready == 0)
 continue;
 }
 }
 if (conn_read (&c, h, 2) != 2)
 break;
 fin = (h[0] & 0x80) != 0;
 opcode = h[0] & 0x0f;
 masked = (h[1] & 0x80) != 0;
 plen = h[1] & 0x7f;
 if (plen == 126) {
 unsigned char e[2];
 if (conn_read (&c, e, 2) != 2)
 break;
 plen = (e[0] << 8) | e[1];
 } else if (plen == 127) {
 unsigned char e[8];
 int j;
 if (conn_read (&c, e, 8) != 8)
 break;
 plen = 0;
 for (j = 0; j < 8; j++)
 plen = (plen << 8) | e[j];
 }
 if (masked && conn_read (&c, mask, 4) != 4)
 break;
 if (plen > 16 * 1024 * 1024)
 break;
 payload = malloc (plen > 0 ? (size_t) plen : 1);
 if (!payload)
 break;
 if (plen > 0 &&
 conn_read (&c, payload, (int) plen) != (int) plen) {
 free (payload);
 break;
 }
 if (masked) {
 guint64 j;
 for (j = 0; j < plen; j++)
 payload[j] ^= mask[j % 4];
 }

 if (opcode == 9) { /* WS ping -> pong */
 ws_send (&c, 10, payload, (int) plen);
 free (payload);
 continue;
 }
 if (opcode == 8) { /* close */
 free (payload);
 break;
 }
 if (opcode == 10) { /* pong */
 free (payload);
 continue;
 }
 /* Data frame, possibly fragmented. */
 if (opcode != 0) {
 frag_opcode = opcode;
 frag_len = 0;
 }
 if (frag_len + (int) plen > frag_cap) {
 frag_cap = (frag_len + (int) plen) * 2 + 1024;
 frag = realloc (frag, frag_cap);
 if (!frag) {
 free (payload);
 break;
 }
 }
 memcpy (frag + frag_len, payload, plen);
 frag_len += (int) plen;
 free (payload);
 if (!fin)
 continue;

 if (frag_opcode == 1) { /* text: JSON events */
 if (!started && frag_len > 0) {
 /* NUL-terminate for strstr. */
 if (frag_len + 1 > frag_cap) {
 frag_cap = frag_len + 1024;
 frag = realloc (frag, frag_cap);
 }
 frag[frag_len] = '\0';
 if (strstr ((char *) frag, "\"media\"")) {
 static const char start_msg[] =
 "{\"event_type\": \"start\", \"event\": "
 "{\"type\": \"video\", \"format\": \"h264\"}}";
 if (ws_send (&c, 1,
 (const unsigned char *) start_msg,
 (int) strlen (start_msg)) < 0)
 break;
 started = 1;
 }
 }
 } else if (frag_opcode == 2) { /* binary */
 GstFlowReturn flow = GST_FLOW_OK;
 if (u.pure) {
 flow = push_frame (self, frag, frag_len, -1);
 } else if (frag_len >= 2 && frag[0] == 1) {
 flow = push_frame (self, frag + 2, frag_len - 2,
 frag[1] ? 1 : 0);
 }
 /* frag[0] == 255 is pong, ignore. */
 if (flow != GST_FLOW_OK && flow != GST_FLOW_FLUSHING)
 break;
 if (flow == GST_FLOW_FLUSHING)
 break;
 }
 frag_len = 0;
 }
 free (frag);
 conn_close (&c);
 self->sock = -1;
 if (!self->stop) {
 int i;
 for (i = 0; i < 10 && !self->stop; i++)
 usleep (100000);
 }
 }
 return NULL;
}

/* ---------- GObject / element ---------- */

static void
gst_qp_kvmd_src_set_property (GObject * object, guint prop_id,
 const GValue * value, GParamSpec * pspec)
{
 GstQpKvmdSrc *self = GST_QP_KVMD_SRC (object);
 (void) pspec;
 if (prop_id == PROP_LOCATION) {
 g_free (self->location);
 self->location = g_value_dup_string (value);
 }
}

static void
gst_qp_kvmd_src_get_property (GObject * object, guint prop_id,
 GValue * value, GParamSpec * pspec)
{
 GstQpKvmdSrc *self = GST_QP_KVMD_SRC (object);
 (void) pspec;
 if (prop_id == PROP_LOCATION)
 g_value_set_string (value, self->location);
}

static GstStateChangeReturn
gst_qp_kvmd_src_change_state (GstElement * element,
 GstStateChange transition)
{
 GstQpKvmdSrc *self = GST_QP_KVMD_SRC (element);
 GstElementClass *parent =
 GST_ELEMENT_CLASS (gst_qp_kvmd_src_parent_class);

 switch (transition) {
 case GST_STATE_CHANGE_READY_TO_PAUSED:
 self->stop = 0;
 self->sock = -1;
 if (pthread_create (&self->thread, NULL, worker, self) == 0)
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
gst_qp_kvmd_src_finalize (GObject * object)
{
 GstQpKvmdSrc *self = GST_QP_KVMD_SRC (object);
 g_free (self->location);
 G_OBJECT_CLASS (gst_qp_kvmd_src_parent_class)->finalize (object);
}

static void
gst_qp_kvmd_src_class_init (GstQpKvmdSrcClass * klass)
{
 GObjectClass *gobject_class = G_OBJECT_CLASS (klass);
 GstElementClass *element_class = GST_ELEMENT_CLASS (klass);
 gobject_class->set_property = gst_qp_kvmd_src_set_property;
 gobject_class->get_property = gst_qp_kvmd_src_get_property;
 gobject_class->finalize = gst_qp_kvmd_src_finalize;
 g_object_class_install_property (gobject_class, PROP_LOCATION,
 g_param_spec_string ("location", "Location",
 "kvmd media WebSocket URL "
 "(wss://user:pass@host/api/media/ws?video=h264)",
 NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
 element_class->change_state = gst_qp_kvmd_src_change_state;
 gst_element_class_add_static_pad_template (element_class,
 &src_template);
 gst_element_class_set_static_metadata (element_class,
 "KVM-over-IP direct H.264 source", "Source/Video",
 "Receives H.264 from kvmd media WebSocket",
 "qingping-home");
}

static void
gst_qp_kvmd_src_init (GstQpKvmdSrc * self)
{
 self->location = NULL;
 self->thread_running = FALSE;
 self->stop = 0;
 self->sock = -1;
 self->srcpad = gst_pad_new_from_static_template (&src_template,
 "src");
 gst_element_add_pad (GST_ELEMENT (self), self->srcpad);
}


/* ---------- qphttpsrc: HTTP(S) MJPEG source ---------- */
/* souphttpsrc cannot send a Cookie from a gst-launch pipeline
 * string on this device (extra-headers Cookie is dropped by
 * libsoup, the cookies GStrv property is not string-settable;
 * both verified on device). KVM-over-IP device /streamer/stream needs the
 * auth_token session cookie, so this element does a plain
 * HTTP GET with Cookie / X-KVMD-* / Basic headers taken from
 * the location URL (#auth_token= fragment and/or userinfo)
 * and pushes the raw body (multipart/x-mixed-replace) to
 * qpmpdemux. Chunked and close-delimited bodies supported. */

#define GST_TYPE_QP_HTTP_SRC (gst_qp_http_src_get_type())
G_DECLARE_FINAL_TYPE (GstQpHttpSrc, gst_qp_http_src, GST,
 QP_HTTP_SRC, GstElement)

struct _GstQpHttpSrc {
 GstElement element;
 GstPad *srcpad;
 gchar *location;
 pthread_t thread;
 gboolean thread_running;
 volatile int stop;
 volatile int sock;
};

G_DEFINE_TYPE (GstQpHttpSrc, gst_qp_http_src, GST_TYPE_ELEMENT);

static GstStaticPadTemplate http_src_template =
 GST_STATIC_PAD_TEMPLATE ("src", GST_PAD_SRC, GST_PAD_ALWAYS,
 GST_STATIC_CAPS ("multipart/x-mixed-replace"));

static int
http_connect (GstQpHttpSrc * self, const Url * u, Conn * c,
 int *http_status, int *chunked)
{
 struct addrinfo hints;
 struct addrinfo *res = NULL;
 struct addrinfo *ai;
 char req[4096];
 char resp[8192];
 int rlen = 0;
 int off;
 *http_status = 0;
 *chunked = 0;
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
 self->sock = c->fd;
 if (connect (c->fd, ai->ai_addr, ai->ai_addrlen) == 0)
 break;
 close (c->fd);
 c->fd = -1;
 self->sock = -1;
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
 off = snprintf (req, sizeof (req),
 "GET %s HTTP/1.1\r\n"
 "Host: %s:%s\r\n"
 "Connection: close\r\n",
 u->path, u->host, u->port);
 if (u->token[0]) {
 off += snprintf (req + off, sizeof (req) - off,
 "Cookie: auth_token=%s\r\n", u->token);
 }
 if (u->user[0]) {
 char plain[600];
 char enc[900];
 int plen = snprintf (plain, sizeof (plain), "%s:%s",
 u->user, u->pass);
 b64_encode ((unsigned char *) plain, plen, enc);
 off += snprintf (req + off, sizeof (req) - off,
 "Authorization: Basic %s\r\n"
 "X-KVMD-User: %s\r\nX-KVMD-Passwd: %s\r\n",
 enc, u->user, u->pass);
 }
 off += snprintf (req + off, sizeof (req) - off, "\r\n");
 if (conn_write_all (c, (unsigned char *) req, off) < 0)
 goto fail;
 while (rlen < (int) sizeof (resp) - 1) {
 unsigned char ch;
 if (conn_read (c, &ch, 1) != 1)
 goto fail;
 resp[rlen++] = (char) ch;
 if (rlen >= 4 &&
 memcmp (resp + rlen - 4, "\r\n\r\n", 4) == 0)
 break;
 }
 resp[rlen] = '\0';
 if (sscanf (resp, "HTTP/%*s %d", http_status) != 1)
 goto fail;
 if (strcasestr (resp, "transfer-encoding: chunked") ||
 strcasestr (resp, "Transfer-Encoding: chunked"))
 *chunked = 1;
 if (*http_status != 200)
 goto fail;
 return 0;
fail:
 conn_close (c);
 self->sock = -1;
 return -1;
}

static GstFlowReturn
http_push (GstQpHttpSrc * self, const unsigned char *data, int len)
{
 GstBuffer *buf;
 GstMapInfo map;
 if (len <= 0)
 return GST_FLOW_OK;
 buf = gst_buffer_new_allocate (NULL, len, NULL);
 if (gst_buffer_map (buf, &map, GST_MAP_WRITE)) {
 memcpy (map.data, data, len);
 gst_buffer_unmap (buf, &map);
 }
 return gst_pad_push (self->srcpad, buf);
}

/* Read one CRLF-terminated line. Returns length or -1. */
static int
http_read_line (Conn * c, char *out, int cap)
{
 int n = 0;
 while (n < cap - 1) {
 unsigned char ch;
 if (conn_read (c, &ch, 1) != 1)
 return -1;
 if (ch == '\n')
 break;
 if (ch != '\r')
 out[n++] = (char) ch;
 }
 out[n] = '\0';
 return n;
}

static void *
http_worker (void *arg)
{
 GstQpHttpSrc *self = GST_QP_HTTP_SRC (arg);
 Url u;
 int sent_events = 0;
 if (!self->location || parse_url (self->location, &u) < 0) {
 GST_ELEMENT_ERROR (self, RESOURCE, OPEN_READ,
 ("Invalid HTTP URL (expected http:// or https://)"),
 (NULL));
 return NULL;
 }
 while (!self->stop) {
 Conn c;
 int status = 0;
 int chunked = 0;
 GstFlowReturn flow = GST_FLOW_OK;
 if (http_connect (self, &u, &c, &status, &chunked) < 0) {
 if (self->stop)
 break;
 if (status == 401 || status == 403) {
 GST_ELEMENT_ERROR (self, RESOURCE, OPEN_READ,
 ("Authentication failed (HTTP %d)",
 status), (NULL));
 break;
 }
 {
 int i;
 for (i = 0; i < 10 && !self->stop; i++)
 usleep (100000);
 }
 continue;
 }
 if (!sent_events) {
 GstCaps *caps = gst_caps_new_simple (
 "multipart/x-mixed-replace", NULL);
 GstSegment segment;
 gst_pad_push_event (self->srcpad,
 gst_event_new_caps (caps));
 gst_caps_unref (caps);
 gst_segment_init (&segment, GST_FORMAT_TIME);
 gst_pad_push_event (self->srcpad,
 gst_event_new_segment (&segment));
 sent_events = 1;
 }
 while (!self->stop && flow == GST_FLOW_OK) {
 unsigned char buf[16384];
 if (chunked) {
 char line[128];
 long size;
 long left;
 if (http_read_line (&c, line, sizeof (line)) < 0)
 break;
 size = strtol (line, NULL, 16);
 if (size <= 0)
 break;
 left = size;
 while (left > 0 && !self->stop &&
 flow == GST_FLOW_OK) {
 int want = left < (long) sizeof (buf) ?
 (int) left : (int) sizeof (buf);
 int got = conn_read (&c, buf, want);
 if (got <= 0) {
 flow = GST_FLOW_ERROR;
 break;
 }
 flow = http_push (self, buf, got);
 left -= got;
 }
 if (http_read_line (&c, line, sizeof (line)) < 0)
 break;
 } else {
 int got;
 if (c.buf_pos < c.buf_len) {
 got = conn_read (&c, buf, sizeof (buf));
 } else {
 fd_set rf;
 struct timeval tv;
 int ready;
 if (c.ssl && SSL_pending (c.ssl) > 0) {
 got = conn_read (&c, buf, sizeof (buf));
 } else {
 FD_ZERO (&rf);
 FD_SET (c.fd, &rf);
 tv.tv_sec = 0;
 tv.tv_usec = 200000;
 ready = select (c.fd + 1, &rf, NULL,
 NULL, &tv);
 if (ready < 0)
 break;
 if (ready == 0)
 continue;
 /* Read whatever is buffered: use the
 * Conn buffer directly to avoid
 * blocking for a full 16KB. */
 c.buf_pos = 0;
 c.buf_len = 0;
 if (c.ssl)
 c.buf_len = SSL_read (c.ssl, c.buf,
 sizeof (c.buf));
 else
 c.buf_len = (int) recv (c.fd, c.buf,
 sizeof (c.buf), 0);
 if (c.buf_len <= 0)
 break;
 got = conn_read (&c, buf, sizeof (buf));
 }
 }
 if (got <= 0)
 break;
 flow = http_push (self, buf, got);
 }
 }
 conn_close (&c);
 self->sock = -1;
 if (!self->stop) {
 int i;
 for (i = 0; i < 10 && !self->stop; i++)
 usleep (100000);
 }
 }
 return NULL;
}

static void
gst_qp_http_src_set_property (GObject * object, guint prop_id,
 const GValue * value, GParamSpec * pspec)
{
 GstQpHttpSrc *self = GST_QP_HTTP_SRC (object);
 (void) pspec;
 if (prop_id == PROP_LOCATION) {
 g_free (self->location);
 self->location = g_value_dup_string (value);
 }
}

static void
gst_qp_http_src_get_property (GObject * object, guint prop_id,
 GValue * value, GParamSpec * pspec)
{
 GstQpHttpSrc *self = GST_QP_HTTP_SRC (object);
 (void) pspec;
 if (prop_id == PROP_LOCATION)
 g_value_set_string (value, self->location);
}

static GstStateChangeReturn
gst_qp_http_src_change_state (GstElement * element,
 GstStateChange transition)
{
 GstQpHttpSrc *self = GST_QP_HTTP_SRC (element);
 GstElementClass *parent =
 GST_ELEMENT_CLASS (gst_qp_http_src_parent_class);
 switch (transition) {
 case GST_STATE_CHANGE_READY_TO_PAUSED:
 self->stop = 0;
 self->sock = -1;
 if (pthread_create (&self->thread, NULL,
 http_worker, self) == 0)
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
gst_qp_http_src_finalize (GObject * object)
{
 GstQpHttpSrc *self = GST_QP_HTTP_SRC (object);
 g_free (self->location);
 G_OBJECT_CLASS (gst_qp_http_src_parent_class)->finalize (object);
}

static void
gst_qp_http_src_class_init (GstQpHttpSrcClass * klass)
{
 GObjectClass *gobject_class = G_OBJECT_CLASS (klass);
 GstElementClass *element_class = GST_ELEMENT_CLASS (klass);
 gobject_class->set_property = gst_qp_http_src_set_property;
 gobject_class->get_property = gst_qp_http_src_get_property;
 gobject_class->finalize = gst_qp_http_src_finalize;
 g_object_class_install_property (gobject_class, PROP_LOCATION,
 g_param_spec_string ("location", "Location",
 "HTTP(S) MJPEG URL "
 "(https://host/streamer/stream#auth_token=...)",
 NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
 element_class->change_state = gst_qp_http_src_change_state;
 gst_element_class_add_static_pad_template (element_class,
 &http_src_template);
 gst_element_class_set_static_metadata (element_class,
 "KVM-over-IP device MJPEG HTTP source", "Source/Video",
 "Receives MJPEG over HTTP with session cookie",
 "qingping-home");
}

static void
gst_qp_http_src_init (GstQpHttpSrc * self)
{
 self->location = NULL;
 self->thread_running = FALSE;
 self->stop = 0;
 self->sock = -1;
 self->srcpad = gst_pad_new_from_static_template (
 &http_src_template, "src");
 gst_element_add_pad (GST_ELEMENT (self), self->srcpad);
}

static gboolean
plugin_init (GstPlugin * plugin)
{
 GST_DEBUG_CATEGORY_INIT (gst_qp_kvmd_src_debug, "qpkvmdsrc", 0,
 "KVM-over-IP direct H.264 source");
 if (!gst_element_register (plugin, "qphttpsrc",
 GST_RANK_NONE, GST_TYPE_QP_HTTP_SRC))
 return FALSE;
 return gst_element_register (plugin, "qpkvmdsrc",
 GST_RANK_NONE, GST_TYPE_QP_KVMD_SRC);
}

GST_PLUGIN_DEFINE (GST_VERSION_MAJOR, GST_VERSION_MINOR,
 qpkvmdsrc, "KVM-over-IP direct H.264 source", plugin_init,
 "1.0", "LGPL", "qingping-home", "qingping-home");
