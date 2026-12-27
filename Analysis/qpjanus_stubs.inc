/* Host stubs for gst/glib/gobject symbols. */
void g_free (gpointer p) { free (p); }
const gchar *g_intern_static_string (const gchar *s) { return s; }
#undef g_once_init_enter
#undef g_once_init_leave
gboolean g_once_init_enter (volatile void *p) { (void) p; return 1; }
void g_once_init_leave (volatile void *p, gsize v) { (void) p; (void) v; }
void g_return_if_fail_warning (const char *d, const char *f,
    const char *e) { (void) d; (void) f; (void) e; }
GTypeInstance *g_type_check_instance_cast (GTypeInstance *i, GType t)
{ (void) t; return i; }
GTypeClass *g_type_check_class_cast (GTypeClass *i, GType t)
{ (void) t; return i; }
gboolean g_type_check_instance_is_a (GTypeInstance *i, GType t)
{ (void) i; (void) t; return 1; }
void g_type_class_adjust_private_offset (gpointer k, gint *o)
{ (void) k; (void) o; }
gpointer g_type_class_peek_parent (gpointer k) { (void) k; return NULL; }
GType g_type_register_static_simple (GType pt, const gchar *name,
    guint cs, GClassInitFunc ci, guint is, GInstanceInitFunc ii,
    GTypeFlags flags)
{ (void) pt; (void) name; (void) cs; (void) ci; (void) is;
  (void) ii; (void) flags; return 1; }
void g_object_class_install_property (GObjectClass *k, guint id,
    GParamSpec *p) { (void) k; (void) id; (void) p; }
GParamSpec *g_param_spec_string (const gchar *n, const gchar *nick,
    const gchar *blurb, const gchar *def, GParamFlags flags)
{ (void) n; (void) nick; (void) blurb; (void) def; (void) flags;
  return NULL; }
gchar *g_value_dup_string (const GValue *v) { (void) v; return NULL; }
void g_value_set_string (GValue *v, const gchar *s)
{ (void) v; (void) s; }

GType gst_element_get_type (void) { return 1; }
GType gst_pad_get_type (void) { return 1; }
void gst_element_class_add_static_pad_template (GstElementClass *k,
    GstStaticPadTemplate *t) { (void) k; (void) t; }
void gst_element_class_set_static_metadata (GstElementClass *k,
    const gchar *a, const gchar *b, const gchar *c, const gchar *d)
{ (void) k; (void) a; (void) b; (void) c; (void) d; }
gboolean gst_element_add_pad (GstElement *e, GstPad *p)
{ (void) e; (void) p; return 1; }
GstPad *gst_pad_new_from_static_template (GstStaticPadTemplate *t,
    const gchar *n) { (void) t; (void) n; return NULL; }
gboolean gst_element_register (GstPlugin *p, const gchar *n,
    guint r, GType t)
{ (void) p; (void) n; (void) r; (void) t; return 1; }
gboolean gst_plugin_register_static (gint a, gint b, const gchar *n,
    const gchar *d, GstPluginInitFunc init, const gchar *v,
    const gchar *lic, const gchar *src, const gchar *pkg,
    const gchar *orig)
{ (void) a; (void) b; (void) n; (void) d; (void) init;
  (void) v; (void) lic; (void) src; (void) pkg; (void) orig;
  return 1; }
GstCaps *gst_caps_new_simple (const char *n, const char *f, ...)
{ (void) n; (void) f; return calloc (1, 64); }
GstEvent *gst_event_new_caps (GstCaps *c) { (void) c; return calloc (1, 64); }
GstEvent *gst_event_new_segment (const GstSegment *s)
{ (void) s; return calloc (1, 64); }
void gst_segment_init (GstSegment *s, GstFormat f)
{ memset (s, 0, sizeof (*s)); s->format = f; }
gboolean gst_pad_push_event (GstPad *p, GstEvent *e)
{ (void) p; (void) e; return 1; }
unsigned char cap_video[65536]; int cap_video_len;
unsigned char cap_audio[65536]; int cap_audio_len;
GstFlowReturn gst_pad_push (GstPad *p, GstBuffer *b)
{
    unsigned char *data = (unsigned char *) b + sizeof (GstBuffer);
    /* size stored in first 8 bytes of data area by allocate stub
     * is not used; map stub recorded it in a global. */
    extern int last_alloc_size;
    if (p == (GstPad *) 0x1 && cap_video_len + last_alloc_size < 65536) {
        memcpy (cap_video + cap_video_len, data, last_alloc_size);
        cap_video_len += last_alloc_size;
    } else if (p == (GstPad *) 0x2 &&
        cap_audio_len + last_alloc_size < 65536) {
        memcpy (cap_audio + cap_audio_len, data, last_alloc_size);
        cap_audio_len += last_alloc_size;
    }
    free (b);
    return GST_FLOW_OK;
}
int last_alloc_size;
GstBuffer *gst_buffer_new_allocate (GstAllocator *a, gsize sz,
    GstAllocationParams *p)
{ (void) a; (void) p; last_alloc_size = (int) sz;
  return calloc (1, sizeof (GstBuffer) + sz); }
gboolean gst_buffer_map (GstBuffer *b, GstMapInfo *m, GstMapFlags f)
{ (void) f; m->data = (unsigned char *) b + sizeof (GstBuffer);
  m->size = last_alloc_size; return 1; }
void gst_buffer_unmap (GstBuffer *b, GstMapInfo *m)
{ (void) b; (void) m; }
void gst_mini_object_unref (GstMiniObject *o) { (void) o; }
GQuark gst_resource_error_quark (void) { return 1; }
GQuark gst_library_error_quark (void) { return 1; }
void gst_element_message_full (GstElement *e, GstMessageType t,
    GQuark d, gint c, gchar *text, gchar *dbg, const gchar *file,
    const gchar *fn, gint line)
{ (void) e; (void) t; (void) d; (void) c; (void) text;
  (void) dbg; (void) file; (void) fn; (void) line; }
gchar *_gst_element_error_printf (const gchar *fmt, ...)
{ (void) fmt; return NULL; }

