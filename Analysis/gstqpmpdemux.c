/* MJPEG multipart demuxer for Qingping Air Monitor 2.
 * The device GStreamer has souphttpsrc and jpegdec but no
 * multipartdemux, so MJPEG-over-HTTP (multipart/x-mixed-replace,
 * e.g. KVM-over-IP device /streamer/stream) cannot be played as-is.
 * This element scans the byte stream for JPEG SOI/EOI markers
 * (FFD8 .. FFD9; entropy data stuffs FF as FF00, so FFD9 only
 * occurs at end of image) and pushes each frame as image/jpeg.
 * Boundary lines and part headers between frames are skipped.
 * ASCII only. */
#include <string.h>
#include <gst/gst.h>

GST_DEBUG_CATEGORY_STATIC (gst_qp_mp_demux_debug);
#define GST_CAT_DEFAULT gst_qp_mp_demux_debug

#define GST_TYPE_QP_MP_DEMUX (gst_qp_mp_demux_get_type())
G_DECLARE_FINAL_TYPE (GstQpMpDemux, gst_qp_mp_demux, GST, QP_MP_DEMUX,
 GstElement)

struct _GstQpMpDemux {
 GstElement element;
 GstPad *sinkpad;
 GstPad *srcpad;
 guint8 *buf;
 gsize len;
 gsize cap;
 gboolean caps_sent;
 GstEvent *pending_segment;
 guint64 frames_out;
};

G_DEFINE_TYPE (GstQpMpDemux, gst_qp_mp_demux, GST_TYPE_ELEMENT);

static GstStaticPadTemplate sink_template = GST_STATIC_PAD_TEMPLATE ("sink",
 GST_PAD_SINK, GST_PAD_ALWAYS,
 GST_STATIC_CAPS ("multipart/x-mixed-replace"));

static GstStaticPadTemplate src_template = GST_STATIC_PAD_TEMPLATE ("src",
 GST_PAD_SRC, GST_PAD_ALWAYS,
 GST_STATIC_CAPS ("image/jpeg, "
 "width = (int) [ 16, 4096 ], height = (int) [ 16, 4096 ], "
 "framerate = (fraction) [ 0/1, 240/1 ]"));

static void
send_src_caps (GstQpMpDemux * self)
{
 GstCaps *caps;
 if (self->caps_sent)
 return;
 caps = gst_caps_new_simple ("image/jpeg", NULL);
 gst_pad_push_event (self->srcpad, gst_event_new_caps (caps));
 gst_caps_unref (caps);
 self->caps_sent = TRUE;
 if (self->pending_segment) {
 gst_pad_push_event (self->srcpad, self->pending_segment);
 self->pending_segment = NULL;
 }
}

static GstFlowReturn
push_frame (GstQpMpDemux * self, const guint8 * data, gsize size)
{
 GstBuffer *out;
 GstMapInfo map;
 send_src_caps (self);
 out = gst_buffer_new_allocate (NULL, size, NULL);
 if (!out)
 return GST_FLOW_ERROR;
 if (!gst_buffer_map (out, &map, GST_MAP_WRITE)) {
 gst_buffer_unref (out);
 return GST_FLOW_ERROR;
 }
 memcpy (map.data, data, size);
 gst_buffer_unmap (out, &map);
 self->frames_out++;
 return gst_pad_push (self->srcpad, out);
}

/* Extract every complete JPEG in the accumulated buffer.
 * Keeps a trailing partial frame (or a lone trailing 0xFF,
 * which may be half of a marker split across buffers). */
static GstFlowReturn
extract_frames (GstQpMpDemux * self)
{
 GstFlowReturn ret = GST_FLOW_OK;
 for (;;) {
 gsize i, soi = (gsize) - 1, eoi = (gsize) - 1;
 for (i = 0; i + 1 < self->len; i++) {
 if (self->buf[i] == 0xFF && self->buf[i + 1] == 0xD8) {
 soi = i;
 break;
 }
 }
 if (soi == (gsize) - 1) {
 /* No SOI: drop all but a possible split marker. */
 if (self->len > 0 && self->buf[self->len - 1] == 0xFF) {
 self->buf[0] = 0xFF;
 self->len = 1;
 } else {
 self->len = 0;
 }
 break;
 }
 for (i = soi + 2; i + 1 < self->len; i++) {
 if (self->buf[i] == 0xFF && self->buf[i + 1] == 0xD9) {
 eoi = i + 2;
 break;
 }
 }
 if (eoi == (gsize) - 1) {
 /* Partial frame: keep from SOI on. Cap runaway
 * growth if the stream is not really MJPEG. */
 if (soi > 0) {
 memmove (self->buf, self->buf + soi, self->len - soi);
 self->len -= soi;
 }
 if (self->len > 8 * 1024 * 1024)
 self->len = 0;
 break;
 }
 ret = push_frame (self, self->buf + soi, eoi - soi);
 if (eoi < self->len)
 memmove (self->buf, self->buf + eoi, self->len - eoi);
 self->len -= eoi;
 if (ret != GST_FLOW_OK)
 break;
 }
 return ret;
}

static GstFlowReturn
gst_qp_mp_demux_chain (GstPad * pad, GstObject * parent, GstBuffer * buf)
{
 GstQpMpDemux *self = GST_QP_MP_DEMUX (parent);
 GstMapInfo map;
 (void) pad;
 if (gst_buffer_map (buf, &map, GST_MAP_READ)) {
 if (self->len + map.size > self->cap) {
 self->cap = (self->len + map.size) * 2;
 self->buf = g_realloc (self->buf, self->cap);
 }
 memcpy (self->buf + self->len, map.data, map.size);
 self->len += map.size;
 gst_buffer_unmap (buf, &map);
 }
 gst_buffer_unref (buf);
 return extract_frames (self);
}

static gboolean
gst_qp_mp_demux_sink_event (GstPad * pad, GstObject * parent,
 GstEvent * event)
{
 GstQpMpDemux *self = GST_QP_MP_DEMUX (parent);
 switch (GST_EVENT_TYPE (event)) {
 case GST_EVENT_CAPS:
 gst_event_unref (event);
 send_src_caps (self);
 return TRUE;
 case GST_EVENT_SEGMENT:
 if (!self->caps_sent) {
 if (self->pending_segment)
 gst_event_unref (self->pending_segment);
 self->pending_segment = event;
 return TRUE;
 }
 return gst_pad_push_event (self->srcpad, event);
 case GST_EVENT_FLUSH_STOP:
 self->len = 0;
 return gst_pad_event_default (pad, parent, event);
 default:
 return gst_pad_event_default (pad, parent, event);
 }
}

static gboolean
gst_qp_mp_demux_sink_query (GstPad * pad, GstObject * parent,
 GstQuery * query)
{
 (void) pad;
 (void) parent;
 (void) query;
 return FALSE;
}

static void
gst_qp_mp_demux_finalize (GObject * object)
{
 GstQpMpDemux *self = GST_QP_MP_DEMUX (object);
 g_free (self->buf);
 if (self->pending_segment)
 gst_event_unref (self->pending_segment);
 G_OBJECT_CLASS (gst_qp_mp_demux_parent_class)->finalize (object);
}

static void
gst_qp_mp_demux_class_init (GstQpMpDemuxClass * klass)
{
 GObjectClass *gobject_class = G_OBJECT_CLASS (klass);
 GstElementClass *element_class = GST_ELEMENT_CLASS (klass);
 gobject_class->finalize = gst_qp_mp_demux_finalize;
 gst_element_class_add_static_pad_template (element_class,
 &sink_template);
 gst_element_class_add_static_pad_template (element_class,
 &src_template);
 gst_element_class_set_static_metadata (element_class,
 "MJPEG multipart demuxer", "Codec/Demuxer",
 "Extracts JPEG frames from multipart/x-mixed-replace",
 "qingping-home");
}

static void
gst_qp_mp_demux_init (GstQpMpDemux * self)
{
 self->sinkpad = gst_pad_new_from_static_template (&sink_template,
 "sink");
 gst_pad_set_chain_function (self->sinkpad, gst_qp_mp_demux_chain);
 gst_pad_set_event_function (self->sinkpad,
 gst_qp_mp_demux_sink_event);
 gst_pad_set_query_function (self->sinkpad,
 gst_qp_mp_demux_sink_query);
 gst_element_add_pad (GST_ELEMENT (self), self->sinkpad);
 self->srcpad = gst_pad_new_from_static_template (&src_template,
 "src");
 gst_element_add_pad (GST_ELEMENT (self), self->srcpad);
}

static gboolean
plugin_init (GstPlugin * plugin)
{
 GST_DEBUG_CATEGORY_INIT (gst_qp_mp_demux_debug, "qpmpdemux", 0,
 "MJPEG multipart demuxer");
 return gst_element_register (plugin, "qpmpdemux",
 GST_RANK_PRIMARY + 1, GST_TYPE_QP_MP_DEMUX);
}

GST_PLUGIN_DEFINE (GST_VERSION_MAJOR, GST_VERSION_MINOR,
 qpmpdemux, "MJPEG multipart demuxer", plugin_init,
 "1.0", "LGPL", "qingping-home", "qingping-home");
