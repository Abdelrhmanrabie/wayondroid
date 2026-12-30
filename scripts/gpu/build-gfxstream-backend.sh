#!/bin/bash
# Cross-compile gfxstream for Android via the NDK: the host renderer
# (libgfxstream_backend.so) with the GLES and Vulkan decoders, and the guest
# GLES encoder that lets the host's EglOnEgl renderer run the guest's GLES on
# the host's own EGL/GLES.
#
# Output (per --abi):
#   build/gfxstream-android-<abi>/libgfxstream_backend.so
#   app/src/main/jniLibs/<jni-abi>/libgfxstream_backend.so
#   app/src/main/jniLibs/<jni-abi>/libc++_shared.so
#
# This is the "host" side of the gfxstream protocol from the bridge's
# perspective: it decodes guest Vulkan command streams and dispatches
# them via dlopen("libvulkan.so") + VK_USE_PLATFORM_ANDROID_KHR. Linked
# into the kumquat server (rutabaga_gfx) which the compositor app runs
# in-process.
#
# See notes/gfxstream-bridge.md.
#
# Usage:
#   scripts/build-gfxstream-backend.sh                   # default --abi=aarch64
#   scripts/build-gfxstream-backend.sh --abi=x86_64
#   scripts/build-gfxstream-backend.sh --abi=both
#   scripts/build-gfxstream-backend.sh --clean

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
# shellcheck source=lib/deps.sh
source "$REPO_DIR/scripts/lib/deps.sh"
GFXSTREAM_DIR="$(dep_dir gfxstream)"
PATCH_DIR="$REPO_DIR/deps/gfxstream-patches/gfxstream"

CLEAN=0
ABIS=""
for arg in "$@"; do
    case "$arg" in
        --clean) CLEAN=1 ;;
        --abi=aarch64) ABIS="aarch64" ;;
        --abi=x86_64)  ABIS="x86_64" ;;
        --abi=both)    ABIS="aarch64 x86_64" ;;
        *) echo "ERROR: unknown arg: $arg" >&2; exit 1 ;;
    esac
done
[ -n "$ABIS" ] || ABIS="aarch64"

# ── NDK + API level ──
ANDROID_HOME="${ANDROID_HOME:-$HOME/Android/Sdk}"
NDK_DIR="$(ls -d "$ANDROID_HOME"/ndk/* 2>/dev/null | sort -V | tail -1)"
[ -d "$NDK_DIR" ] || { echo "ERROR: no NDK at $ANDROID_HOME/ndk/*"; exit 1; }
NDK_BIN="$NDK_DIR/toolchains/llvm/prebuilt/linux-x86_64/bin"
# API 28 is the native floor for this backend; the app minSdk is higher
# but this keeps the backend's direct NDK symbol requirements explicit.
# Need ≥ 26 for AHardwareBuffer_*, ≥ 28 for vkGetMemoryAndroidHardwareBufferANDROID.
API=28

for tool in meson ninja pkg-config; do
    command -v "$tool" >/dev/null || { echo "ERROR: '$tool' not on PATH" >&2; exit 1; }
done

# ── Vendored gfxstream + patches ──
dep_apply_patches gfxstream "$PATCH_DIR"

build_one() {
    local abi="$1"
    local triple jni_abi cpu_family
    case "$abi" in
        aarch64)
            triple=aarch64-linux-android
            jni_abi=arm64-v8a
            cpu_family=aarch64
            ;;
        x86_64)
            triple=x86_64-linux-android
            jni_abi=x86_64
            cpu_family=x86_64
            ;;
        *) echo "ERROR: bad abi: $abi" >&2; return 1 ;;
    esac

    local CC="$NDK_BIN/${triple}${API}-clang"
    local CXX="$NDK_BIN/${triple}${API}-clang++"
    [ -x "$CC" ] || { echo "ERROR: NDK clang missing at $CC"; return 1; }

    local OUT_DIR="$REPO_DIR/build/gfxstream-android-$abi"
    local BUILD_DIR="$GFXSTREAM_DIR/build-android-$abi"

    if [ "$CLEAN" = "1" ]; then
        echo "==> [$abi] wiping $OUT_DIR and $BUILD_DIR"
        rm -rf "$OUT_DIR" "$BUILD_DIR"
    fi

    mkdir -p "$OUT_DIR"

    # ── Header shims ──
    # NDK's sysroot doesn't ship cutils/native_handle.h (libcutils is part
    # of AOSP, not the NDK). gfxstream's vk_android_native_buffer_gfxstream.h
    # unconditionally includes it on Android. Make a shims dir holding only
    # the files we need from third_party/android/include — we deliberately
    # don't expose the android/, vndk/ subdirs there (they would shadow the
    # NDK's own android/* headers).
    local SHIMS_DIR="$OUT_DIR/include-shims"
    mkdir -p "$SHIMS_DIR/cutils"
    cp -f "$GFXSTREAM_DIR/third_party/android/include/cutils/native_handle.h" \
          "$SHIMS_DIR/cutils/"

    # ── Cross file ──
    # meson sees host_machine.system='android'; the patches conditionalise
    # off that. NDK clang does its own sysroot management — no -isystem needed.
    cat >"$OUT_DIR/cross.txt" <<EOF
[binaries]
c = ['$CC', '-I$SHIMS_DIR']
cpp = ['$CXX', '-I$SHIMS_DIR']
ar = '$NDK_BIN/llvm-ar'
strip = '$NDK_BIN/llvm-strip'
pkg-config = 'pkg-config'

[built-in options]
# libc++_shared.so sits next to it in the APK's library dir
# 16 KB page size: the guest and the app both live on a device whose
# kernel may use 16 KB pages, and an unaligned LOAD segment cannot be
# mapped there at all.
cpp_link_args = ['-Wl,-rpath,\$ORIGIN', '-Wl,-z,max-page-size=16384']
c_link_args = ['-Wl,-z,max-page-size=16384']

[host_machine]
system = 'android'
cpu_family = '$cpu_family'
cpu = '$cpu_family'
endian = 'little'
EOF

    # ── Configure + build ──
    if [ ! -f "$BUILD_DIR/build.ninja" ]; then
        # The GLES decoder is the renderer that runs the guest's GLES on the
        # host's own EGL/GLES (gfxstream calls it EglOnEgl). It is the path that
        # is mature on every driver, and it is what this build was missing: with
        # only the Vulkan decoder the renderer goes through the host's Vulkan and
        # its compositor. Ask for both, and fall back to auto if the GLES side
        # cannot be configured here - a host without it still builds.
        # composer is in the list because the host backend links the
        # renderControl decoder unconditionally once GLES is on, and gfxstream
        # only builds it under the composer decoder (host/meson.build:
        # `if use_composer: subdir('renderControl_dec')`). Without it the link
        # fails on renderControl_decoder_context_t::decode.
        if ! meson setup "$BUILD_DIR" "$GFXSTREAM_DIR" \
                --cross-file "$OUT_DIR/cross.txt" \
                -Dgfxstream-build=host \
                -Ddecoders=gles,vulkan,composer \
                --buildtype release \
                -Ddefault_library=shared; then
            echo "==> [$abi] WARNING: host build without the GLES decoder (meson setup failed); retrying with decoders=auto" >&2
            rm -rf "$BUILD_DIR"
            meson setup "$BUILD_DIR" "$GFXSTREAM_DIR" \
                --cross-file "$OUT_DIR/cross.txt" \
                -Dgfxstream-build=host \
                -Ddecoders=auto \
                --buildtype release \
                -Ddefault_library=shared
        fi
    fi
    # Pre-link check: the renderControl decoder must be in the build graph, or
    # the backend links without it and ld.lld reports the missing symbol long
    # after the configuration mistake. A warning, not an error, because the
    # target name is gfxstream's to change.
    if ! grep -qE "renderControl|libcomposer" "$BUILD_DIR/build.ninja" 2>/dev/null; then
        echo "==> [$abi] WARNING: no renderControl decoder in the build graph; the backend may fail to link" >&2
    fi
    ninja -C "$BUILD_DIR" host/libgfxstream_backend.so

    # ── Stage outputs ──
    cp "$BUILD_DIR/host/libgfxstream_backend.so" "$OUT_DIR/"

    # ── Link guard ──
    # Diagnostics, never a gate. The build has already linked; this only says
    # what is in the library. Every path prints what it is doing and what it
    # found, no check can exit the script, and a missing tool is a note.
    echo "==> [$abi] link guard: inspecting $OUT_DIR/libgfxstream_backend.so"
    if [ ! -f "$OUT_DIR/libgfxstream_backend.so" ]; then
        echo "==> [$abi] WARNING: the backend is not at $OUT_DIR/libgfxstream_backend.so, nothing to inspect" >&2
    fi
    local NM=""
    local candidate
    for candidate in "$NDK_BIN/llvm-nm" "$(command -v llvm-nm || true)" "$(command -v nm || true)"; do
        if [ -n "$candidate" ] && [ -x "$candidate" ]; then NM="$candidate"; break; fi
    done
    if [ ! -f "$OUT_DIR/libgfxstream_backend.so" ]; then
        :
    elif [ -z "$NM" ]; then
        echo "==> [$abi] link guard: no nm on this machine, skipping the symbol check"
    else
        echo "==> [$abi] link guard: using $NM"
        local undefined
        undefined="$("$NM" -D --undefined-only "$OUT_DIR/libgfxstream_backend.so" 2>/dev/null | grep -E '_ZN9gfxstream|_ZN3gfx' | head -20 || true)"
        if [ -n "$undefined" ]; then
            echo "==> [$abi] WARNING: the backend imports gfxstream symbols it does not define (decoder list may be incomplete):" >&2
            echo "$undefined" >&2
        else
            echo "==> [$abi] link guard: no undefined gfxstream symbols"
        fi
        local missing=""
        local symbol
        for symbol in stream_renderer_init stream_renderer_resource_create stream_renderer_create_blob; do
            if ! "$NM" -D --defined-only "$OUT_DIR/libgfxstream_backend.so" 2>/dev/null | grep -q " $symbol\$"; then
                missing="$missing $symbol"
            fi
        done
        if [ -n "$missing" ]; then
            echo "==> [$abi] WARNING: the backend does not define:$missing" >&2
        else
            echo "==> [$abi] link guard: entry points present"
        fi
    fi

    local JNILIBS_DIR="$REPO_DIR/app/src/main/jniLibs/$jni_abi"
    mkdir -p "$JNILIBS_DIR"
    cp "$OUT_DIR/libgfxstream_backend.so" "$JNILIBS_DIR/libgfxstream_backend.so"
    local LIBCPP="$NDK_DIR/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/${triple}/libc++_shared.so"
    cp "$LIBCPP" "$JNILIBS_DIR/libc++_shared.so"

    echo "==> [$abi] built libgfxstream_backend.so:"
    ls -la "$OUT_DIR/libgfxstream_backend.so"
    file "$OUT_DIR/libgfxstream_backend.so"
    echo "==> [$abi] staged jniLibs:"
    ls -la "$JNILIBS_DIR/libgfxstream_backend.so" "$JNILIBS_DIR/libc++_shared.so"
}

# ── Guest GLES encoder ──
# The host side of EglOnEgl needs a guest that speaks the gfxstream GLES
# protocol. That encoder is gfxstream's own guest build, and it is what the
# guest's /vendor/lib64/egl gets instead of ANGLE. Built separately from the
# host pass because it is a different gfxstream configuration.
build_guest_gles() {
    local abi="$1"
    # At the pinned gfxstream commit the guest side has no meson build at all:
    # it is Soong (guest/Android.bp) and Bazel (guest/*/BUILD.bazel) only, and
    # the 'gfxstream-build' meson option is unused. Say that once and skip,
    # rather than failing a meson setup that cannot succeed.
    if [ ! -f "$GFXSTREAM_DIR/guest/meson.build" ]; then
        echo "==> [$abi] guest GLES encoder: gfxstream's guest side is Soong/Bazel only at this commit, skipping" >&2
        return 1
    fi
    local triple jni_abi cpu_family
    case "$abi" in
        aarch64) triple=aarch64-linux-android; jni_abi=arm64-v8a; cpu_family=aarch64 ;;
        x86_64)  triple=x86_64-linux-android;  jni_abi=x86_64;     cpu_family=x86_64 ;;
        *) echo "ERROR: bad abi: $abi" >&2; return 1 ;;
    esac
    local CC="$NDK_BIN/${triple}${API}-clang"
    local CXX="$NDK_BIN/${triple}${API}-clang++"
    local OUT_DIR="$REPO_DIR/build/gfxstream-guest-$abi"
    local BUILD_DIR="$GFXSTREAM_DIR/build-guest-$abi"
    local JNILIBS_DIR="$REPO_DIR/app/src/main/jniLibs/$jni_abi"
    mkdir -p "$OUT_DIR" "$JNILIBS_DIR"
    cp -f "$REPO_DIR/build/gfxstream-android-$abi/cross.txt" "$OUT_DIR/cross.txt"
    if [ ! -f "$BUILD_DIR/build.ninja" ]; then
        # Same reason as the host: the renderControl decoder comes from the
        # composer decoder, and the GLES encoder references it.
        if ! meson setup "$BUILD_DIR" "$GFXSTREAM_DIR" \
                --cross-file "$OUT_DIR/cross.txt" \
                -Dgfxstream-build=guest \
                -Ddecoders=gles,composer \
                --buildtype release \
                -Ddefault_library=shared; then
            echo "==> [$abi] guest build without the composer decoder; retrying with gles only" >&2
            rm -rf "$BUILD_DIR"
            meson setup "$BUILD_DIR" "$GFXSTREAM_DIR" \
                --cross-file "$OUT_DIR/cross.txt" \
                -Dgfxstream-build=guest \
                -Ddecoders=gles \
                --buildtype release \
                -Ddefault_library=shared || return 1
        fi
    fi
    ninja -C "$BUILD_DIR" || return 1
    # Names differ between gfxstream versions (libEGL_emulation/libGLESv2_enc
    # vs libEGL_gfxstream/libGLESv2_gfxstream), so take what was produced.
    local found=0
    while IFS= read -r lib; do
        cp -f "$lib" "$OUT_DIR/"
        cp -f "$lib" "$JNILIBS_DIR/"
        echo "==> [$abi] guest GLES: $(basename "$lib")"
        found=$((found + 1))
    done < <(find "$BUILD_DIR" -name 'libEGL*.so' -o -name 'libGLESv2*.so' -o -name 'libGLESv1*.so' | sort)
    [ "$found" -gt 0 ] || { echo "ERROR: [$abi] the guest build produced no EGL/GLES library" >&2; return 1; }
}

for abi in $ABIS; do
    build_one "$abi"
done
for abi in $ABIS; do
    if ! build_guest_gles "$abi"; then
        # A guest encoder that cannot be built must not take the APK down: the
        # Vulkan path still works without it, and the log says so.
        echo "==> [$abi] WARNING: guest GLES encoder not built; the guest stays on the Vulkan path" >&2
    fi
done
