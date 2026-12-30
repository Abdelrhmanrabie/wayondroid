# The guest's GLES driver

The guest's GLES now runs on the host's GLES. `libEGL_gfxstream.so` is
gfxstream's own EGL front end, the two `libGLES*_gfxstream.so` are its
encoders, and every GL call the guest makes is encoded onto the kumquat socket
where `libgfxstream_backend.so` replays it on the phone's Mali driver.

That is the EGL-on-EGL path: the guest's GLES calls become the host's GLES
calls. No Vulkan in between, no translator, no EGL-on-Vulkan buffer rules.

## Why this rather than virgl or ANGLE

- **ANGLE** in the guest runs GLES on Vulkan, so it needs the host's Vulkan
  renderer to accept the guest's buffers. It refused them ("Data buffers
  should be vulkanOnly") and the whole frame path stopped there.
- **virgl** needs a guest Mesa built with the `vtest` winsys. The vendor
  images ship Mesa's *virtio-gpu* client instead (`__driDriverGetExtensions_virtio_gpu`,
  no `vtest` anywhere), which needs a `/dev/dri` virtio-gpu node this container
  does not have. The Android 13 vendor image has no `/lib64/dri` at all.
- **gfxstream's guest encoder** is the guest half the host backend was built
  for. The host already serves it (`decoders=gles`), and the transport is the
  kumquat socket the Vulkan HAL already uses.

## What is built

`scripts/gpu/build-gles-gfxstream-android.sh`, run by `build-gpu.sh` after the
Mesa step (it links the same kumquat FFI static library), produces:

| library | what it is |
| --- | --- |
| `libEGL_gfxstream.so` | gfxstream's EGL (`guest/egl`), `HostConnection`, the kumquat VirtGpu device, the virtgpu address-space stream, the AHardwareBuffer gralloc, the ANativeWindow helper |
| `libGLESv2_gfxstream.so` | the GLES2 encoder (`guest/GLESv2_enc`) and the codec (`guest/OpenglCodecCommon`) |
| `libGLESv1_CM_gfxstream.so` | the GLES1 encoder, same codec |

The Android loader looks for `/vendor/lib64/egl/libEGL_<ro.hardware.egl>.so`
and `libGLESv2_<tag>.so`, so the three are staged there and
`ro.hardware.egl=gfxstream`. `rootless_prep.cpp` does that only when the GLES2
encoder is actually present: an EGL driver without an encoder is a black
screen with nothing in the log.

`libEGL_gfxstream.so` links the two encoder libraries, the way ANGLE's
`libGLESv2_angle.so` links `libEGL_angle.so`, so `HostConnection` can build the
encoder objects. It carries `DT_RUNPATH=$ORIGIN` because they sit next to each
other in `/vendor/lib64/egl`, which is not on the default search path.

## Where the transport comes from

`deps/mesa` (Mesa 25.3.6) carries the guest copy of the gfxstream platform that
its Vulkan driver uses: `src/gfxstream/guest/platform` (the VirtGpu interface
and the kumquat device), `GoldfishAddressSpace` (the address-space stream),
`android` (gralloc and the ANativeWindow helper) and `iostream`. The GLES build
compiles those same files, so GLES and Vulkan reach kumquat through one
implementation.

`VIRTGPU_KUMQUAT=1` (already exported for the guest by `rootless_rc`) makes
`VirtGpuDevice::getInstance` return the kumquat device, so the address-space
stream runs over the socket instead of a DRM node.

Two patches make that work:

- `deps/gfxstream-patches/gfxstream/10-gles-transport-kumquat.patch` - with
  `ro.hardware.egl=gfxstream`, `HostConnection` returns
  `HOST_CONNECTION_VIRTIO_GPU_ADDRESS_SPACE` straight away. Without it the
  transport comes from `ro.boot.hardware.gltransport`, which cannot be set from
  a property file, and the fallback for a GLES capset is the qemu pipe, which
  this container does not have.
- `deps/mesa-patches/mesa/06-anativewindow-android13.patch` -
  `ANativeWindow_setUsage/queueBuffer/dequeueBuffer/cancelBuffer` only exist
  from API 34 and this guest is Android 13. The patch uses the ANativeWindow
  struct methods instead, which have been in libui since the beginning.

## gpu/gles

- `gen/ProgramBinary.pb.{h,cc}` - the encoder's program-binary format, generated
  once with protoc 21.12 (`--cpp_out=lite`) and committed, so the build needs no
  protoc. It is guest-local: the host never parses it.
- `shim/` - headers the NDK does not ship, each with the reason at the top:
  `android-base/properties.h` and `cutils/properties.h` over
  `__system_property_get`, `cutils/trace.h` as no-ops, an empty `xf86drm.h`
  (`egl.cpp` includes it and uses nothing from it), Mesa's `util/` bits
  (`log.h`, `macros.h`, `os_misc.h`, `perf/cpu_trace.h`), a
  `GfxStreamVulkanMapper.h` that reports unavailable (GLES blobs never carry a
  Vulkan device id, so the kumquat device takes its plain mmap path), and two
  platform files: `platform_stubs.cpp` for the DRM backend that is never called
  and `gralloc_platform.cpp` for the gralloc choice (always `GoldfishGralloc`:
  this guest's `ro.hardware.gralloc=vine` hands out goldfish handles, and the
  minigbm implementation needs headers this build does not have).
- protobuf-lite is compiled from the pinned tarball (`deps.sh`
  `dep_fetch_tarball`, sha256 in the script); 31 files, no cmake, no protoc.

## What the guest does with it

`ro.hardware.egl=gfxstream` and the three libraries staged. `rootless_prep.cpp`
puts `gfxstream` first in the EGL order and `waydroid_prop` leaves
`ro.hardware.vulkan` unset, because with a GLES host there is no Vulkan capset
behind it. `launch_services` asks kumquat for `VINE_GPU_CAPS=gfxstream-gles`
and sets `ANDROID_EGL_ON_EGL=1`, decided from what is staged, so the host and
the guest always agree.

`logs/gpu.txt` lists the three files with `present`/`missing`, so a black screen
is one line away from the answer.

## What is verified, and what is not

Verified here: the three libraries compile and link with
`-Wl,--no-undefined` against NDK r27d for `aarch64-linux-android33`, the two
patches apply to their pinned trees, and the patched `HostConnection` compiles.
The kumquat FFI was a symbol stub for that local link test; CI links the real
cargo-built `libvirtgpu_kumquat_ffi.a`.

Not verified: nothing here has run on the phone. The first run that matters is
the one where the guest's `gpu.txt` says the encoder is staged and the log
shows the guest's first GLES call reaching the host.
