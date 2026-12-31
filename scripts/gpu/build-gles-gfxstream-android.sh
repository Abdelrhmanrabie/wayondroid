#!/bin/bash
# Builds the guest half of the gfxstream GL path: gfxstream's own GLES encoder
# as the guest's EGL/GLES driver, so the guest's GLES calls are encoded and
# replayed on the host's GLES by libgfxstream_backend.so.
#
# Three libraries come out, all for the guest's /vendor/lib64/egl:
#   libEGL_gfxstream.so        EGL, the host connection, the kumquat transport
#   libGLESv2_gfxstream.so     the GLES2 encoder
#   libGLESv1_CM_gfxstream.so  the GLES1 encoder
#
# Where the pieces come from:
#   - the encoder, the codec and the EGL front end are gfxstream's (deps/gfxstream)
#   - the transport (VirtGpu over the kumquat socket, the address-space stream,
#     the AHardwareBuffer gralloc and the ANativeWindow helper) is the copy of
#     the same gfxstream guest platform that ships inside Mesa and that the
#     guest's Vulkan driver already uses (deps/mesa, src/gfxstream/guest)
#   - the kumquat FFI static library is the one scripts/gpu/build-mesa-gfxstream-android.sh
#     already builds, so GLES and Vulkan talk to the same server the same way
#   - protobuf-lite is compiled from a pinned tarball; the generated
#     ProgramBinary sources are vendored in gpu/gles/gen so no protoc is needed
#   - gpu/gles/shim holds the small AOSP headers the NDK does not ship and the
#     platform files this guest does not need to compile (see its README)
#
# Usage: scripts/gpu/build-gles-gfxstream-android.sh [--clean]
# Env:   MESA_DIR, GFXSTREAM_DIR  use an existing checkout instead of deps/
# Output: build/gles-android-aarch64/lib{EGL,GLESv2,GLESv1_CM}_gfxstream.so
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
source "$REPO_DIR/scripts/lib/deps.sh"

CLEAN=0
for arg in "$@"; do
    case "$arg" in
        --clean) CLEAN=1 ;;
        *) echo "ERROR: unknown arg: $arg" >&2; exit 1 ;;
    esac
done

ANDROID_HOME="${ANDROID_HOME:-$HOME/Android/Sdk}"
NDK_DIR="$(ls -d "$ANDROID_HOME"/ndk/* 2>/dev/null | sort -V | tail -1)"
[ -d "$NDK_DIR" ] || { echo "ERROR: no NDK at $ANDROID_HOME/ndk/*" >&2; exit 1; }
NDK_BIN="$NDK_DIR/toolchains/llvm/prebuilt/linux-x86_64/bin"
# The guest is Android 13
API=33
TRIPLE=aarch64-linux-android
CXX="$NDK_BIN/${TRIPLE}${API}-clang++"
CC="$NDK_BIN/${TRIPLE}${API}-clang"
AR="$NDK_BIN/llvm-ar"
STRIP="$NDK_BIN/llvm-strip"

OUT_DIR="$REPO_DIR/build/gles-android-aarch64"
[ "$CLEAN" = 1 ] && rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR"/{obj-egl,obj-gles2,obj-gles1,obj-proto,log}

# ── sources ──
if [ -n "${MESA_DIR:-}" ]; then
    echo "==> mesa: $MESA_DIR (from the environment)"
else
    MESA_DIR="$(dep_dir mesa)"
    dep_apply_patches mesa "$REPO_DIR/deps/mesa-patches/mesa"
fi
if [ -n "${GFXSTREAM_DIR:-}" ]; then
    echo "==> gfxstream: $GFXSTREAM_DIR (from the environment)"
else
    GFXSTREAM_DIR="$(dep_dir gfxstream)"
    dep_apply_patches gfxstream "$REPO_DIR/deps/gfxstream-patches/gfxstream"
fi
# ── object cache ──
# Every object below is reused when it exists, which is what keeps a rerun
# cheap - and what silently defeats a patch: dep_apply_patches rewrites the
# sources in place, `[ -f "$obj" ] || compile` then links the previous build's
# code, and the change is invisible except on the phone. That is exactly what
# happened to the ring-size fallback in deps/mesa-patches/mesa/07: the patch
# applied, the object was the old one, and the guest kept asking the host for a
# zero-byte ring blob. The stamp below makes any change to the pins, to either
# patch set, or to this script rebuild everything.
STAMP="$OUT_DIR/.obj-stamp"
STAMP_HASH="$(
    { cat "$REPO_DIR/deps/deps.list"
      cat "$REPO_DIR"/deps/mesa-patches/mesa/*.patch
      cat "$REPO_DIR"/deps/gfxstream-patches/gfxstream/*.patch
      cat "$0"
    } | sha1sum | cut -c1-16
)"
if [ -f "$STAMP" ] && [ "$(cat "$STAMP")" != "$STAMP_HASH" ]; then
    echo "==> pins, patches or this script changed since the last GLES build; rebuilding every object"
    rm -rf "$OUT_DIR"/obj-egl "$OUT_DIR"/obj-gles2 "$OUT_DIR"/obj-gles1 "$OUT_DIR"/obj-proto
fi
mkdir -p "$OUT_DIR"/{obj-egl,obj-gles2,obj-gles1,obj-proto,log}
printf '%s\n' "$STAMP_HASH" > "$STAMP"

MESA_GUEST="$MESA_DIR/src/gfxstream/guest"
[ -d "$MESA_GUEST/platform/kumquat" ] || { echo "ERROR: $MESA_GUEST/platform/kumquat missing" >&2; exit 1; }
[ -d "$GFXSTREAM_DIR/guest/GLESv2_enc" ] || { echo "ERROR: $GFXSTREAM_DIR/guest/GLESv2_enc missing" >&2; exit 1; }

# The kumquat FFI comes from the Mesa build: same crate, same pin, already
# cross-compiled for aarch64-android.
FFI_A="$REPO_DIR/build/mesa-android-aarch64/cargo/target/aarch64-linux-android/release/libvirtgpu_kumquat_ffi.a"
FFI_INC="$MESA_DIR/src/virtio/virtgpu_kumquat_ffi/include"
if [ ! -f "$FFI_A" ]; then
    echo "ERROR: $FFI_A is missing." >&2
    echo "       Run scripts/gpu/build-mesa-gfxstream-android.sh first: the GLES" >&2
    echo "       driver links the same kumquat FFI the Vulkan driver does." >&2
    exit 1
fi

# ── protobuf-lite (the encoder's ProgramBinary format) ──
PB_VER=21.12
PB_URL="https://github.com/protocolbuffers/protobuf/archive/refs/tags/v${PB_VER}.tar.gz"
PB_SHA=22fdaf641b31655d4b2297f9981fa5203b2866f8332d3c6333f6b0107bb320de
PB_TAR="$OUT_DIR/protobuf-${PB_VER}.tar.gz"
PB_SRC="$OUT_DIR/protobuf-${PB_VER}"
dep_fetch_tarball "$PB_URL" "$PB_SHA" "$PB_TAR"
[ -d "$PB_SRC/src/google/protobuf" ] || tar xzf "$PB_TAR" -C "$OUT_DIR"

# ── compile ──
INC=(
    -I"$REPO_DIR/gpu/gles/shim"
    -I"$REPO_DIR/gpu/gles/gen"
    -I"$PB_SRC/src"
    -I"$GFXSTREAM_DIR/guest/egl"
    -I"$GFXSTREAM_DIR/guest/GLESv2_enc"
    -I"$GFXSTREAM_DIR/guest/GLESv1_enc"
    -I"$GFXSTREAM_DIR/guest/OpenglCodecCommon"
    -I"$GFXSTREAM_DIR/guest/OpenglCodecCommon/include"
    -I"$GFXSTREAM_DIR/guest/OpenglSystemCommon"
    -I"$GFXSTREAM_DIR/guest/android-emu"
    -I"$GFXSTREAM_DIR/guest/android-emu/aemu/base"
    -I"$GFXSTREAM_DIR/guest/renderControl_enc"
    -I"$GFXSTREAM_DIR/guest/gralloc_cb/include"
    -I"$GFXSTREAM_DIR/guest/qemupipe/include"
    -I"$GFXSTREAM_DIR/guest/qemupipe/include-types"
    -I"$GFXSTREAM_DIR/third_party/opengl/include"
    -I"$GFXSTREAM_DIR/third_party/vulkan/include"
    -I"$GFXSTREAM_DIR/third_party/drm/include"
    -I"$GFXSTREAM_DIR/third_party/android/include"
    -I"$GFXSTREAM_DIR/common/logging/include"
    -I"$GFXSTREAM_DIR/common/etc/include"
    -I"$GFXSTREAM_DIR/common/base/include"
    -I"$MESA_DIR/include/android_stub"
    -I"$MESA_DIR/src"
    -I"$MESA_GUEST/iostream/include"
    -I"$MESA_GUEST/platform/include"
    -I"$MESA_GUEST/platform/kumquat"
    -I"$MESA_GUEST/GoldfishAddressSpace/include"
    -I"$MESA_GUEST/android"
    -I"$MESA_GUEST/android/include"
    -I"$FFI_INC"
)
DEF=(
    -DANDROID=1
    -D_FILE_OFFSET_BITS=64
    -DGL_GLEXT_PROTOTYPES
    -DEGL_EGLEXT_PROTOTYPES
    -DWITH_GLES2
)
CXXFLAGS=(-std=gnu++17 -fPIC -O2 -fno-exceptions -fno-rtti -Wall -Wno-unused-parameter -Wno-unused-variable -Wno-unused-function)

# Every failure prints the compiler's own output, so the next run is a fix and
# not a guess. The log file keeps the whole thing when the shell is quiet.
compile() {
    local obj="$1" src="$2"; shift 2
    local log="$OUT_DIR/log/$(basename "$obj" .o).log"
    local cc="$CXX" flags=("${CXXFLAGS[@]}")
    case "$src" in
        *.c) cc="$CC"; flags=(-fPIC -O2) ;;
    esac
    if ! "$cc" "${flags[@]}" "${DEF[@]}" "$@" "${INC[@]}" -c "$src" -o "$obj" >"$log" 2>&1; then
        echo "FAILED: $src" >&2
        cat "$log" >&2
        return 1
    fi
}

echo "==> compiling gfxstream codec + support"
SUPPORT=()
for f in "$GFXSTREAM_DIR"/guest/OpenglCodecCommon/*.cpp \
         "$GFXSTREAM_DIR/common/etc/etc.cpp" \
         "$GFXSTREAM_DIR/common/logging/logging.cpp" \
         "$GFXSTREAM_DIR"/guest/android-emu/aemu/base/{AlignedBuf,StringFormat,Path,Process,Pool,Tracing}.cpp; do
    [ -f "$f" ] || continue
    obj="$OUT_DIR/obj-proto/support_$(basename "$f" .cpp).o"
    [ -f "$obj" ] || compile "$obj" "$f" -DLOG_TAG='"eglCodecCommon"'
    SUPPORT+=("$obj")
done

echo "==> compiling protobuf-lite $PB_VER"
PROTO=()
for f in any_lite arena arenastring arenaz_sampler extension_set generated_enum_util \
         generated_message_tctable_lite generated_message_util implicit_weak_message \
         inlined_string_field io/coded_stream io/io_win32 io/strtod io/zero_copy_stream \
         io/zero_copy_stream_impl io/zero_copy_stream_impl_lite map message_lite parse_context \
         repeated_field repeated_ptr_field stubs/bytestream stubs/common stubs/int128 \
         stubs/status stubs/statusor stubs/stringpiece stubs/stringprintf \
         stubs/structurally_valid stubs/strutil stubs/time wire_format_lite; do
    obj="$OUT_DIR/obj-proto/pb_$(echo "$f" | tr '/' '_').o"
    [ -f "$obj" ] || compile "$obj" "$PB_SRC/src/google/protobuf/$f.cc"
    PROTO+=("$obj")
done
obj="$OUT_DIR/obj-proto/ProgramBinary.pb.o"
[ -f "$obj" ] || compile "$obj" "$REPO_DIR/gpu/gles/gen/ProgramBinary.pb.cc"
PROTO+=("$obj")

echo "==> compiling the GLES2 encoder"
GLES2=()
# guest/GLESv2/gl2.cpp is what libEGL's loadGLESClientAPI looks for by name: it
# is the only file exporting init_emul_gles. It includes gl2_entry.cpp itself,
# so that file is skipped here - keeping both would define every entry point
# twice.
for f in "$GFXSTREAM_DIR"/guest/GLESv2_enc/*.cpp "$GFXSTREAM_DIR"/guest/GLESv2/gl2.cpp \
         "$REPO_DIR"/gpu/gles/shim/gles2_context_accessor.cpp; do
    case "$(basename "$f")" in gl2_entry.cpp) continue ;; esac
    obj="$OUT_DIR/obj-gles2/$(basename "$f" .cpp).o"
    [ -f "$obj" ] || compile "$obj" "$f" -DLOG_TAG='"emuglGLESv2_enc"'
    GLES2+=("$obj")
done

echo "==> compiling the GLES1 encoder"
GLES1=()
# Same as GLES2 below: guest/GLESv1/gl.cpp exports init_emul_gles and includes
# gl_entry.cpp itself.
for f in "$GFXSTREAM_DIR"/guest/GLESv1_enc/*.cpp "$GFXSTREAM_DIR"/guest/GLESv1/gl.cpp \
         "$REPO_DIR"/gpu/gles/shim/gles1_context_accessor.cpp; do
    case "$(basename "$f")" in gl_entry.cpp) continue ;; esac
    obj="$OUT_DIR/obj-gles1/$(basename "$f" .cpp).o"
    [ -f "$obj" ] || compile "$obj" "$f" -DLOG_TAG='"emuglGLESv1_enc"'
    GLES1+=("$obj")
done

echo "==> compiling EGL and the kumquat transport"
EGL=()
for f in "$GFXSTREAM_DIR"/guest/egl/*.cpp \
         "$GFXSTREAM_DIR"/guest/OpenglSystemCommon/{HostConnection,ThreadInfo,FormatConversions,ProcessPipe,QemuPipeStream,VirtioGpuPipeStream}.cpp \
         "$GFXSTREAM_DIR"/guest/renderControl_enc/{renderControl_enc,ExtendedRenderControl}.cpp \
         "$GFXSTREAM_DIR"/guest/qemupipe/{qemu_pipe_common,qemu_pipe_guest}.cpp \
         "$GFXSTREAM_DIR"/guest/android-emu/aemu/base/threads/AndroidThread_pthread.cpp \
         "$GFXSTREAM_DIR"/guest/android-emu/aemu/base/ring_buffer.c \
         "$MESA_GUEST"/platform/VirtGpu.cpp \
         "$MESA_GUEST"/platform/kumquat/{VirtGpuKumquatDevice,VirtGpuKumquatBlob,VirtGpuKumquatBlobMapping,VirtGpuKumquatSync}.cpp \
         "$MESA_GUEST"/GoldfishAddressSpace/{AddressSpaceStream,VirtioGpuAddressSpaceStream,GoldfishAddressSpaceStream,goldfish_address_space}.cpp \
         "$MESA_GUEST"/android/{GrallocGoldfish,ANativeWindowAndroid}.cpp \
         "$REPO_DIR"/gpu/gles/shim/{platform_stubs,gralloc_platform,ahb_native_handle}.cpp; do
    [ -f "$f" ] || continue
    obj="$OUT_DIR/obj-egl/$(basename "$f" .cpp).o"
    [ -f "$obj" ] || compile "$obj" "$f" -DLOG_TAG='"EGL_gfxstream"'
    EGL+=("$obj")
done

# ── link ──
# -Wl,--no-undefined: a missing symbol is a build failure here, not a dlopen
# failure on his phone. -static-libstdc++ because the guest has no libc++_shared.
LINK_COMMON=(-shared -static-libstdc++ -Wl,--no-undefined -Wl,-z,max-page-size=16384 -Wl,-z,now)
LINK_ENCODER=(-shared -static-libstdc++ -Wl,-z,max-page-size=16384 -Wl,-z,now)
# No -landroid: it is a system library, and libEGL dlopens this driver in the
# guest's sphal namespace, where vendor code may use the LLNDK and nothing
# else. A DT_NEEDED on it is a driver that never loads and a guest that never
# boots. AHardwareBuffer_* and ANativeWindow_* both come from libnativewindow.
LIBS=(-llog -lnativewindow -lsync -ldl -lm)

# The driver and the two encoders point at each other: HostConnection builds a
# GLEncoder/GL2Encoder, and those reach the connection back through
# getEGLThreadInfo() and HostConnection::get(). One dlopen group resolves both
# directions together, so the encoders leave those four symbols undefined and
# the driver, which carries the DT_NEEDED on them, answers them. That is the
# split the AOSP build has between libEGL_emulation and libGLESv1_CM_emulation.
# The driver keeps -Wl,--no-undefined because everything it needs is in the
# group; the encoders cannot, or the cycle stops the link.

echo "==> linking libGLESv2_gfxstream.so"
"$CXX" "${LINK_ENCODER[@]}" -Wl,-soname,libGLESv2_gfxstream.so \
    -o "$OUT_DIR/libGLESv2_gfxstream.so" \
    "${GLES2[@]}" "${SUPPORT[@]}" "${PROTO[@]}" "${LIBS[@]}"

echo "==> linking libGLESv1_CM_gfxstream.so"
"$CXX" "${LINK_ENCODER[@]}" -Wl,-soname,libGLESv1_CM_gfxstream.so \
    -o "$OUT_DIR/libGLESv1_CM_gfxstream.so" \
    "${GLES1[@]}" "${SUPPORT[@]}" "${LIBS[@]}"

echo "==> linking libEGL_gfxstream.so"
"$CXX" "${LINK_COMMON[@]}" -Wl,-soname,libEGL_gfxstream.so \
    -o "$OUT_DIR/libEGL_gfxstream.so" \
    "${EGL[@]}" "${SUPPORT[@]}" "$FFI_A" \
    -L"$OUT_DIR" -l:libGLESv2_gfxstream.so -l:libGLESv1_CM_gfxstream.so \
    "${LIBS[@]}" -Wl,-rpath,'$ORIGIN'

for lib in libEGL_gfxstream.so libGLESv2_gfxstream.so libGLESv1_CM_gfxstream.so; do
    "$STRIP" --strip-unneeded "$OUT_DIR/$lib"
done

# A driver that is not aarch64 or still needs something the guest has not got
# is the kind of thing that shows up as a black screen, so say it here.
for lib in libEGL_gfxstream.so libGLESv2_gfxstream.so libGLESv1_CM_gfxstream.so; do
    if "$NDK_BIN/llvm-readelf" -d "$OUT_DIR/$lib" | grep -q NEEDED; then
        echo "== $lib needs: $("$NDK_BIN/llvm-readelf" -d "$OUT_DIR/$lib" | sed -n 's/.*NEEDED.*\[\(.*\)\]/\1/p' | tr '\n' ' ')"
    fi
done
ls -la "$OUT_DIR"/libEGL_gfxstream.so "$OUT_DIR"/libGLESv2_gfxstream.so "$OUT_DIR"/libGLESv1_CM_gfxstream.so
