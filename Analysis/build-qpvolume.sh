#!/bin/sh
# Build libgstqpvolume.so for Qingping (aarch64, glibc 2.29).
# Same constraints as build.sh: GST_DISABLE_GST_DEBUG (device
# libgstreamer lacks _gst_debug_min), stub libs with real SONAMEs.
set -e
cd "$(dirname "$0")"
ZIG="venv/bin/python -m ziglang cc -target aarch64-linux-gnu.2.29"
mkdir -p stubs

gen_stub() {
    name="$1"; soname="$2"; shift 2
    src="stubs/${name}.c"
    : > "$src"
    for s in "$@"; do
        echo "int ${s}(){return 0;}" >> "$src"
    done
    $ZIG -shared -fPIC -Wl,-soname,"$soname" -o "stubs/${soname}" "$src"
    ln -sf "$soname" "stubs/lib${name}.so"
}

gen_stub gstreamer-1.0 libgstreamer-1.0.so.0 \
    _gst_buffer_type _gst_caps_type _gst_element_error_printf \
    _gst_event_type gst_buffer_map gst_buffer_new_allocate \
    gst_buffer_unmap gst_caps_new_simple gst_caps_unref \
    gst_element_add_pad gst_element_class_add_static_pad_template \
    gst_element_class_set_static_metadata gst_element_get_type \
    gst_element_message_full gst_element_register gst_event_new_caps \
    gst_library_error_quark gst_mini_object_unref \
    gst_pad_event_default gst_pad_get_type \
    gst_pad_new_from_static_template gst_pad_push gst_pad_push_event \
    gst_pad_set_chain_function_full gst_pad_set_event_function_full \
    gst_pad_set_query_function_full gst_plugin_register_static \
    gst_buffer_make_writable gst_event_parse_caps \
    gst_caps_get_size gst_caps_get_structure \
    gst_structure_get_string gst_pad_peer_query \
    gst_pad_query_default
gen_stub glib-2.0 libglib-2.0.so.0 \
    g_free g_intern_static_string g_once_init_enter \
    g_once_init_leave g_realloc g_return_if_fail_warning \
    g_strlcpy
gen_stub gobject-2.0 libgobject-2.0.so.0 \
    g_type_check_class_cast g_type_check_instance_cast \
    g_type_check_instance_is_a g_type_class_adjust_private_offset \
    g_type_class_peek_parent g_type_register_static_simple

$ZIG -shared -fPIC -O2 -DGST_DISABLE_GST_DEBUG -DPACKAGE='"qingping-home"' \
    -Igen -Igst -Igstbase/gst-libs -Iglib -Iglib/glib -Iglib/gobject \
    -o libgstqpvolume.so gstqpvolume.c \
    -Lstubs -Wl,--no-as-needed \
    -lgstreamer-1.0 -lglib-2.0 -lgobject-2.0
echo built
readelf -d libgstqpvolume.so | grep NEEDED
nm -D --undefined-only libgstqpvolume.so
