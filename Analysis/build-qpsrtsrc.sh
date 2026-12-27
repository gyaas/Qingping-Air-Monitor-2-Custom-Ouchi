#!/bin/sh
# Build libgstqpsrtsrc.so for Qingping (aarch64, glibc 2.29).
# Same constraints as build-qpjanussrc.sh: GST_DISABLE_GST_DEBUG
# (device libgstreamer lacks _gst_debug_min), stub libs with
# real SONAMEs.
# libsrt 1.5.4 (vendored in srt/, MPL-2.0, see srt/LICENSE)
# is compiled from source and linked statically, with
# encryption enabled against the device OpenSSL 1.1
# (libssl.so.1.1 / libcrypto.so.1.1), so SRT passphrase
# streams work. C++ runtime: zig's libc++ is linked
# statically (the device libstdc++ ABI does not match the
# libc++ headers zig compiles with).
set -e
cd "$(dirname "$0")"
ZIGCC="venv/bin/python -m ziglang cc -target aarch64-linux-gnu.2.29"
ZIGCXX="venv/bin/python -m ziglang c++ -target aarch64-linux-gnu.2.29"
mkdir -p stubs-qpsrt srt-obj

gen_stub() {
    name="$1"; soname="$2"; shift 2
    src="stubs-qpsrt/${name}.c"
    : > "$src"
    for s in "$@"; do
        echo "int ${s}(){return 0;}" >> "$src"
    done
    $ZIGCC -shared -fPIC -Wl,-soname,"$soname" -o "stubs-qpsrt/${soname}" "$src"
    ln -sf "$soname" "stubs-qpsrt/lib${name}.so"
}

gen_stub gstreamer-1.0 libgstreamer-1.0.so.0 \
    _gst_buffer_type _gst_caps_type _gst_element_error_printf \
    _gst_event_type _gst_segment_type gst_buffer_map \
    gst_buffer_new_allocate gst_buffer_unmap gst_caps_new_simple \
    gst_caps_unref gst_element_add_pad \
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
    SSL_CTX_free SSL_CTX_new
gen_stub crypto libcrypto.so.1.1 \
    ERR_print_errors_fp EVP_CIPHER_CTX_ctrl EVP_CIPHER_CTX_free \
    EVP_CIPHER_CTX_new EVP_CIPHER_CTX_set_padding \
    EVP_CipherFinal_ex EVP_CipherInit_ex EVP_CipherUpdate \
    EVP_DecryptInit_ex EVP_EncryptInit_ex \
    EVP_aes_128_ctr EVP_aes_128_ecb EVP_aes_128_gcm \
    EVP_aes_192_ctr EVP_aes_192_ecb EVP_aes_192_gcm \
    EVP_aes_256_ctr EVP_aes_256_ecb EVP_aes_256_gcm \
    PKCS5_PBKDF2_HMAC_SHA1 RAND_bytes

# Compile libsrt + haicrypt (cached objects in srt-obj/).
SRT_DEFS="-DLINUX -DSRT_ENABLE_APP_READER -DSRT_ENABLE_CLOSE_SYNCH -DSRT_ENABLE_ENCRYPTION -DUSE_OPENSSL_EVP -DCRYSPR2 -DSRT_VERSION=\"1.5.4\""
SRT_INC="-Iopenssl-headers -Isrt/srtcore -Isrt/haicrypt -Isrt/include"

# Source list from srtcore/filelist.maf: bonding (group*.cpp)
# and C++11 sync (sync_cxx11.cpp) are excluded, matching
# ENABLE_BONDING=OFF / ENABLE_STDCXX_SYNC=OFF.
SRCS="srt/srtcore/api.cpp srt/srtcore/buffer_snd.cpp \
srt/srtcore/buffer_rcv.cpp srt/srtcore/buffer_tools.cpp \
srt/srtcore/cache.cpp srt/srtcore/channel.cpp \
srt/srtcore/common.cpp srt/srtcore/core.cpp \
srt/srtcore/crypto.cpp srt/srtcore/epoll.cpp \
srt/srtcore/fec.cpp srt/srtcore/handshake.cpp \
srt/srtcore/list.cpp srt/srtcore/logger_default.cpp \
srt/srtcore/logger_defs.cpp srt/srtcore/logging.cpp \
srt/srtcore/md5.cpp srt/srtcore/packet.cpp \
srt/srtcore/packetfilter.cpp srt/srtcore/queue.cpp \
srt/srtcore/congctl.cpp srt/srtcore/socketconfig.cpp \
srt/srtcore/srt_c_api.cpp srt/srtcore/srt_compat.c \
srt/srtcore/strerror_defs.cpp srt/srtcore/sync.cpp \
srt/srtcore/sync_posix.cpp srt/srtcore/tsbpd_time.cpp \
srt/srtcore/window.cpp srt/haicrypt/cryspr.c \
srt/haicrypt/cryspr-openssl-evp.c srt/haicrypt/hcrypt.c \
srt/haicrypt/hcrypt_ctx_rx.c srt/haicrypt/hcrypt_ctx_tx.c \
srt/haicrypt/hcrypt_rx.c srt/haicrypt/hcrypt_sa.c \
srt/haicrypt/hcrypt_tx.c srt/haicrypt/hcrypt_xpt_srt.c \
srt/haicrypt/haicrypt_log.cpp"

# sh has no export -f; compile in a simple parallel loop.
OBJS=""
pids=""
for src in $SRCS; do
    obj="srt-obj/$(echo "$src" | tr '/' '_').o"
    OBJS="$OBJS $obj"
    if [ ! -f "$obj" ] || [ "$src" -nt "$obj" ]; then
        case "$src" in
            *.cpp)
                $ZIGCXX -Os -fPIC -std=c++11 \
                    -ffunction-sections -fdata-sections \
                    $SRT_DEFS $SRT_INC -c "$src" -o "$obj" & ;;
            *)
                $ZIGCC -Os -fPIC \
                    -ffunction-sections -fdata-sections \
                    $SRT_DEFS $SRT_INC -c "$src" -o "$obj" & ;;
        esac
        pids="$pids $!"
        # Keep at most 3 compilers running.
        while [ "$(jobs | wc -l)" -ge 3 ]; do
            sleep 1
        done
    fi
done
for pid in $pids; do
    wait "$pid"
done

$ZIGCXX -shared -fPIC -Os -s -DGST_DISABLE_GST_DEBUG \
    -DPACKAGE='"qingping-home"' -DQP_SRT_ENCRYPTION \
    -Wl,--gc-sections \
    -Igen -Igst -Igstbase/gst-libs -Iglib -Iglib/glib -Iglib/gobject \
    -Isrt/include -Isrt/srtcore \
    -o libgstqpsrtsrc.so gstqpsrtsrc.c qppace.c $OBJS \
    -Lstubs-qpsrt -Wl,--no-as-needed \
    -lgstreamer-1.0 -lglib-2.0 -lgobject-2.0 -lssl -lcrypto \
    -lpthread -lm -ldl
echo built
readelf -d libgstqpsrtsrc.so | grep NEEDED
ls -l libgstqpsrtsrc.so
nm -D --undefined-only libgstqpsrtsrc.so | grep -v GLIBC
