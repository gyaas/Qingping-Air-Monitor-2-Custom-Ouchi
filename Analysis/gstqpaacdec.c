/* AAC decoder element for Qingping Air Monitor 2 (faad2 based).
 * Sink: audio/mpeg mpegversion=4 (raw AAC with codec_data, or ADTS)
 * Src: audio/x-raw S16LE interleaved
 * ASCII only. */
#include <string.h>
#include <stdlib.h>
#include <gst/gst.h>
#include "neaacdec.h"

GST_DEBUG_CATEGORY_STATIC (gst_qp_aac_dec_debug);
#define GST_CAT_DEFAULT gst_qp_aac_dec_debug

#define GST_TYPE_QP_AAC_DEC (gst_qp_aac_dec_get_type())
G_DECLARE_FINAL_TYPE (GstQpAacDec, gst_qp_aac_dec, GST, QP_AAC_DEC, GstElement)

struct _GstQpAacDec {
 GstElement element;
 GstPad *sinkpad;
 GstPad *srcpad;
 NeAACDecHandle dec;
 gboolean inited;
 guint8 *codec_data;
 gsize codec_data_len;
 gint rate;
 gint channels;
 gboolean caps_sent;
 GstEvent *pending_segment;
};

G_DEFINE_TYPE (GstQpAacDec, gst_qp_aac_dec, GST_TYPE_ELEMENT);

static GstStaticPadTemplate sink_template = GST_STATIC_PAD_TEMPLATE ("sink",
 GST_PAD_SINK, GST_PAD_ALWAYS,
 /* No rate/channels here: depayloader caps may not carry them
 * fixed, and requiring them breaks negotiation . */
 GST_STATIC_CAPS ("audio/mpeg, mpegversion = (int) 4"));

static GstStaticPadTemplate src_template = GST_STATIC_PAD_TEMPLATE ("src",
 GST_PAD_SRC, GST_PAD_ALWAYS,
 GST_STATIC_CAPS ("audio/x-raw, format = (string) S16LE, "
 "layout = (string) interleaved, "
 "rate = (int) [ 8000, 96000 ], channels = (int) [ 1, 2 ]"));

static void
dec_close (GstQpAacDec * self)
{
 if (self->dec) {
 NeAACDecClose (self->dec);
 self->dec = NULL;
 }
 self->inited = FALSE;
 self->caps_sent = FALSE;
}

static gboolean
dec_open (GstQpAacDec * self)
{
 NeAACDecConfigurationPtr conf;
 if (self->dec)
 return TRUE;
 self->dec = NeAACDecOpen ();
 if (!self->dec)
 return FALSE;
 conf = NeAACDecGetCurrentConfiguration (self->dec);
 conf->outputFormat = FAAD_FMT_16BIT;
 conf->defSampleRate = 48000;
 conf->defObjectType = LC;
 conf->dontUpSampleImplicitSBR = 1;
 NeAACDecSetConfiguration (self->dec, conf);
 return TRUE;
}

static gboolean
send_src_caps (GstQpAacDec * self, gint rate, gint channels)
{
 GstCaps *caps;
 if (self->caps_sent && self->rate == rate && self->channels == channels)
 return TRUE;
 self->rate = rate;
 self->channels = channels;
 caps = gst_caps_new_simple ("audio/x-raw",
 "format", G_TYPE_STRING, "S16LE",
 "layout", G_TYPE_STRING, "interleaved",
 "rate", G_TYPE_INT, rate,
 "channels", G_TYPE_INT, channels, NULL);
 if (!gst_pad_push_event (self->srcpad, gst_event_new_caps (caps))) {
 gst_caps_unref (caps);
 return FALSE;
 }
 gst_caps_unref (caps);
 self->caps_sent = TRUE;
 if (self->pending_segment) {
 gst_pad_push_event (self->srcpad, self->pending_segment);
 self->pending_segment = NULL;
 }
 return TRUE;
}

static GstFlowReturn
chain (GstPad * pad, GstObject * parent, GstBuffer * buf)
{
 GstQpAacDec *self = GST_QP_AAC_DEC (parent);
 GstMapInfo map;
 NeAACDecFrameInfo info;
 void *out;
 GstFlowReturn ret = GST_FLOW_OK;
 (void) pad;

 if (!dec_open (self)) {
 gst_buffer_unref (buf);
 return GST_FLOW_ERROR;
 }
 if (!gst_buffer_map (buf, &map, GST_MAP_READ)) {
 gst_buffer_unref (buf);
 return GST_FLOW_ERROR;
 }

 if (!self->inited) {
 unsigned long rate = 0;
 unsigned char channels = 0;
 if (self->codec_data && self->codec_data_len > 0) {
 if (NeAACDecInit2 (self->dec, self->codec_data,
 self->codec_data_len, &rate, &channels) < 0) {
 gst_buffer_unmap (buf, &map);
 gst_buffer_unref (buf);
 GST_ELEMENT_ERROR (self, STREAM, DECODE,
 ("AAC init2 failed"), (NULL));
 return GST_FLOW_ERROR;
 }
 } else {
 long used = NeAACDecInit (self->dec, map.data, map.size,
 &rate, &channels);
 if (used < 0) {
 gst_buffer_unmap (buf, &map);
 gst_buffer_unref (buf);
 GST_ELEMENT_ERROR (self, STREAM, DECODE,
 ("AAC init failed"), (NULL));
 return GST_FLOW_ERROR;
 }
 }
 self->inited = TRUE;
 if (rate > 0 && channels > 0)
 send_src_caps (self, (gint) rate, (gint) channels);
 }

 memset (&info, 0, sizeof (info));
 out = NeAACDecDecode (self->dec, &info, map.data, map.size);
 if (info.error == 0 && out && info.samples > 0) {
 gsize bytes = info.samples * sizeof (gint16);
 GstBuffer *obuf = gst_buffer_new_allocate (NULL, bytes, NULL);
 GstMapInfo omap;
 if (gst_buffer_map (obuf, &omap, GST_MAP_WRITE)) {
 memcpy (omap.data, out, bytes);
 gst_buffer_unmap (obuf, &omap);
 }
 if (!send_src_caps (self, (gint) info.samplerate,
 (gint) info.channels)) {
 gst_buffer_unref (obuf);
 ret = GST_FLOW_NOT_NEGOTIATED;
 } else {
 GST_BUFFER_PTS (obuf) = GST_BUFFER_PTS (buf);
 GST_BUFFER_DTS (obuf) = GST_BUFFER_DTS (buf);
 if (info.samplerate > 0 && info.channels > 0)
 GST_BUFFER_DURATION (obuf) =
 gst_util_uint64_scale_int (GST_SECOND,
 info.samples / info.channels, info.samplerate);
 ret = gst_pad_push (self->srcpad, obuf);
 }
 }
 /* Decode errors on single frames are skipped (next frame resyncs). */
 gst_buffer_unmap (buf, &map);
 gst_buffer_unref (buf);
 return ret;
}

static gboolean
sink_event (GstPad * pad, GstObject * parent, GstEvent * event)
{
 GstQpAacDec *self = GST_QP_AAC_DEC (parent);
 switch (GST_EVENT_TYPE (event)) {
 case GST_EVENT_CAPS: {
 GstCaps *caps;
 GstStructure *s;
 const GValue *v;
 gst_event_parse_caps (event, &caps);
 s = gst_caps_get_structure (caps, 0);
 g_free (self->codec_data);
 self->codec_data = NULL;
 self->codec_data_len = 0;
 v = gst_structure_get_value (s, "codec_data");
 if (v && G_VALUE_HOLDS_BOXED (v)) {
 GstBuffer *cd = g_value_get_boxed (v);
 GstMapInfo map;
 if (cd && gst_buffer_map (cd, &map, GST_MAP_READ)) {
 self->codec_data = g_malloc (map.size);
 memcpy (self->codec_data, map.data, map.size);
 self->codec_data_len = map.size;
 gst_buffer_unmap (cd, &map);
 }
 }
 /* Re-init decoder on new caps. */
 dec_close (self);
 gst_event_unref (event);
 return TRUE;
 }
 case GST_EVENT_SEGMENT:
 if (!self->caps_sent) {
 if (self->pending_segment)
 gst_event_unref (self->pending_segment);
 self->pending_segment = event;
 return TRUE;
 }
 return gst_pad_push_event (self->srcpad, event);
 case GST_EVENT_FLUSH_STOP:
 dec_close (self);
 return gst_pad_event_default (pad, parent, event);
 default:
 return gst_pad_event_default (pad, parent, event);
 }
}

static gboolean
sink_query (GstPad * pad, GstObject * parent, GstQuery * query)
{
 if (GST_QUERY_TYPE (query) == GST_QUERY_CAPS) {
 GstCaps *filter, *caps, *result;
 gst_query_parse_caps (query, &filter);
 caps = gst_pad_get_pad_template_caps (pad);
 if (filter) {
 result = gst_caps_intersect_full (filter, caps,
 GST_CAPS_INTERSECT_FIRST);
 gst_caps_unref (caps);
 } else {
 result = caps;
 }
 gst_query_set_caps_result (query, result);
 gst_caps_unref (result);
 return TRUE;
 }
 return gst_pad_query_default (pad, parent, query);
}

static GstStateChangeReturn
change_state (GstElement * element, GstStateChange transition)
{
 GstQpAacDec *self = GST_QP_AAC_DEC (element);
 GstElementClass *klass = GST_ELEMENT_CLASS (gst_qp_aac_dec_parent_class);
 GstStateChangeReturn ret = klass->change_state (element, transition);
 if (transition == GST_STATE_CHANGE_PAUSED_TO_READY)
 dec_close (self);
 return ret;
}

static void
finalize (GObject * object)
{
 GstQpAacDec *self = GST_QP_AAC_DEC (object);
 dec_close (self);
 g_free (self->codec_data);
 if (self->pending_segment)
 gst_event_unref (self->pending_segment);
 G_OBJECT_CLASS (gst_qp_aac_dec_parent_class)->finalize (object);
}

static void
gst_qp_aac_dec_class_init (GstQpAacDecClass * klass)
{
 GstElementClass *eclass = GST_ELEMENT_CLASS (klass);
 G_OBJECT_CLASS (klass)->finalize = finalize;
 eclass->change_state = change_state;
 gst_element_class_add_static_pad_template (eclass, &sink_template);
 gst_element_class_add_static_pad_template (eclass, &src_template);
 gst_element_class_set_static_metadata (eclass,
 "AAC decoder (faad2)", "Codec/Decoder/Audio",
 "AAC audio decode via faad2", "qingping-home");
}

static void
gst_qp_aac_dec_init (GstQpAacDec * self)
{
 self->sinkpad = gst_pad_new_from_static_template (&sink_template, "sink");
 gst_pad_set_chain_function_full (self->sinkpad, chain, NULL, NULL);
 gst_pad_set_event_function_full (self->sinkpad, sink_event, NULL, NULL);
 gst_pad_set_query_function_full (self->sinkpad, sink_query, NULL, NULL);
 gst_element_add_pad (GST_ELEMENT (self), self->sinkpad);
 self->srcpad = gst_pad_new_from_static_template (&src_template, "src");
 gst_element_add_pad (GST_ELEMENT (self), self->srcpad);
}

static gboolean
plugin_init (GstPlugin * plugin)
{
 GST_DEBUG_CATEGORY_INIT (gst_qp_aac_dec_debug, "qpaacdec", 0,
 "AAC decoder");
 return gst_element_register (plugin, "qpaacdec",
 GST_RANK_PRIMARY + 1, GST_TYPE_QP_AAC_DEC);
}

GST_PLUGIN_DEFINE (GST_VERSION_MAJOR, GST_VERSION_MINOR,
 qpaacdec, "AAC decoder (faad2)", plugin_init,
 "1.0", "GPL", "qingping-home", "qingping-home");
