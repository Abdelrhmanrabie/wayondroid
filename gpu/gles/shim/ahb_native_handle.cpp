// AHardwareBuffer_getNativeHandle for a driver that lives in the vendor
// namespace.
//
// The guest's GLES encoder asks for the native handle behind an
// AHardwareBuffer. The function is declared in vndk/hardware_buffer.h and
// implemented in libandroid.so, which is a system library: libEGL dlopens this
// driver inside the guest's sphal namespace, where vendor code gets the LLNDK
// and nothing else, so linking -landroid produced a driver that could not load
// at all and a guest that never booted. It is also the one AHardwareBuffer call
// the NDK's libnativewindow stub does not declare, which is why dropping
// -landroid stopped the link on this symbol and no other.
//
// The guest's own libnativewindow is where it is at runtime, so it is looked up
// there by name - the same thing gpu/kumquat does for the same call
// (src/main.rs). With no answer the handle is reported absent, which is what
// Mesa's android_stub answers for this function, rather than giving up the
// driver.
#include <android/hardware_buffer.h>

#include <cutils/native_handle.h>

#include <dlfcn.h>

namespace {

using GetNativeHandleFn = const native_handle_t* (*)(const AHardwareBuffer*);

GetNativeHandleFn resolve() {
    // RTLD_NOLOAD: only a libnativewindow that is already up can answer, and
    // this must not be the thing that pulls one in.
    void* const lib = dlopen("libnativewindow.so", RTLD_NOW | RTLD_NOLOAD);
    if (lib == nullptr) return nullptr;
    return reinterpret_cast<GetNativeHandleFn>(dlsym(lib, "AHardwareBuffer_getNativeHandle"));
}

}  // namespace

extern "C" const native_handle_t* AHardwareBuffer_getNativeHandle(
        const AHardwareBuffer* buffer) {
    static const GetNativeHandleFn fn = resolve();
    if (fn == nullptr || buffer == nullptr) return nullptr;
    return fn(buffer);
}
