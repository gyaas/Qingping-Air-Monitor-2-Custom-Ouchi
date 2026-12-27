/* Live volume element for Qingping Air Monitor 2 video page.
 * The stock volume element can only be set from the pipeline
 * string here (Video.volume does not reach the explicit
 * alsasink branch), so changing it restarted the stream and
 * froze the picture for about a second. This element reads
 * the gain from /tmp/qingping-video-volume (RAM) a few times
 * per second and applies it in place, so the volume bar can
 * change loudness with no stream restart. The file is
 * written by muse-button.py (/video-volume endpoint).
 * ASCII only. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <gst/gst.h>

GST_DEBUG_CATEGORY_STATIC (gst_qp_volume_debug);
#define GST_CAT_DEFAULT gst_qp_volume_debug

#define VOLUME_PATH "/tmp/qingping-video-volume"

#define GST_TYPE_QP_VOLUME (gst_qp_volume_get_type())
G_DECLARE_FINAL_TYPE (GstQpVolume, gst_qp_volume, GST, QP_VOLUME,
 GstElement)

struct _GstQpVolume {
 GstElement element;
 GstPad *sinkpad;
 GstPad *srcpad;
 gdouble gain;
 gint64 next_check_us;
 gchar format[16];
};

G_DEFINE_TYPE (GstQpVolume, gst_qp_volume, GST_TYPE_ELEMENT);

/* No extra fields: extra range fields in the template broke
 * caps negotiation for mppvideodec, keep it minimal. */
static GstStaticPadTemplate sink_template = GST_STATIC_PAD_TEMPLATE ("sink",
 GST_PAD_SINK, GST_PAD_ALWAYS,
 GST_STATIC_CAPS ("audio/x-raw"));

static GstStaticPadTemplate src_template = GST_STATIC_PAD_TEMPLATE ("src",
 GST_PAD_SRC, GST_PAD_ALWAYS,
 GST_STATIC_CAPS ("audio/x-raw"));

static void
refresh_gain (GstQpVolume * self)
{
 struct timespec ts;
 gint64 now_us;
 FILE *f;
 char buf[64];
 char *end;
 gdouble v;
 clock_gettime (CLOCK_MONOTONIC, &ts);
 now_us = (gint64) ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
 if (now_us < self->next_check_us)
 return;
 self->next_check_us = now_us + 200000; /* 5 times per second */
 f = fopen (VOLUME_PATH, "r");
 if (!f)
 return;
 if (fgets (buf, sizeof (buf), f)) {
 v = strtod (buf, &end);
 if (end != buf) {
 if (v < 0.0)
 v = 0.0;
 if (v > 1.0)
 v = 1.0;
 self->gain = v;
 }
 }
 fclose (f);
}

static GstFlowReturn
gst_qp_volume_chain (GstPad * pad, GstObject * parent, GstBuffer * buf)
{
 GstQpVolume *self = GST_QP_VOLUME (parent);
 GstMapInfo map;
 gsize i;
 (void) pad;
 refresh_gain (self);
 if (self->gain < 0.999) {
 buf = gst_buffer_make_writable (buf);
 if (gst_buffer_map (buf, &map, GST_MAP_READWRITE)) {
 if (strcmp (self->format, "S16LE") == 0
 || self->format[0] == '\0') {
 gint16 *p = (gint16 *) map.data;
 gsize n = map.size / 2;
 for (i = 0; i < n; i++)
 p[i] = (gint16) (p[i] * self->gain);
 } else if (strcmp (self->format, "S32LE") == 0) {
 gint32 *p = (gint32 *) map.data;
 gsize n = map.size / 4;
 for (i = 0; i < n; i++)
 p[i] = (gint32) (p[i] * self->gain);
 } else if (strcmp (self->format, "F32LE") == 0) {
 gfloat *p = (gfloat *) map.data;
 gsize n = map.size / 4;
 for (i = 0; i < n; i++)
 p[i] = (gfloat) (p[i] * self->gain);
 } else if (strcmp (self->format, "F64LE") == 0) {
 gdouble *p = (gdouble *) map.data;
 gsize n = map.size / 8;
 for (i = 0; i < n; i++)
 p[i] = p[i] * self->gain;
 } else if (strcmp (self->format, "U8") == 0) {
 for (i = 0; i < map.size; i++)
 map.data[i] = (guint8) (128
 + (map.data[i] - 128) * self->gain);
 }
 /* Unknown format: pass through unchanged. */
 gst_buffer_unmap (buf, &map);
 }
 }
 return gst_pad_push (self->srcpad, buf);
}

static gboolean
gst_qp_volume_sink_event (GstPad * pad, GstObject * parent,
 GstEvent * event)
{
 GstQpVolume *self = GST_QP_VOLUME (parent);
 (void) pad;
 if (GST_EVENT_TYPE (event) == GST_EVENT_CAPS) {
 GstCaps *caps = NULL;
 GstStructure *s;
 const gchar *fmt;
 gst_event_parse_caps (event, &caps);
 if (caps && gst_caps_get_size (caps) > 0) {
 s = gst_caps_get_structure (caps, 0);
 fmt = gst_structure_get_string (s, "format");
 if (fmt)
 g_strlcpy (self->format, fmt, sizeof (self->format));
 }
 }
 /* Forward downstream explicitly. Relying on the default
 * handler left alsasink unnegotiated ("sink not
 * negotiated" / "stream is in the wrong format") because
 * the caps query never reached upstream either; see the
 * query proxy below. */
 return gst_pad_push_event (self->srcpad, event);
}

static gboolean
gst_qp_volume_src_event (GstPad * pad, GstObject * parent,
 GstEvent * event)
{
 GstQpVolume *self = GST_QP_VOLUME (parent);
 (void) pad;
 return gst_pad_push_event (self->sinkpad, event);
}

/* Proxy queries to the peer on the other side so caps
 * negotiation sees through this element: alsasink caps must
 * reach audioconvert/audioresample upstream, and the fixed
 * upstream caps must reach alsasink. Without this the src
 * template answered plain "audio/x-raw" and alsasink failed
 * preroll with "sink not negotiated". */
static gboolean
gst_qp_volume_query (GstPad * pad, GstObject * parent,
 GstQuery * query)
{
 GstQpVolume *self = GST_QP_VOLUME (parent);
 GstPad *other = (pad == self->srcpad) ? self->sinkpad
 : self->srcpad;
 if (gst_pad_peer_query (other, query))
 return TRUE;
 return gst_pad_query_default (pad, parent, query);
}

static void
gst_qp_volume_class_init (GstQpVolumeClass * klass)
{
 GstElementClass *element_class = GST_ELEMENT_CLASS (klass);
 gst_element_class_add_static_pad_template (element_class,
 &sink_template);
 gst_element_class_add_static_pad_template (element_class,
 &src_template);
 gst_element_class_set_static_metadata (element_class,
 "Live volume", "Filter/Effect/Audio",
 "Applies gain read from /tmp/qingping-video-volume",
 "qingping-home");
}

static void
gst_qp_volume_init (GstQpVolume * self)
{
 self->gain = 0.3;
 self->next_check_us = 0;
 self->format[0] = '\0';
 refresh_gain (self);
 self->sinkpad = gst_pad_new_from_static_template (&sink_template,
 "sink");
 gst_pad_set_chain_function (self->sinkpad, gst_qp_volume_chain);
 gst_pad_set_event_function (self->sinkpad,
 gst_qp_volume_sink_event);
 gst_pad_set_query_function (self->sinkpad, gst_qp_volume_query);
 gst_element_add_pad (GST_ELEMENT (self), self->sinkpad);
 self->srcpad = gst_pad_new_from_static_template (&src_template,
 "src");
 gst_pad_set_event_function (self->srcpad,
 gst_qp_volume_src_event);
 gst_pad_set_query_function (self->srcpad, gst_qp_volume_query);
 gst_element_add_pad (GST_ELEMENT (self), self->srcpad);
}

static gboolean
plugin_init (GstPlugin * plugin)
{
 GST_DEBUG_CATEGORY_INIT (gst_qp_volume_debug, "qpvolume", 0,
 "Live volume");
 return gst_element_register (plugin, "qpvolume",
 GST_RANK_NONE, GST_TYPE_QP_VOLUME);
}

GST_PLUGIN_DEFINE (GST_VERSION_MAJOR, GST_VERSION_MINOR,
 qpvolume, "Live volume", plugin_init,
 "1.0", "LGPL", "qingping-home", "qingping-home");
