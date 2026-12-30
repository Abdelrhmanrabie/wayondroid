// createPlatformGralloc for this guest.
//
// Mesa's guest/android/GfxStreamGralloc.cpp picks MinigbmGralloc when
// ro.hardware.gralloc is "minigbm" and GoldfishGralloc otherwise. This guest
// never has minigbm: ro.hardware.gralloc is "vine", whose handles are goldfish
// gralloc_cb handles, so the choice is always GoldfishGralloc. Providing the
// selector here keeps the minigbm implementation (and its cros_gralloc
// headers) out of the build.
#include "GrallocGoldfish.h"
#include "gfxstream/guest/GfxStreamGralloc.h"

namespace gfxstream {

Gralloc* createPlatformGralloc(int32_t descriptor) {
    (void)descriptor;
    return new GoldfishGralloc();
}

}  // namespace gfxstream
