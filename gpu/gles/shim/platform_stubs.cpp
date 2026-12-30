// The DRM/OS virtgpu backend is not used in this guest: VIRTGPU_KUMQUAT is
// always set, so VirtGpu.cpp only ever calls the kumquat device and sync
// helper. These stubs keep libdrm out of the build.
#include "Sync.h"
#include "VirtGpu.h"

VirtGpuDevice* osCreateVirtGpuDevice(enum VirtGpuCapset capset, int32_t descriptor) {
    (void)capset; (void)descriptor;
    return nullptr;
}

namespace gfxstream {
SyncHelper* osCreateSyncHelper() { return nullptr; }
}  // namespace gfxstream
