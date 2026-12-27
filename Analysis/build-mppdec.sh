#!/bin/sh
# Build libgstmppdec.so for Qingping (aarch64, glibc 2.29).
# Device libgstreamer does not export _gst_debug_min, so GST debug
# macros must be compiled out with GST_DISABLE_GST_DEBUG.
# Stub libs carry the real SONAMEs so NEEDED entries match device libs.
set -e
cd "$(dirname "$0")"
ZIG="venv/bin/python -m ziglang cc -target aarch64-linux-gnu.2.29"
mkdir -p stubs

# Generate one stub .so per device library, exporting the symbols we use.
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
    _gst_buffer_type _gst_element_error_printf _gst_fraction_type \
    gst_buffer_map gst_buffer_new_allocate gst_buffer_unmap \
    gst_caps_get_structure gst_caps_intersect_full gst_caps_is_fixed \
    gst_caps_new_simple gst_element_add_pad \
    gst_element_class_add_static_pad_template \
    gst_element_class_set_static_metadata gst_element_get_type \
    gst_element_message_full gst_element_register gst_event_new_caps \
    gst_event_parse_caps gst_library_error_quark gst_mini_object_unref \
    gst_pad_event_default gst_pad_get_pad_template_caps gst_pad_get_type \
    gst_pad_new_from_static_template gst_pad_peer_query \
    gst_pad_push gst_pad_push_event \
    gst_pad_query_default gst_pad_send_event \
    gst_pad_set_chain_function_full gst_pad_set_event_function_full \
    gst_pad_set_query_function_full gst_plugin_register_static \
    gst_query_parse_caps gst_query_set_caps_result \
    gst_structure_get_fraction gst_structure_get_int \
    gst_structure_get_string gst_structure_get_value \
    gst_util_uint64_scale_int
gen_stub glib-2.0 libglib-2.0.so.0 \
    g_free g_intern_static_string g_malloc g_strlcpy g_once_init_enter \
    g_list_insert_before g_list_delete_link g_list_length g_list_free_full \
    g_once_init_leave g_return_if_fail_warning
gen_stub gobject-2.0 libgobject-2.0.so.0 \
    g_type_check_class_cast g_type_check_instance_cast \
    g_type_check_instance_is_a g_type_class_adjust_private_offset \
    g_type_class_peek_parent g_type_register_static_simple g_value_get_boxed g_object_class_install_property \
    g_param_spec_int g_param_spec_string g_value_get_int g_value_set_int \
    g_value_get_string g_value_set_string g_object_warn_invalid_property_id \
    g_param_spec_boolean g_value_get_boolean g_value_set_boolean
gen_stub rockchip_mpp librockchip_mpp.so.1 \
    mpp_buffer_get_ptr_with_caller mpp_create mpp_destroy \
    mpp_frame_deinit mpp_frame_get_buffer mpp_frame_get_eos mpp_frame_get_errinfo mpp_frame_get_discard \
    mpp_frame_get_height mpp_frame_get_hor_stride \
    mpp_frame_get_info_change mpp_frame_get_pts \
    mpp_frame_get_ver_stride mpp_frame_get_width mpp_init \
    mpp_packet_deinit mpp_packet_init mpp_packet_set_data \
    mpp_packet_set_eos mpp_packet_set_length mpp_packet_set_pos \
    mpp_packet_set_pts mpp_packet_set_size

gen_stub rga librga.so.2 \
    c_RkRgaInit c_RkRgaBlit

$ZIG -shared -fPIC -O2 -DGST_DISABLE_GST_DEBUG -DPACKAGE='"qingping-home"' \
    -Igen -Igst -Igstbase/gst-libs -Iglib -Iglib/glib -Iglib/gobject -Impp-src/inc \
    -o libgstmppdec.so gstmppdec.c \
    -Lstubs -Wl,--no-as-needed \
    -lgstreamer-1.0 -lglib-2.0 -lgobject-2.0 -lrockchip_mpp -lrga
echo built
readelf -d libgstmppdec.so | grep NEEDED
nm -D --undefined-only libgstmppdec.so
