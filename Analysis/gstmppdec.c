/* Rockchip MPP H.264 decoder element for Qingping Air Monitor 2.
 * Sink: video/x-h264 (byte-stream or avc, alignment=au)
 * Src: video/x-raw NV12, or RGBx with out-format=RGBx (RGA)
 * ASCII only. */
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdio.h>
#include <time.h>
#include <pthread.h>
#include <gst/gst.h>
#include "rk_mpi.h"
#include "mpp_frame.h"
#include "mpp_packet.h"
#include "mpp_buffer.h"


/* librga legacy API (device rga_api 1.3.1, verified on device:
 * NV12 1920x1080 -> 640x360 virAddr blit at ~110fps). */
typedef struct { int xoffset, yoffset, width, height, wstride, hstride, format, size; } QpRgaRect;
typedef struct { int f, sr, sg, sb, orr, og, ob; } QpRgaNn;
typedef struct { int en, mode, l0l, l0h, l1l, l1h; } QpRgaDither;
typedef struct {
 int fd; void *virAddr; void *phyAddr; unsigned hnd; int format;
 QpRgaRect rect; unsigned int blend; int bufferSize; int rotation;
 int color; int testLog; int mmuFlag;
 int colorkey_en, colorkey_mode, colorkey_max, colorkey_min;
 int scale_mode, color_space_mode, sync_mode;
 QpRgaNn nn; QpRgaDither dither; int rop_code, rd_mode;
 unsigned short is_10b_compact, is_10b_endian;
 int in_fence_fd, out_fence_fd; int core, priority;
 unsigned short enable; int handle; char reserve[1024];
} QpRgaInfo;
int c_RkRgaInit (void);
int c_RkRgaBlit (QpRgaInfo * src, QpRgaInfo * dst, QpRgaInfo * src1);
#define QP_RK_FORMAT_NV12 0xa00
/* RK_FORMAT enum << 8 (RGBA=0, RGBX=1, NV12=0xa); RGBX memory
 * order R,G,B,X matches Gst RGBx. Verified on device. */
#define QP_RK_FORMAT_RGBX 0x100

GST_DEBUG_CATEGORY_STATIC (gst_mpp_dec_debug);
#define GST_CAT_DEFAULT gst_mpp_dec_debug

#define GST_TYPE_MPP_DEC (gst_mpp_dec_get_type())
G_DECLARE_FINAL_TYPE (GstMppDec, gst_mpp_dec, GST, MPP_DEC, GstElement)

struct _GstMppDec {
 GstElement element;
 GstPad *sinkpad;
 GstPad *srcpad;
 MppCtx ctx;
 MppApi *mpi;
 MppPacket packet;
 gboolean is_avc;
 guint8 *sps_pps; /* annexb SPS+PPS from codec_data */
 gsize sps_pps_len;
 gint fps_n, fps_d;
 gint width, height;
 gboolean caps_sent;
 GstEvent *pending_segment; /* held until src caps are sent */
 guint64 frames_out;
 gint out_width, out_height; /* 0 = native size */
 gboolean out_rgbx; /* RGA NV12 -> RGBx, skips videoconvert */
 gboolean rga_tried, rga_ok;
 gboolean seen_idr; /* drop AUs until first IDR (green guard) */
 /* Diagnostics : counters logged every 5 s to
 * /tmp/qpdec.log (RAM). in = AUs received, out = frames
 * pushed, err = concealment frames dropped, preidr = AUs
 * dropped before first IDR, rga_max_us / push_max_us =
 * slowest RGA blit / downstream push in the window,
 * gap_max_ms / gaps50 = output interval extremes. This
 * separates decoder drops from queue/sink drops when
 * compared with qpabr.log (source output) and qpdiag
 * counters (queue output / sink arrival). */
 guint64 diag_in, diag_out, diag_err, diag_preidr;
 /* err split: put_fail = AUs decode_put_packet never
 * accepted (dropped before MPP), put_retries = total
 * full-queue retries, errinfo/discard counted apart, and
 * err runs logged with frame PTS so the exact AU range
 * can be matched against the source segment samples. */
 guint64 diag_put_fail, diag_put_retries;
 guint64 diag_errinfo, diag_discard;
 gint diag_put_last_ret;
 gint64 diag_err_run_start_pts, diag_err_run_last_pts;
 guint64 diag_err_run_len;
 gint64 diag_last_in_pts;
 gsize diag_last_in_len;
 guint diag_last_in_nals;
 gboolean disable_error; /* MPP_DEC_SET_DISABLE_ERROR */
 gboolean immediate_out; /* MPP_DEC_SET_IMMEDIATE_OUT */
 /* reorder buffer, only used with immediate_out:
 * IMMEDIATE_OUT releases frames in decode order, which
 * is presentation order only when the stream has no
 * B-frames (BBB/Tears/WHEP). Envivio DASH has B-frames
 * (I P B B B P..., PTS jumps +160 ms then back), so
 * displaying decode order jumped the picture forward
 * and back every GOP (0.2 s flow, stop, fast repeat),
 * while immediate_out off held frames in the DPB and
 * released them in bursts (output gap about 290 ms).
 * Holding decoded buffers here and releasing them in
 * PTS order once a newer frame 250 ms ahead has
 * arrived gives both: no DPB burst, correct order.
 * Cost is a constant 250 ms delay on the paths that
 * enable immediate_out (DASH and WHEP only). */
 GList *reorder; /* GstBuffer, PTS ascending */
 gint64 reorder_max_pts;
 gint64 reorder_anchor_pts; /* PTS of first held frame */
 gint64 reorder_anchor_us; /* wall time to release it */
 /* Release thread: checking the schedule only on frame
 * arrival quantized releases to arrival times and still
 * burst (gap_max about 115 ms on Envivio/WHEP), so a
 * thread waits until each frame is due. */
 pthread_t reorder_thread;
 gboolean reorder_thread_running;
 volatile int reorder_stop;
 pthread_mutex_t reorder_lock;
 pthread_cond_t reorder_cond;
 /* Output PTS continuity: frames the decoder swallowed
 * without output (PTS jumps over one frame duration). */
 gint64 diag_last_out_pts;
 guint64 diag_pts_missing, diag_pts_gap_max;
 guint64 diag_last_out, diag_last_in;
 gint64 diag_last_log_us, diag_last_push_us;
 gint64 diag_rga_max_us, diag_push_max_us;
 gint64 diag_gap_max_ms;
 guint diag_gaps50;
 guint diag_in_w, diag_in_h, diag_out_w, diag_out_h;
};

static gint64
qp_now_us (void)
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
diag_maybe_log (GstMppDec * self)
{
 gint64 now = qp_now_us ();
 FILE *f;
 if (self->diag_last_log_us == 0) {
 self->diag_last_log_us = now;
 return;
 }
 if (now - self->diag_last_log_us < 5000000)
 return;
 f = qp_log_enabled () ? fopen ("/tmp/qpdec.log", "a") : NULL;
 if (f) {
 double secs = (now - self->diag_last_log_us) / 1000000.0;
 fprintf (f, "qpdec in=%llu out=%llu err=%llu preidr=%llu "
 "put_fail=%llu put_retries=%llu put_last_ret=%d "
 "errinfo=%llu discard=%llu "
 "pts_missing=%llu pts_gap_max=%llu "
 "in_fps=%.1f out_fps=%.1f size=%ux%u->%ux%u "
 "rga_max_us=%lld push_max_us=%lld gap_max_ms=%lld "
 "gaps50=%u\n",
 (unsigned long long) self->diag_in,
 (unsigned long long) self->diag_out,
 (unsigned long long) self->diag_err,
 (unsigned long long) self->diag_preidr,
 (unsigned long long) self->diag_put_fail,
 (unsigned long long) self->diag_put_retries,
 self->diag_put_last_ret,
 (unsigned long long) self->diag_errinfo,
 (unsigned long long) self->diag_discard,
 (unsigned long long) self->diag_pts_missing,
 (unsigned long long) self->diag_pts_gap_max,
 secs > 0 ? (self->diag_in - self->diag_last_in) / secs : 0.0,
 secs > 0 ? (self->diag_out - self->diag_last_out) / secs : 0.0,
 self->diag_in_w, self->diag_in_h,
 self->diag_out_w, self->diag_out_h,
 (long long) self->diag_rga_max_us,
 (long long) self->diag_push_max_us,
 (long long) self->diag_gap_max_ms,
 self->diag_gaps50);
 fclose (f);
 }
 self->diag_last_log_us = now;
 self->diag_last_in = self->diag_in;
 self->diag_last_out = self->diag_out;
 self->diag_rga_max_us = 0;
 self->diag_push_max_us = 0;
 self->diag_gap_max_ms = 0;
 self->diag_gaps50 = 0;
}

G_DEFINE_TYPE (GstMppDec, gst_mpp_dec, GST_TYPE_ELEMENT);

static GstStaticPadTemplate sink_template = GST_STATIC_PAD_TEMPLATE ("sink",
 GST_PAD_SINK, GST_PAD_ALWAYS,
 /* No width/height/framerate here: rtph264depay caps do not
 * carry them, and requiring them makes caps negotiation
 * fail (intersection stays unfixed, decodebin then reports
 * a missing decoder). Real size comes from MPP frames. */
 GST_STATIC_CAPS ("video/x-h264, "
 "stream-format = (string) { byte-stream, avc }, "
 "alignment = (string) au"));

static GstStaticPadTemplate src_template = GST_STATIC_PAD_TEMPLATE ("src",
 GST_PAD_SRC, GST_PAD_ALWAYS,
 GST_STATIC_CAPS ("video/x-raw, format = (string) { NV12, RGBx }, "
 "width = (int) [ 16, 4096 ], height = (int) [ 16, 4096 ], "
 "framerate = (fraction) [ 0/1, 240/1 ]"));

static void clear_reorder (GstMppDec * self);
static void reorder_thread_start (GstMppDec * self);
static void reorder_thread_stop (GstMppDec * self);

static gboolean
mpp_start (GstMppDec * self)
{
 if (self->ctx)
 return TRUE;
 if (mpp_create (&self->ctx, &self->mpi) != MPP_OK)
 return FALSE;
 if (mpp_init (self->ctx, MPP_CTX_DEC, MPP_VIDEO_CodingAVC) != MPP_OK) {
 mpp_destroy (self->ctx);
 self->ctx = NULL;
 return FALSE;
 }
 RK_U32 split = 0; /* we feed whole AUs */
 self->mpi->control (self->ctx, MPP_DEC_SET_PARSER_SPLIT_MODE, &split);
 if (self->disable_error) {
 /* the Akamai BBB DASH stream (High profile,
 * pic_order_cnt_type=2, frame_num 4 bits) makes MPP
 * mark whole GOP tails as errinfo frames although
 * the AUs are intact (put_fail=0, AU sizes match the
 * source samples, ffmpeg decodes cleanly). Dropping
 * those frames jumped the picture by up to 56
 * frames. MPP_DEC_SET_DISABLE_ERROR turns off the
 * sw/hw error marking; the output frames then match
 * the reference decode (mean Y/U/V identical, a few
 * extreme pixels in one small area). Measured on
 * device 2026-12-27: BBB 480x270 err 573/65 s -> 0,
 * out 30 fps, output gap max 2 s -> 0.36 s. A few
 * frames are still swallowed at the same spots
 * (pts_missing in the diag log), so small skips
 * remain. Only enabled for DASH in VideoLayer.qml:
 * live paths (RTSP/WebRTC/Direct) keep errinfo
 * dropping so packet loss freezes instead of
 * showing concealment pictures. */
 RK_U32 v = 1;
 MPP_RET r = self->mpi->control (self->ctx,
 MPP_DEC_SET_DISABLE_ERROR, &v);
 FILE *f = qp_log_enabled () ? fopen ("/tmp/qpdec.log", "a") : NULL;
 if (f) {
 fprintf (f, "qpdec disable-error control ret=%d\n",
 (int) r);
 fclose (f);
 }
 }
 if (self->immediate_out) {
 /* Tears of Steel DASH (Constrained Baseline,
 * max_num_ref_frames=16 in SPS) decoded with err=0
 * and no missing PTS, but MPP held frames in its DPB
 * and released them in bursts: output gap max was a
 * steady 707 ms (about 17 frames at 24 fps) in every
 * 5 s diag window while AU input was smooth, so the
 * picture froze about 0.7 s then jumped, and the
 * leaky post-decoder queue dropped part of each
 * burst (qpdiag post fell behind pre by about
 * 0.8 fps). BBB (max_num_ref_frames=2) did not show
 * this. IMMEDIATE_OUT makes MPP output each frame
 * as soon as it is decoded instead of waiting for
 * the DPB reorder delay. Only enabled for DASH in
 * VideoLayer.qml, same as disable-error: live paths
 * keep the default output timing. */
 RK_U32 v = 1;
 MPP_RET r = self->mpi->control (self->ctx,
 MPP_DEC_SET_IMMEDIATE_OUT, &v);
 FILE *f = qp_log_enabled () ? fopen ("/tmp/qpdec.log", "a") : NULL;
 if (f) {
 fprintf (f, "qpdec immediate-out control ret=%d\n",
 (int) r);
 fclose (f);
 }
 }
 reorder_thread_start (self);
 mpp_packet_init (&self->packet, NULL, 0);
 self->caps_sent = FALSE;
 self->frames_out = 0;
 GST_INFO_OBJECT (self, "mpp decoder started");
 return TRUE;
}

static void
mpp_stop (GstMppDec * self)
{
 reorder_thread_stop (self);
 clear_reorder (self);
 if (self->packet) {
 mpp_packet_deinit (&self->packet);
 self->packet = NULL;
 }
 if (self->ctx) {
 mpp_destroy (self->ctx);
 self->ctx = NULL;
 self->mpi = NULL;
 }
}

/* Parse avcC codec_data into annexb SPS/PPS block. */
static void
parse_codec_data (GstMppDec * self, GstBuffer * buf)
{
 GstMapInfo map;
 g_free (self->sps_pps);
 self->sps_pps = NULL;
 self->sps_pps_len = 0;
 if (!buf || !gst_buffer_map (buf, &map, GST_MAP_READ))
 return;
 if (map.size >= 7) {
 const guint8 *p = map.data;
 gsize cap = map.size + 64;
 guint8 *out = g_malloc (cap);
 gsize olen = 0;
 int nsps = p[5] & 0x1f;
 gsize off = 6;
 int i;
 for (i = 0; i < nsps && off + 2 <= map.size; i++) {
 gsize len = (p[off] << 8) | p[off + 1];
 off += 2;
 if (off + len > map.size)
 break;
 out[olen++] = 0; out[olen++] = 0; out[olen++] = 0; out[olen++] = 1;
 memcpy (out + olen, p + off, len);
 olen += len;
 off += len;
 }
 if (off < map.size) {
 int npps = p[off++];
 for (i = 0; i < npps && off + 2 <= map.size; i++) {
 gsize len = (p[off] << 8) | p[off + 1];
 off += 2;
 if (off + len > map.size)
 break;
 out[olen++] = 0; out[olen++] = 0; out[olen++] = 0; out[olen++] = 1;
 memcpy (out + olen, p + off, len);
 olen += len;
 off += len;
 }
 }
 if (olen > 0) {
 self->sps_pps = out;
 self->sps_pps_len = olen;
 } else {
 g_free (out);
 }
 }
 gst_buffer_unmap (buf, &map);
}

static gboolean
sink_setcaps (GstMppDec * self, GstCaps * caps)
{
 GstStructure *s = gst_caps_get_structure (caps, 0);
 const gchar *fmt = gst_structure_get_string (s, "stream-format");
 self->is_avc = (fmt && strcmp (fmt, "avc") == 0);
 gst_structure_get_int (s, "width", &self->width);
 gst_structure_get_int (s, "height", &self->height);
 if (!gst_structure_get_fraction (s, "framerate", &self->fps_n, &self->fps_d)
 || self->fps_n == 0) {
 self->fps_n = 30;
 self->fps_d = 1;
 }
 const GValue *cd = gst_structure_get_value (s, "codec_data");
 if (cd && GST_VALUE_HOLDS_BUFFER (cd))
 parse_codec_data (self, gst_value_get_buffer (cd));
 GST_INFO_OBJECT (self, "sink caps avc=%d %dx%d fps %d/%d sps_pps %lu",
 self->is_avc, self->width, self->height, self->fps_n, self->fps_d,
 (unsigned long) self->sps_pps_len);
 return TRUE;
}

static GstFlowReturn release_buffer (GstMppDec * self,
 GstBuffer * out, gint64 pts);
static GstFlowReturn flush_reorder (GstMppDec * self,
 gboolean all);

static GstFlowReturn
push_frame (GstMppDec * self, MppFrame frame)
{
 guint w = mpp_frame_get_width (frame);
 guint h = mpp_frame_get_height (frame);
 guint hor = mpp_frame_get_hor_stride (frame);
 guint ver = mpp_frame_get_ver_stride (frame);
 MppBuffer mbuf = mpp_frame_get_buffer (frame);
 if (!mbuf || w == 0 || h == 0)
 return GST_FLOW_OK;
 /* Optional RGA hardware downscale (out-width/out-height).
 * Avoids the full-size CPU copy + convert/scale chain that
 * limited 1080p playback to a few fps on device. */
 gboolean want_rgbx = self->out_rgbx;
 /* out-width/out-height are an upper cap, not a target
 * size : input at or below the cap keeps its native
 * size. Upscaling 480x270 DASH to 640x360 RGBx cost
 * 27.65 MB/s of RGA writes, queue memory and GPU texture
 * upload; native 480x270 RGBx is 15.55 MB/s (-44%) and
 * Qt scales the texture to the display box anyway.
 * Input above the cap is scaled down to fit, keeping
 * aspect, with even dimensions. */
 guint cap_w = w, cap_h = h;
 if (self->out_width > 0 && self->out_height > 0
 && ((gint) w > self->out_width
 || (gint) h > self->out_height)) {
 if ((guint64) self->out_width * h
 <= (guint64) self->out_height * w) {
 cap_w = (guint) self->out_width;
 cap_h = (guint) ((guint64) h * cap_w / w);
 } else {
 cap_h = (guint) self->out_height;
 cap_w = (guint) ((guint64) w * cap_h / h);
 }
 cap_w &= ~1u;
 cap_h &= ~1u;
 if (cap_w < 16) cap_w = 16;
 if (cap_h < 16) cap_h = 16;
 }
 gboolean use_rga = (cap_w != w || cap_h != h) || want_rgbx;
 if (use_rga && !self->rga_tried) {
 self->rga_tried = TRUE;
 self->rga_ok = (c_RkRgaInit () == 0);
 }
 if (use_rga && !self->rga_ok)
 use_rga = FALSE;
 guint ow = use_rga ? cap_w : w;
 guint oh = use_rga ? cap_h : h;
 self->diag_in_w = w; self->diag_in_h = h;
 self->diag_out_w = ow; self->diag_out_h = oh;
 const gchar *out_fmt = want_rgbx ? "RGBx" : "NV12";
 if (!self->caps_sent || (gint) ow != self->width || (gint) oh != self->height) {
 GstCaps *caps;
 /* Held reorder frames carry the old size; release
 * them before the new caps go out (WHEP resolution
 * switch). */
 flush_reorder (self, TRUE);
 caps = gst_caps_new_simple ("video/x-raw",
 "format", G_TYPE_STRING, out_fmt,
 "width", G_TYPE_INT, (gint) ow,
 "height", G_TYPE_INT, (gint) oh,
 "framerate", GST_TYPE_FRACTION, self->fps_n, self->fps_d,
 "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1, NULL);
 gst_pad_set_caps (self->srcpad, caps);
 gst_caps_unref (caps);
 self->width = ow;
 self->height = oh;
 self->caps_sent = TRUE;
 if (self->pending_segment) {
 gst_pad_push_event (self->srcpad, self->pending_segment);
 self->pending_segment = NULL;
 }
 }
 gsize out_size = want_rgbx ? (gsize) ow * oh * 4
 : (gsize) ow * oh * 3 / 2;
 GstBuffer *out = gst_buffer_new_allocate (NULL, out_size, NULL);
 GstMapInfo map;
 gst_buffer_map (out, &map, GST_MAP_WRITE);
 const guint8 *src = mpp_buffer_get_ptr (mbuf);
 gboolean done = FALSE;
 if (use_rga) {
 QpRgaInfo rs, rd;
 memset (&rs, 0, sizeof (rs));
 memset (&rd, 0, sizeof (rd));
 rs.fd = -1; rs.virAddr = (void *) src;
 rs.format = QP_RK_FORMAT_NV12; rs.mmuFlag = 1;
 /* sync_mode=1: wait for the blit. Async (0) let the
 * decoder reuse the source frame buffer while RGA was
 * still reading it, producing green frames (YUV zero)
 * on channel switch / at stream start . */
 rs.sync_mode = 1;
 rs.rect.width = w; rs.rect.height = h;
 rs.rect.wstride = hor; rs.rect.hstride = ver;
 rs.rect.format = QP_RK_FORMAT_NV12;
 rd.fd = -1; rd.virAddr = map.data;
 rd.format = want_rgbx ? QP_RK_FORMAT_RGBX : QP_RK_FORMAT_NV12;
 rd.mmuFlag = 1;
 rd.sync_mode = 1;
 rd.rect.width = ow; rd.rect.height = oh;
 rd.rect.wstride = ow; rd.rect.hstride = oh;
 rd.rect.format = rd.format;
 {
 gint64 t0 = qp_now_us ();
 done = (c_RkRgaBlit (&rs, &rd, NULL) == 0);
 gint64 dt = qp_now_us () - t0;
 if (dt > self->diag_rga_max_us)
 self->diag_rga_max_us = dt;
 }
 if (!done)
 self->rga_ok = FALSE; /* fall back below, caps already small:
 CPU scale path fills via nearest */
 }
 if (!done && want_rgbx) {
 /* CPU NV12 -> RGBx fallback (BT.601 limited), nearest
 * neighbor when downscaling. Only if RGA is unavailable. */
 guint y, x;
 for (y = 0; y < oh; y++) {
 guint sy = (guint) ((gsize) y * h / oh);
 for (x = 0; x < ow; x++) {
 guint sx = (guint) ((gsize) x * w / ow);
 gint yy = src[(gsize) sy * hor + sx];
 const guint8 *uv = src + (gsize) hor * ver
 + (gsize) (sy / 2) * hor + (sx & ~1u);
 gint u = uv[0] - 128, v = uv[1] - 128;
 gint r = yy + (359 * v >> 8);
 gint g = yy - (88 * u >> 8) - (183 * v >> 8);
 gint b = yy + (454 * u >> 8);
 guint8 *d = map.data + ((gsize) y * ow + x) * 4;
 d[0] = r < 0 ? 0 : r > 255 ? 255 : r;
 d[1] = g < 0 ? 0 : g > 255 ? 255 : g;
 d[2] = b < 0 ? 0 : b > 255 ? 255 : b;
 d[3] = 255;
 }
 }
 done = TRUE;
 }
 if (!done) {
 /* CPU copy, nearest-neighbor when downscaling. */
 guint y;
 for (y = 0; y < oh; y++) {
 guint sy = (guint) ((gsize) y * h / oh);
 guint x;
 if (ow == w) {
 memcpy (map.data + (gsize) y * ow, src + (gsize) sy * hor, ow);
 } else {
 for (x = 0; x < ow; x++)
 map.data[(gsize) y * ow + x] =
 src[(gsize) sy * hor + (gsize) x * w / ow];
 }
 }
 const guint8 *uv_src = src + (gsize) hor * ver;
 guint8 *uv_dst = map.data + (gsize) ow * oh;
 for (y = 0; y < oh / 2; y++) {
 guint sy = (guint) ((gsize) y * (h / 2) / (oh / 2));
 guint x;
 if (ow == w) {
 memcpy (uv_dst + (gsize) y * ow, uv_src + (gsize) sy * hor, ow);
 } else {
 for (x = 0; x < ow; x++)
 uv_dst[(gsize) y * ow + x] =
 uv_src[(gsize) sy * hor + (gsize) x * w / ow];
 }
 }
 }
 gst_buffer_unmap (out, &map);
 RK_S64 pts = mpp_frame_get_pts (frame);
 if (pts >= 0)
 GST_BUFFER_PTS (out) = (GstClockTime) pts;
 if (self->fps_n > 0)
 GST_BUFFER_DURATION (out) =
 gst_util_uint64_scale_int (GST_SECOND, self->fps_d, self->fps_n);
 self->frames_out++;
 if (self->immediate_out && pts >= 0) {
 GList *it;
 pthread_mutex_lock (&self->reorder_lock);
 if (!self->reorder) {
 self->reorder_anchor_pts = pts;
 self->reorder_anchor_us = qp_now_us () + 250000;
 }
 if (pts > self->reorder_max_pts)
 self->reorder_max_pts = pts;
 for (it = self->reorder; it; it = it->next) {
 if ((gint64) GST_BUFFER_PTS (it->data) > pts)
 break;
 }
 self->reorder = g_list_insert_before (self->reorder,
 it, out);
 pthread_cond_signal (&self->reorder_cond);
 pthread_mutex_unlock (&self->reorder_lock);
 return GST_FLOW_OK;
 }
 return release_buffer (self, out, pts);
}

/* Push one decoded buffer downstream and update the output
 * diagnostics. With the reorder buffer this runs in PTS
 * (presentation) order, so pts_missing/gap measure what the
 * sink actually receives. */
static GstFlowReturn
release_buffer (GstMppDec * self, GstBuffer * out, gint64 pts)
{
 gint64 t0 = qp_now_us ();
 GstFlowReturn flow = gst_pad_push (self->srcpad, out);
 gint64 dt = qp_now_us () - t0;
 if (dt > self->diag_push_max_us)
 self->diag_push_max_us = dt;
 if (self->diag_last_push_us > 0) {
 gint64 gap_ms = (t0 - self->diag_last_push_us) / 1000;
 if (gap_ms > self->diag_gap_max_ms)
 self->diag_gap_max_ms = gap_ms;
 if (gap_ms > 50)
 self->diag_gaps50++;
 }
 self->diag_last_push_us = t0;
 self->diag_out++;
 if (pts >= 0 && self->fps_n > 0) {
 gint64 dur = (gint64) gst_util_uint64_scale_int (
 GST_SECOND, self->fps_d, self->fps_n);
 if (self->diag_last_out_pts > 0 && dur > 0
 && pts > self->diag_last_out_pts + dur * 3 / 2) {
 guint64 miss = (guint64) ((pts
 - self->diag_last_out_pts + dur / 2) / dur) - 1;
 self->diag_pts_missing += miss;
 if (miss > self->diag_pts_gap_max)
 self->diag_pts_gap_max = miss;
 /* count only, no per-gap log line (see
 * the RTSP note in the change). */
 }
 if (pts > self->diag_last_out_pts)
 self->diag_last_out_pts = pts;
 }
 diag_maybe_log (self);
 return flow;
}

/* Release held frames in PTS order, paced by the wall
 * clock: the first held frame goes out 250 ms after it was
 * decoded (covers Envivio B-frame reorder span of 160 ms)
 * and each following frame at its PTS offset from it.
 * Releasing purely on newer-frame arrival burst 2-3 frames
 * every 160-200 ms (measured gap_max 196-276 ms), because
 * B-frame PTS in decode order jumps ahead then back; the
 * wall schedule spreads them at the frame rate. Checks run
 * on each decoded frame arrival (about every frame
 * interval). More than 16 held, or all on flush, overrides
 * the schedule so a stall or PTS jump cannot wedge it. */
static GstFlowReturn
flush_reorder_locked (GstMppDec * self, gboolean all)
{
 GstFlowReturn flow = GST_FLOW_OK;
 while (self->reorder) {
 GstBuffer *out = self->reorder->data;
 gint64 pts = (gint64) GST_BUFFER_PTS (out);
 gint64 due_us = self->reorder_anchor_us
 + (pts - self->reorder_anchor_pts) / 1000;
 if (!all && due_us > qp_now_us () + 1000000) {
 /* PTS jumped forward (segment discontinuity):
 * re-anchor instead of holding frames for the
 * whole jump. */
 self->reorder_anchor_pts = pts;
 self->reorder_anchor_us = qp_now_us () + 250000;
 due_us = self->reorder_anchor_us;
 }
 if (!all && qp_now_us () < due_us
 && g_list_length (self->reorder) <= 16)
 break;
 self->reorder = g_list_delete_link (self->reorder,
 self->reorder);
 flow = release_buffer (self, out, pts);
 if (flow != GST_FLOW_OK)
 break;
 }
 if (!self->reorder) {
 self->reorder_max_pts = 0;
 self->reorder_anchor_us = 0;
 }
 return flow;
}

static void
clear_reorder (GstMppDec * self)
{
 pthread_mutex_lock (&self->reorder_lock);
 g_list_free_full (self->reorder,
 (GDestroyNotify) gst_buffer_unref);
 self->reorder = NULL;
 self->reorder_max_pts = 0;
 self->reorder_anchor_us = 0;
 pthread_mutex_unlock (&self->reorder_lock);
}

static GstFlowReturn
flush_reorder (GstMppDec * self, gboolean all)
{
 GstFlowReturn flow;
 pthread_mutex_lock (&self->reorder_lock);
 flow = flush_reorder_locked (self, all);
 pthread_mutex_unlock (&self->reorder_lock);
 return flow;
}

static void *
reorder_thread (void *arg)
{
 GstMppDec *self = arg;
 pthread_mutex_lock (&self->reorder_lock);
 while (!self->reorder_stop) {
 GstBuffer *out;
 gint64 pts, due_us, now;
 if (!self->reorder) {
 pthread_cond_wait (&self->reorder_cond,
 &self->reorder_lock);
 continue;
 }
 out = self->reorder->data;
 pts = (gint64) GST_BUFFER_PTS (out);
 due_us = self->reorder_anchor_us
 + (pts - self->reorder_anchor_pts) / 1000;
 now = qp_now_us ();
 if (due_us > now + 1000000) {
 self->reorder_anchor_pts = pts;
 self->reorder_anchor_us = now + 250000;
 due_us = self->reorder_anchor_us;
 }
 if (now < due_us
 && g_list_length (self->reorder) <= 16) {
 struct timespec ts;
 ts.tv_sec = due_us / 1000000;
 ts.tv_nsec = (due_us % 1000000) * 1000;
 pthread_cond_timedwait (&self->reorder_cond,
 &self->reorder_lock, &ts);
 continue;
 }
 self->reorder = g_list_delete_link (self->reorder,
 self->reorder);
 if (!self->reorder) {
 self->reorder_max_pts = 0;
 self->reorder_anchor_us = 0;
 }
 pthread_mutex_unlock (&self->reorder_lock);
 release_buffer (self, out, pts);
 pthread_mutex_lock (&self->reorder_lock);
 }
 pthread_mutex_unlock (&self->reorder_lock);
 return NULL;
}

static void
reorder_thread_start (GstMppDec * self)
{
 if (!self->immediate_out || self->reorder_thread_running)
 return;
 self->reorder_stop = 0;
 if (pthread_create (&self->reorder_thread, NULL,
 reorder_thread, self) == 0)
 self->reorder_thread_running = TRUE;
}

static void
reorder_thread_stop (GstMppDec * self)
{
 if (!self->reorder_thread_running)
 return;
 self->reorder_stop = 1;
 pthread_mutex_lock (&self->reorder_lock);
 pthread_cond_signal (&self->reorder_cond);
 pthread_mutex_unlock (&self->reorder_lock);
 pthread_join (self->reorder_thread, NULL);
 self->reorder_thread_running = FALSE;
}

/* Log one line per err run (start PTS, end PTS, length) when
 * a good frame resumes, plus the last AU fed to MPP. PTS is
 * in ns as set on the packet, so frame number at 30 fps is
 * pts * 30 / 1e9. Runs are few, so this stays small. */
static void
diag_err_run_flush (GstMppDec * self, gint64 resume_pts)
{
 FILE *f;
 if (self->diag_err_run_len == 0)
 return;
 f = qp_log_enabled () ? fopen ("/tmp/qpdec.log", "a") : NULL;
 if (f) {
 fprintf (f, "qpdec err-run start_pts=%lld end_pts=%lld "
 "len=%llu resume_pts=%lld last_in_pts=%lld "
 "last_in_len=%lu last_in_nals=0x%x\n",
 (long long) self->diag_err_run_start_pts,
 (long long) self->diag_err_run_last_pts,
 (unsigned long long) self->diag_err_run_len,
 (long long) resume_pts,
 (long long) self->diag_last_in_pts,
 (unsigned long) self->diag_last_in_len,
 self->diag_last_in_nals);
 fclose (f);
 }
 self->diag_err_run_len = 0;
}

/* Drain decoded frames. wait_ms: max time to wait for first frame. */
static GstFlowReturn
drain_frames (GstMppDec * self, int wait_ms)
{
 GstFlowReturn flow = GST_FLOW_OK;
 int waited = 0;
 while (1) {
 MppFrame frame = NULL;
 MPP_RET ret = self->mpi->decode_get_frame (self->ctx, &frame);
 if (ret == MPP_ERR_TIMEOUT || !frame) {
 if (waited < wait_ms) {
 usleep (1000);
 waited++;
 continue;
 }
 break;
 }
 waited = wait_ms; /* only wait for the first frame */
 if (mpp_frame_get_info_change (frame)) {
 RK_U32 ready = 1;
 self->mpi->control (self->ctx, MPP_DEC_SET_INFO_CHANGE_READY, &ready);
 GST_INFO_OBJECT (self, "info_change %ux%u",
 mpp_frame_get_width (frame), mpp_frame_get_height (frame));
 } else if (mpp_frame_get_eos (frame)) {
 mpp_frame_deinit (&frame);
 break;
 } else if (mpp_frame_get_errinfo (frame)
 || mpp_frame_get_discard (frame)) {
 /* Concealment frame (missing references): pushing
 * it shows a green/garbled picture. Drop it; the
 * next good frame replaces it . */
 RK_S64 epts = mpp_frame_get_pts (frame);
 self->diag_err++;
 if (mpp_frame_get_errinfo (frame))
 self->diag_errinfo++;
 if (mpp_frame_get_discard (frame))
 self->diag_discard++;
 if (self->diag_err_run_len == 0)
 self->diag_err_run_start_pts = (gint64) epts;
 self->diag_err_run_last_pts = (gint64) epts;
 self->diag_err_run_len++;
 } else {
 diag_err_run_flush (self,
 (gint64) mpp_frame_get_pts (frame));
 flow = push_frame (self, frame);
 }
 mpp_frame_deinit (&frame);
 if (flow != GST_FLOW_OK)
 break;
 }
 return flow;
}

static GstFlowReturn
gst_mpp_dec_chain (GstPad * pad, GstObject * parent, GstBuffer * buf)
{
 GstMppDec *self = GST_MPP_DEC (parent);
 (void) pad;
 self->diag_in++;
 if (!self->ctx && !mpp_start (self)) {
 gst_buffer_unref (buf);
 GST_ELEMENT_ERROR (self, LIBRARY, INIT, (NULL), ("mpp init failed"));
 return GST_FLOW_ERROR;
 }
 GstMapInfo map;
 gst_buffer_map (buf, &map, GST_MAP_READ);
 guint8 *au = NULL;
 gsize au_len = 0;
 gboolean is_idr = FALSE;
 if (self->is_avc) {
 /* Convert length-prefixed NALs to annexb, prepend SPS/PPS on IDR. */
 au = g_malloc (map.size + self->sps_pps_len + 64);
 gsize off = 0;
 /* first pass: detect IDR */
 while (off + 4 <= map.size) {
 gsize len = ((gsize) map.data[off] << 24) | (map.data[off + 1] << 16)
 | (map.data[off + 2] << 8) | map.data[off + 3];
 if (off + 4 + len > map.size || len == 0)
 break;
 if ((map.data[off + 4] & 0x1f) == 5)
 is_idr = TRUE;
 off += 4 + len;
 }
 if (is_idr && self->sps_pps) {
 memcpy (au, self->sps_pps, self->sps_pps_len);
 au_len = self->sps_pps_len;
 }
 off = 0;
 while (off + 4 <= map.size) {
 gsize len = ((gsize) map.data[off] << 24) | (map.data[off + 1] << 16)
 | (map.data[off + 2] << 8) | map.data[off + 3];
 if (off + 4 + len > map.size || len == 0)
 break;
 au[au_len++] = 0; au[au_len++] = 0; au[au_len++] = 0; au[au_len++] = 1;
 memcpy (au + au_len, map.data + off + 4, len);
 au_len += len;
 off += 4 + len;
 }
 } else {
 au = g_malloc (map.size);
 memcpy (au, map.data, map.size);
 au_len = map.size;
 /* byte-stream: scan start codes for an IDR NAL */
 gsize i;
 for (i = 0; i + 4 < au_len; i++) {
 if (au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 1
 && (au[i + 3] & 0x1f) == 5) {
 is_idr = TRUE;
 break;
 }
 if (i + 5 < au_len && au[i] == 0 && au[i + 1] == 0
 && au[i + 2] == 0 && au[i + 3] == 1
 && (au[i + 4] & 0x1f) == 5) {
 is_idr = TRUE;
 break;
 }
 }
 }
 GstClockTime pts = GST_BUFFER_PTS (buf);
 gst_buffer_unmap (buf, &map);
 gst_buffer_unref (buf);

 if (is_idr)
 self->seen_idr = TRUE;
 if (!self->seen_idr) {
 /* No reference frame yet: decoding would produce
 * green concealment frames (channel switch into a
 * mid-GOP stream). Wait for the first IDR . */
 self->diag_preidr++;
 g_free (au);
 return GST_FLOW_OK;
 }

 mpp_packet_set_data (self->packet, au);
 mpp_packet_set_size (self->packet, au_len);
 mpp_packet_set_pos (self->packet, au);
 mpp_packet_set_length (self->packet, au_len);
 mpp_packet_set_pts (self->packet, pts == GST_CLOCK_TIME_NONE ? 0 : (RK_S64) pts);
 {
 /* AU fingerprint for err-run matching : PTS,
 * byte length and which NAL types were present.
 * scan only the first 256 bytes (SPS/PPS/IDR
 * and the first slice header live there); scanning
 * the whole AU byte by byte on every frame was
 * pure overhead on live paths. */
 gsize i;
 gsize scan = au_len < 256 ? au_len : 256;
 guint nals = 0;
 for (i = 0; i + 4 < scan; i++) {
 if (au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 1)
 nals |= 1u << (au[i + 3] & 0x1f);
 else if (i + 5 < au_len && au[i] == 0 && au[i + 1] == 0
 && au[i + 2] == 0 && au[i + 3] == 1)
 nals |= 1u << (au[i + 4] & 0x1f);
 }
 self->diag_last_in_pts =
 pts == GST_CLOCK_TIME_NONE ? -1 : (gint64) pts;
 self->diag_last_in_len = au_len;
 self->diag_last_in_nals = nals;
 }
 MPP_RET ret;
 int tries = 0;
 while ((ret = self->mpi->decode_put_packet (self->ctx, self->packet)) != MPP_OK) {
 /* Input queue full: drain some frames and retry. */
 self->diag_put_retries++;
 self->diag_put_last_ret = (int) ret;
 if (drain_frames (self, 5) != GST_FLOW_OK || ++tries > 200)
 break;
 }
 if (ret != MPP_OK) {
 self->diag_put_fail++;
 self->diag_put_last_ret = (int) ret;
 }
 GstFlowReturn flow = drain_frames (self, 0);
 g_free (au);
 if (ret != MPP_OK && flow == GST_FLOW_OK) {
 GST_WARNING_OBJECT (self, "decode_put_packet ret %d", ret);
 return GST_FLOW_OK; /* drop frame, keep stream alive */
 }
 return flow;
}

static gboolean
gst_mpp_dec_sink_event (GstPad * pad, GstObject * parent, GstEvent * event)
{
 GstMppDec *self = GST_MPP_DEC (parent);
 gboolean ret = TRUE;
 switch (GST_EVENT_TYPE (event)) {
 case GST_EVENT_CAPS: {
 GstCaps *caps;
 gst_event_parse_caps (event, &caps);
 ret = sink_setcaps (self, caps);
 gst_event_unref (event);
 break;
 }
 case GST_EVENT_EOS:
 if (self->ctx) {
 mpp_packet_set_data (self->packet, NULL);
 mpp_packet_set_size (self->packet, 0);
 mpp_packet_set_pos (self->packet, NULL);
 mpp_packet_set_length (self->packet, 0);
 mpp_packet_set_eos (self->packet);
 self->mpi->decode_put_packet (self->ctx, self->packet);
 drain_frames (self, 200);
 flush_reorder (self, TRUE);
 }
 ret = gst_pad_event_default (pad, parent, event);
 break;
 case GST_EVENT_FLUSH_STOP:
 clear_reorder (self);
 if (self->ctx && self->mpi)
 self->mpi->reset (self->ctx);
 self->caps_sent = FALSE;
 self->seen_idr = FALSE;
 ret = gst_pad_event_default (pad, parent, event);
 break;
 case GST_EVENT_SEGMENT:
 if (self->caps_sent) {
 ret = gst_pad_push_event (self->srcpad, event);
 } else {
 if (self->pending_segment)
 gst_event_unref (self->pending_segment);
 self->pending_segment = event;
 }
 break;
 case GST_EVENT_STREAM_START:
 case GST_EVENT_TAG:
 ret = gst_pad_push_event (self->srcpad, event);
 break;
 default:
 ret = gst_pad_event_default (pad, parent, event);
 break;
 }
 return ret;
}

static gboolean
gst_mpp_dec_sink_query (GstPad * pad, GstObject * parent, GstQuery * query)
{
 GstMppDec *self = GST_MPP_DEC (parent);
 if (GST_QUERY_TYPE (query) == GST_QUERY_CAPS) {
 GstCaps *filter, *caps;
 gst_query_parse_caps (query, &filter);
 caps = gst_pad_get_pad_template_caps (pad);
 if (filter) {
 GstCaps *tmp = gst_caps_intersect_full (filter, caps,
 GST_CAPS_INTERSECT_FIRST);
 gst_caps_unref (caps);
 caps = tmp;
 }
 gst_query_set_caps_result (query, caps);
 gst_caps_unref (caps);
 return TRUE;
 }
 (void) self;
 return gst_pad_query_default (pad, parent, query);
}

static GstStateChangeReturn
gst_mpp_dec_change_state (GstElement * element, GstStateChange transition)
{
 GstMppDec *self = GST_MPP_DEC (element);
 GstElementClass *klass = GST_ELEMENT_CLASS (gst_mpp_dec_parent_class);
 switch (transition) {
 case GST_STATE_CHANGE_NULL_TO_READY:
 if (!mpp_start (self))
 return GST_STATE_CHANGE_FAILURE;
 break;
 case GST_STATE_CHANGE_READY_TO_NULL:
 mpp_stop (self);
 break;
 default:
 break;
 }
 return klass->change_state (element, transition);
}

static void
gst_mpp_dec_finalize (GObject * object)
{
 GstMppDec *self = GST_MPP_DEC (object);
 mpp_stop (self);
 g_free (self->sps_pps);
 G_OBJECT_CLASS (gst_mpp_dec_parent_class)->finalize (object);
}


enum { PROP_0, PROP_OUT_WIDTH, PROP_OUT_HEIGHT, PROP_OUT_FORMAT,
 PROP_DISABLE_ERROR, PROP_IMMEDIATE_OUT };
static void
gst_mpp_dec_set_property (GObject * object, guint prop_id,
 const GValue * value, GParamSpec * pspec)
{
 GstMppDec *self = GST_MPP_DEC (object);
 switch (prop_id) {
 case PROP_OUT_WIDTH: self->out_width = g_value_get_int (value); break;
 case PROP_OUT_HEIGHT: self->out_height = g_value_get_int (value); break;
 case PROP_OUT_FORMAT: {
 const gchar *f = g_value_get_string (value);
 self->out_rgbx = (f && strcmp (f, "RGBx") == 0);
 break;
 }
 case PROP_DISABLE_ERROR:
 self->disable_error = g_value_get_boolean (value);
 break;
 case PROP_IMMEDIATE_OUT:
 self->immediate_out = g_value_get_boolean (value);
 break;
 default: G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec); break;
 }
}
static void
gst_mpp_dec_get_property (GObject * object, guint prop_id,
 GValue * value, GParamSpec * pspec)
{
 GstMppDec *self = GST_MPP_DEC (object);
 switch (prop_id) {
 case PROP_OUT_WIDTH: g_value_set_int (value, self->out_width); break;
 case PROP_OUT_HEIGHT: g_value_set_int (value, self->out_height); break;
 case PROP_OUT_FORMAT:
 g_value_set_string (value, self->out_rgbx ? "RGBx" : "NV12");
 break;
 case PROP_DISABLE_ERROR:
 g_value_set_boolean (value, self->disable_error);
 break;
 case PROP_IMMEDIATE_OUT:
 g_value_set_boolean (value, self->immediate_out);
 break;
 default: G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec); break;
 }
}

static void
gst_mpp_dec_class_init (GstMppDecClass * klass)
{
 GObjectClass *gobject_class = G_OBJECT_CLASS (klass);
 GstElementClass *element_class = GST_ELEMENT_CLASS (klass);
 gobject_class->finalize = gst_mpp_dec_finalize;
 gobject_class->set_property = gst_mpp_dec_set_property;
 gobject_class->get_property = gst_mpp_dec_get_property;
 g_object_class_install_property (gobject_class, PROP_OUT_WIDTH,
 g_param_spec_int ("out-width", "Out width",
 "RGA downscale width (0 = native)", 0, 4096, 0,
 G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
 g_object_class_install_property (gobject_class, PROP_OUT_HEIGHT,
 g_param_spec_int ("out-height", "Out height",
 "RGA downscale height (0 = native)", 0, 4096, 0,
 G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
 g_object_class_install_property (gobject_class, PROP_OUT_FORMAT,
 g_param_spec_string ("out-format", "Out format",
 "Output format: NV12 (default) or RGBx via RGA",
 "NV12", G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
 g_object_class_install_property (gobject_class, PROP_DISABLE_ERROR,
 g_param_spec_boolean ("disable-error", "Disable error",
 "MPP_DEC_SET_DISABLE_ERROR: do not mark frames "
 "errinfo (DASH BBB false positives)",
 FALSE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
 g_object_class_install_property (gobject_class, PROP_IMMEDIATE_OUT,
 g_param_spec_boolean ("immediate-out", "Immediate out",
 "MPP_DEC_SET_IMMEDIATE_OUT: output frames without "
 "DPB reorder delay (DASH Tears burst output)",
 FALSE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
 element_class->change_state = gst_mpp_dec_change_state;
 gst_element_class_add_static_pad_template (element_class, &sink_template);
 gst_element_class_add_static_pad_template (element_class, &src_template);
 gst_element_class_set_static_metadata (element_class,
 "Rockchip MPP H.264 decoder", "Codec/Decoder/Video",
 "H.264 hardware decode via Rockchip MPP", "qingping-home");
}

static void
gst_mpp_dec_init (GstMppDec * self)
{
 self->sinkpad = gst_pad_new_from_static_template (&sink_template, "sink");
 gst_pad_set_chain_function (self->sinkpad, gst_mpp_dec_chain);
 gst_pad_set_event_function (self->sinkpad, gst_mpp_dec_sink_event);
 gst_pad_set_query_function (self->sinkpad, gst_mpp_dec_sink_query);
 gst_element_add_pad (GST_ELEMENT (self), self->sinkpad);
 self->srcpad = gst_pad_new_from_static_template (&src_template, "src");
 gst_element_add_pad (GST_ELEMENT (self), self->srcpad);
 self->fps_n = 30;
 self->fps_d = 1;
 {
 pthread_condattr_t attr;
 pthread_mutex_init (&self->reorder_lock, NULL);
 pthread_condattr_init (&attr);
 pthread_condattr_setclock (&attr, CLOCK_MONOTONIC);
 pthread_cond_init (&self->reorder_cond, &attr);
 pthread_condattr_destroy (&attr);
 }
}


/* qpdiag: passthrough diagnostic counter . Inserted in
 * the DASH branch before the decoder (label=pre, queue1
 * output) and before qtvideosink (label=post, sink arrival).
 * Counts buffers, arrival gaps and downstream push blocking,
 * logs a 5 s summary to /tmp/qpdiag.log (RAM). Comparing
 * qpabr.log vframes, qpdiag pre, qpdec in/out and qpdiag
 * post shows exactly which stage drops frames. No buffer
 * contents are touched. */
#define GST_TYPE_QP_DIAG (gst_qp_diag_get_type())
G_DECLARE_FINAL_TYPE (GstQpDiag, gst_qp_diag, GST, QP_DIAG, GstElement)
struct _GstQpDiag {
 GstElement element;
 GstPad *sinkpad, *srcpad;
 gchar label[32];
 guint64 count, last_count;
 gint64 last_log_us, last_arr_us;
 gint64 gap_max_ms, push_max_us;
 guint gaps50;
};
G_DEFINE_TYPE (GstQpDiag, gst_qp_diag, GST_TYPE_ELEMENT);
static GstStaticPadTemplate diag_sink_template =
 GST_STATIC_PAD_TEMPLATE ("sink", GST_PAD_SINK, GST_PAD_ALWAYS,
 GST_STATIC_CAPS_ANY);
static GstStaticPadTemplate diag_src_template =
 GST_STATIC_PAD_TEMPLATE ("src", GST_PAD_SRC, GST_PAD_ALWAYS,
 GST_STATIC_CAPS_ANY);
static GstFlowReturn
gst_qp_diag_chain (GstPad * pad, GstObject * parent, GstBuffer * buf)
{
 GstQpDiag *self = GST_QP_DIAG (parent);
 gint64 t0 = qp_now_us ();
 GstFlowReturn flow;
 (void) pad;
 if (self->last_arr_us > 0) {
 gint64 gap_ms = (t0 - self->last_arr_us) / 1000;
 if (gap_ms > self->gap_max_ms)
 self->gap_max_ms = gap_ms;
 if (gap_ms > 50)
 self->gaps50++;
 }
 self->last_arr_us = t0;
 self->count++;
 flow = gst_pad_push (self->srcpad, buf);
 {
 gint64 dt = qp_now_us () - t0;
 if (dt > self->push_max_us)
 self->push_max_us = dt;
 }
 if (self->last_log_us == 0) {
 self->last_log_us = t0;
 } else if (t0 - self->last_log_us >= 5000000) {
 FILE *f = qp_log_enabled () ? fopen ("/tmp/qpdiag.log", "a") : NULL;
 if (f) {
 double secs = (t0 - self->last_log_us) / 1000000.0;
 fprintf (f, "qpdiag %s count=%llu fps=%.1f "
 "gap_max_ms=%lld gaps50=%u push_max_us=%lld\n",
 self->label[0] ? self->label : "?",
 (unsigned long long) self->count,
 secs > 0 ? (self->count - self->last_count) / secs : 0.0,
 (long long) self->gap_max_ms, self->gaps50,
 (long long) self->push_max_us);
 fclose (f);
 }
 self->last_log_us = t0;
 self->last_count = self->count;
 self->gap_max_ms = 0;
 self->gaps50 = 0;
 self->push_max_us = 0;
 }
 return flow;
}
/* Event/query proxy : the default handlers answered
 * caps queries with the ANY pad template and did not forward
 * the caps event, so qtvideosink downstream of qpdiag post
 * failed negotiation (flow=-5, video branch disabled, audio
 * only). Same fix as qpvolume in forward events to the
 * other pad and proxy queries to the peer so negotiation
 * sees through this element. */
static gboolean
gst_qp_diag_sink_event (GstPad * pad, GstObject * parent,
 GstEvent * event)
{
 GstQpDiag *self = GST_QP_DIAG (parent);
 (void) pad;
 return gst_pad_push_event (self->srcpad, event);
}
static gboolean
gst_qp_diag_src_event (GstPad * pad, GstObject * parent,
 GstEvent * event)
{
 GstQpDiag *self = GST_QP_DIAG (parent);
 (void) pad;
 return gst_pad_push_event (self->sinkpad, event);
}
static gboolean
gst_qp_diag_query (GstPad * pad, GstObject * parent,
 GstQuery * query)
{
 GstQpDiag *self = GST_QP_DIAG (parent);
 GstPad *other = (pad == self->srcpad) ? self->sinkpad
 : self->srcpad;
 if (gst_pad_peer_query (other, query))
 return TRUE;
 return gst_pad_query_default (pad, parent, query);
}
enum { DIAG_PROP_0, DIAG_PROP_LABEL };
static void
gst_qp_diag_set_property (GObject * object, guint prop_id,
 const GValue * value, GParamSpec * pspec)
{
 GstQpDiag *self = GST_QP_DIAG (object);
 if (prop_id == DIAG_PROP_LABEL) {
 const gchar *v = g_value_get_string (value);
 g_strlcpy (self->label, v ? v : "", sizeof (self->label));
 } else {
 G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
 }
}
static void
gst_qp_diag_get_property (GObject * object, guint prop_id,
 GValue * value, GParamSpec * pspec)
{
 GstQpDiag *self = GST_QP_DIAG (object);
 if (prop_id == DIAG_PROP_LABEL)
 g_value_set_string (value, self->label);
 else
 G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
}
static void
gst_qp_diag_class_init (GstQpDiagClass * klass)
{
 GObjectClass *gobject_class = G_OBJECT_CLASS (klass);
 GstElementClass *element_class = GST_ELEMENT_CLASS (klass);
 gobject_class->set_property = gst_qp_diag_set_property;
 gobject_class->get_property = gst_qp_diag_get_property;
 g_object_class_install_property (gobject_class, DIAG_PROP_LABEL,
 g_param_spec_string ("label", "Label",
 "Name shown in /tmp/qpdiag.log", "",
 G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
 gst_element_class_add_static_pad_template (element_class,
 &diag_sink_template);
 gst_element_class_add_static_pad_template (element_class,
 &diag_src_template);
 gst_element_class_set_static_metadata (element_class,
 "Qingping diagnostic counter", "Generic",
 "Passthrough frame counter", "qingping-home");
}
static void
gst_qp_diag_init (GstQpDiag * self)
{
 self->sinkpad = gst_pad_new_from_static_template (
 &diag_sink_template, "sink");
 gst_pad_set_chain_function (self->sinkpad, gst_qp_diag_chain);
 gst_pad_set_event_function (self->sinkpad,
 gst_qp_diag_sink_event);
 gst_pad_set_query_function (self->sinkpad,
 gst_qp_diag_query);
 gst_element_add_pad (GST_ELEMENT (self), self->sinkpad);
 self->srcpad = gst_pad_new_from_static_template (
 &diag_src_template, "src");
 gst_pad_set_event_function (self->srcpad,
 gst_qp_diag_src_event);
 gst_pad_set_query_function (self->srcpad,
 gst_qp_diag_query);
 gst_element_add_pad (GST_ELEMENT (self), self->srcpad);
}

static gboolean
plugin_init (GstPlugin * plugin)
{
 GST_DEBUG_CATEGORY_INIT (gst_mpp_dec_debug, "mppdec", 0, "MPP decoder");
 if (!gst_element_register (plugin, "qpdiag",
 GST_RANK_NONE, GST_TYPE_QP_DIAG))
 return FALSE;
 return gst_element_register (plugin, "mppvideodec",
 GST_RANK_PRIMARY + 1, GST_TYPE_MPP_DEC);
}

GST_PLUGIN_DEFINE (GST_VERSION_MAJOR, GST_VERSION_MINOR,
 mppdec, "Rockchip MPP H.264 decoder", plugin_init,
 "1.0", "LGPL", "qingping-home", "qingping-home");
