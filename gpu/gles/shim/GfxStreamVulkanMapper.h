// Stand-in for Mesa's platform/kumquat/vulkan-mapper/GfxStreamVulkanMapper.h.
//
// That mapper turns a kumquat blob into a Vulkan VkDeviceMemory, which only
// the Vulkan driver needs. GLES blobs never carry a Vulkan device id, so the
// kumquat device takes its plain mmap path and never calls this. Providing the
// type here keeps Mesa's Vulkan dispatch-table headers out of the GLES build.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>

typedef void* VkDeviceMemory;
#ifndef VK_NULL_HANDLE
#define VK_NULL_HANDLE nullptr
#endif

struct VulkanMapperData {
    // in
    int64_t handle;
    int32_t handleType;
    uint32_t memoryIdx;
    uint64_t size;

    // out
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint8_t* ptr = nullptr;
};

struct DeviceId {
    uint8_t deviceUUID[16];
    uint8_t driverUUID[16];
};

class GfxStreamVulkanMapper {
   public:
    ~GfxStreamVulkanMapper() {}
    GfxStreamVulkanMapper() {}

    static GfxStreamVulkanMapper* getInstance(std::optional<DeviceId> = std::nullopt) {
        static GfxStreamVulkanMapper mapper;
        return &mapper;
    }

    int32_t map(struct VulkanMapperData*) { return -1; }
    void unmap(struct VulkanMapperData*) {}
};
