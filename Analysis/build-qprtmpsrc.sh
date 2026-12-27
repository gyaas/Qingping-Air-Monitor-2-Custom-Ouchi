#!/bin/sh
# Build libgstqprtmpsrc.so for Qingping (aarch64, glibc 2.29).
# Same constraints as build-qpjanussrc.sh: GST_DISABLE_GST_DEBUG
# (device libgstreamer lacks _gst_debug_min), stub libs with
# real SONAMEs. TLS (rtmps://) uses device OpenSSL 1.1
# (libssl.so.1.1 / libcrypto.so.1.1); only 1.1 APIs.
set -e
cd "$(dirname "$0")"
ZIG="venv/bin/python -m ziglang cc -target aarch64-linux-gnu.2.29"
mkdir -p stubs-qprtmp

gen_stub() {
    name="$1"; soname="$2"; shift 2
    src="stubs-qprtmp/${name}.c"
    : > "$src"
    for s in "$@"; do
        echo "int ${s}(){return 0;}" >> "$src"
    done
    $ZIG -shared -fPIC -Wl,-soname,"$soname" -o "stubs-qprtmp/${soname}" "$src"
    ln -sf "$soname" "stubs-qprtmp/lib${name}.so"
}

gen_stub gstreamer-1.0 libgstreamer-1.0.so.0 \
    _gst_buffer_type _gst_caps_type _gst_element_error_printf \
    _gst_event_type _gst_segment_type gst_buffer_map \
    gst_buffer_new_allocate gst_buffer_unmap gst_caps_new_simple \
    gst_caps_set_simple gst_caps_unref gst_element_add_pad \
    gst_element_class_add_static_pad_template \
    gst_element_class_set_static_metadata gst_element_get_type \
    gst_element_message_full gst_element_register gst_event_new_caps \
    gst_event_new_eos gst_event_new_segment \
    gst_library_error_quark \
    gst_mini_object_unref gst_pad_get_type \
    gst_pad_new_from_static_template gst_pad_push gst_pad_push_event \
    gst_plugin_register_static gst_resource_error_quark \
    gst_segment_init gst_util_uint64_scale_int
gen_stub glib-2.0 libglib-2.0.so.0 \
    g_free g_intern_static_string g_once_init_enter \
    g_once_init_leave g_return_if_fail_warning
gen_stub gobject-2.0 libgobject-2.0.so.0 \
    g_object_class_install_property g_param_spec_int \
    g_param_spec_string \
    g_type_check_class_cast g_type_check_instance_cast \
    g_type_check_instance_is_a g_type_class_adjust_private_offset \
    g_type_class_peek_parent g_type_register_static_simple \
    g_value_dup_string g_value_get_int g_value_set_int \
    g_value_set_string
gen_stub ssl libssl.so.1.1 \
    SSL_CTX_free SSL_CTX_new SSL_CTX_set_verify SSL_connect \
    SSL_ctrl SSL_free SSL_get_error SSL_new SSL_pending \
    SSL_read SSL_set_fd SSL_shutdown SSL_write TLS_client_method
gen_stub crypto libcrypto.so.1.1 \
    ERR_clear_error

$ZIG -shared -fPIC -Os -s -DGST_DISABLE_GST_DEBUG -DPACKAGE='"qingping-home"' \
    -Igen -Igst -Igstbase/gst-libs -Iglib -Iglib/glib -Iglib/gobject \
    -Iopenssl-headers \
    -o libgstqprtmpsrc.so gstqprtmpsrc.c qppace.c \
    -Lstubs-qprtmp -Wl,--no-as-needed \
    -lgstreamer-1.0 -lglib-2.0 -lgobject-2.0 -lssl -lcrypto -lpthread -lm
echo built
readelf -d libgstqprtmpsrc.so | grep NEEDED
ls -l libgstqprtmpsrc.so
nm -D --undefined-only libgstqprtmpsrc.so
