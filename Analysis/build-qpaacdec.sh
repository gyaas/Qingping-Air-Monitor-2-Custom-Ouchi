#!/bin/sh
# Build libgstqpaacdec.so for Qingping (aarch64, glibc 2.29).
# Same rules as build.sh: GST_DISABLE_GST_DEBUG, SONAME stubs.
set -e
cd "$(dirname "$0")"
ZIG="venv/bin/python -m ziglang cc -target aarch64-linux-gnu.2.29"

# Reuse stubs from build.sh if present; regenerate minimal set.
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
    _gst_buffer_type _gst_element_error_printf \
    gst_buffer_map gst_buffer_new_allocate gst_buffer_unmap \
    gst_caps_get_structure gst_caps_intersect_full gst_caps_new_simple \
    gst_caps_unref gst_element_add_pad \
    gst_element_class_add_static_pad_template \
    gst_element_class_set_static_metadata gst_element_get_type \
    gst_element_message_full gst_element_register gst_event_new_caps \
    gst_event_parse_caps gst_event_unref gst_library_error_quark \
    gst_mini_object_unref gst_pad_event_default \
    gst_pad_get_pad_template_caps gst_pad_get_type \
    gst_pad_new_from_static_template gst_pad_push gst_pad_push_event \
    gst_pad_query_default gst_pad_set_chain_function_full \
    gst_pad_set_event_function_full gst_pad_set_query_function_full \
    gst_plugin_register_static gst_query_parse_caps \
    gst_query_set_caps_result gst_structure_get_value \
    gst_util_uint64_scale_int
gen_stub glib-2.0 libglib-2.0.so.0 \
    g_free g_intern_static_string g_malloc g_once_init_enter \
    g_once_init_leave g_return_if_fail_warning
gen_stub gobject-2.0 libgobject-2.0.so.0 \
    g_type_check_class_cast g_type_check_instance_cast \
    g_type_check_instance_is_a g_type_class_adjust_private_offset \
    g_type_class_peek_parent g_type_register_static_simple g_value_get_boxed

$ZIG -shared -fPIC -Os -s -DGST_DISABLE_GST_DEBUG -DPACKAGE='"qingping-home"' \
    -DHAVE_STRING_H=1 -DHAVE_INTTYPES_H=1 -DHAVE_STDINT_H=1 -DHAVE_LRINTF=1 \
    -DPACKAGE_VERSION='"2.11.2"' \
    -Igen -Igst -Igstbase/gst-libs -Iglib -Iglib/glib -Iglib/gobject \
    -Ifaad2/include -Ifaad2/libfaad \
    -o libgstqpaacdec.so gstqpaacdec.c faad2/libfaad/*.c \
    -Lstubs -Wl,--no-as-needed \
    -lgstreamer-1.0 -lglib-2.0 -lgobject-2.0 -lm
echo built
readelf -d libgstqpaacdec.so | grep NEEDED
ls -l libgstqpaacdec.so
nm -D --undefined-only libgstqpaacdec.so
