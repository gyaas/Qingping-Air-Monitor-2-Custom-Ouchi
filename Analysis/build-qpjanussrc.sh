#!/bin/sh
# Build libgstqpjanussrc.so for Qingping (aarch64, glibc 2.29).
# Same constraints as build-qpkvmdsrc.sh: GST_DISABLE_GST_DEBUG
# (device libgstreamer lacks _gst_debug_min), stub libs with
# real SONAMEs. TLS/DTLS/crypto use device OpenSSL 1.1
# (libssl.so.1.1 / libcrypto.so.1.1); only 1.1 APIs.
# libopus is dlopen()ed at runtime (musegadget bundle path).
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
    _gst_event_type _gst_segment_type gst_buffer_map \
    gst_buffer_new_allocate gst_buffer_unmap gst_caps_new_simple \
    gst_caps_unref gst_element_add_pad \
    gst_element_class_add_static_pad_template \
    gst_element_class_set_static_metadata gst_element_get_type \
    gst_element_message_full gst_element_register gst_event_new_caps \
    gst_event_new_segment gst_library_error_quark \
    gst_mini_object_unref gst_pad_get_type \
    gst_pad_new_from_static_template gst_pad_push gst_pad_push_event \
    gst_plugin_register_static gst_resource_error_quark gst_segment_init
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
    DTLS_client_method DTLS_server_method DTLSv1_get_timeout \
    DTLSv1_handle_timeout \
    SSL_CTX_ctrl SSL_CTX_free SSL_CTX_new SSL_CTX_set_tlsext_use_srtp \
    SSL_CTX_set_verify SSL_CTX_use_PrivateKey SSL_CTX_use_certificate \
    SSL_connect \
    SSL_ctrl SSL_do_handshake SSL_export_keying_material \
    SSL_free SSL_get_error SSL_get_peer_cert_chain \
    SSL_get_selected_srtp_profile SSL_new \
    SSL_pending SSL_read SSL_set_accept_state SSL_set_bio \
    SSL_set_connect_state \
    SSL_set_fd SSL_shutdown SSL_write TLS_client_method
gen_stub crypto libcrypto.so.1.1 \
    ASN1_INTEGER_set BIO_ctrl BIO_new BIO_read BIO_s_mem BIO_write \
    EC_KEY_free EC_KEY_generate_key EC_KEY_new_by_curve_name \
    ERR_clear_error EVP_CIPHER_CTX_free EVP_CIPHER_CTX_new \
    EVP_CIPHER_CTX_set_padding EVP_EncryptInit_ex EVP_EncryptUpdate \
    EVP_PKEY_assign EVP_PKEY_free EVP_PKEY_new EVP_aes_128_ctr EVP_aes_128_ecb \
    EVP_sha1 EVP_sha256 HMAC OPENSSL_sk_value RAND_bytes X509_NAME_add_entry_by_txt \
    X509_digest X509_free X509_get_issuer_name \
    X509_get_notAfter X509_get_notBefore X509_get_serialNumber X509_getm_notAfter \
    X509_getm_notBefore \
    X509_get_subject_name X509_gmtime_adj X509_new \
    X509_set_issuer_name X509_set_pubkey X509_set_version \
    X509_sign
gen_stub dl libdl.so.2 \
    dlclose dlopen dlsym

$ZIG -shared -fPIC -O2 -DGST_DISABLE_GST_DEBUG -DPACKAGE='"qingping-home"' \
    -Igen -Igst -Igstbase/gst-libs -Iglib -Iglib/glib -Iglib/gobject \
    -Iopenssl-headers \
    -o libgstqpjanussrc.so gstqpjanussrc.c qppace.c \
    -Lstubs -Wl,--no-as-needed \
    -lgstreamer-1.0 -lglib-2.0 -lgobject-2.0 -lssl -lcrypto -ldl -lpthread
echo built
readelf -d libgstqpjanussrc.so | grep NEEDED
nm -D --undefined-only libgstqpjanussrc.so
