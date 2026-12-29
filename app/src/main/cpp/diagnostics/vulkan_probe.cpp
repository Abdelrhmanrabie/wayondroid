// Does this process get a Vulkan instance and a device at all?
//
// The GPU server builds its renderer inside the app process, and in one run that
// build never returned: no log line after "building the host renderer", for 90 s
// and beyond. The question that decides what to fix is whether the phone's
// driver can come up in this process at all, or whether gfxstream's own
// sequence is what hangs. This probe answers the first half on its own, in the
// same process, without a guest: it loads libvulkan.so and walks the same steps
// the renderer does - instance, physical device, queue families, logical device
// - logging each one.
//
// The Vulkan ABI is spelled out here rather than included from <vulkan/vulkan.h>
// so that this compiles anywhere the rest of the engine does, including a build
// host with no NDK Vulkan headers, and so the probe is independent of whatever
// loader version the app links against: everything is resolved from the
// dlopen'd libvulkan.so.

#include "vulkan_probe.h"

#include <dlfcn.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace vine {
namespace {

using VkFlags = uint32_t;
using VkResult = int32_t;
using VkStructureType = int32_t;
using VkInstance = void*;
using VkPhysicalDevice = void*;
using VkDevice = void*;
using VkQueue = void*;

constexpr VkStructureType kAppInfo = 0;
constexpr VkStructureType kInstanceCreate = 1;
constexpr VkStructureType kDeviceQueueCreate = 2;
constexpr VkStructureType kDeviceCreate = 3;
constexpr VkFlags kQueueGraphics = 0x00000001u;
constexpr uint32_t kApiVersion10 = (1u << 22);

struct VkApplicationInfo {
    VkStructureType sType;
    const void* pNext;
    const char* pApplicationName;
    uint32_t applicationVersion;
    const char* pEngineName;
    uint32_t engineVersion;
    uint32_t apiVersion;
};

struct VkInstanceCreateInfo {
    VkStructureType sType;
    const void* pNext;
    VkFlags flags;
    const VkApplicationInfo* pApplicationInfo;
    uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
};

struct VkDeviceQueueCreateInfo {
    VkStructureType sType;
    const void* pNext;
    VkFlags flags;
    uint32_t queueFamilyIndex;
    uint32_t queueCount;
    const float* pQueuePriorities;
};

struct VkDeviceCreateInfo {
    VkStructureType sType;
    const void* pNext;
    VkFlags flags;
    uint32_t queueCreateInfoCount;
    const VkDeviceQueueCreateInfo* pQueueCreateInfos;
    uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
    const void* pEnabledFeatures;
};

// VkPhysicalDeviceProperties starts with apiVersion, driverVersion, vendorID,
// deviceID, deviceType (five 32-bit fields) and then deviceName[256]. Only the
// name is wanted, so the rest is a buffer wide enough for the whole struct.
constexpr size_t kPropsBytes = 2048;
constexpr size_t kDeviceNameOffset = 20;

// VkQueueFamilyProperties is queueFlags, queueCount, timestampValidBits and a
// VkExtent3D (three 32-bit fields): 24 bytes. Padded so a driver that writes the
// whole struct cannot run off the end of the array.
constexpr size_t kQueueFamilyBytes = 32;

// EGL, same treatment: the renderer is built with EGL enabled, and its
// display/context creation is the other half of the same question.
using EGLDisplay = void*;
using EGLConfig = void*;
using EGLContext = void*;
using EGLint = int32_t;
using EGLBoolean = uint32_t;

constexpr EGLint kEglTrue = 1;
constexpr EGLint kEglNone = 0x3038;
constexpr EGLint kEglVendor = 0x3053;
constexpr EGLint kEglVersion = 0x3054;
constexpr EGLint kEglSurfaceType = 0x3033;
constexpr EGLint kEglPbufferBit = 0x0001;
constexpr EGLint kEglRenderableType = 0x3040;
constexpr EGLint kEglOpenglEs2Bit = 0x0004;
constexpr EGLint kEglRedSize = 0x3024;
constexpr EGLint kEglGreenSize = 0x3023;
constexpr EGLint kEglBlueSize = 0x3022;
constexpr EGLint kEglAlphaSize = 0x3021;
constexpr EGLint kEglContextClientVersion = 0x3098;

using PFN_eglGetDisplay = EGLDisplay (*)(void*);
using PFN_eglInitialize = EGLBoolean (*)(EGLDisplay, EGLint*, EGLint*);
using PFN_eglQueryString = const char* (*)(EGLDisplay, EGLint);
using PFN_eglChooseConfig = EGLBoolean (*)(EGLDisplay, const EGLint*, EGLConfig*, EGLint, EGLint*);
using PFN_eglCreateContext = EGLContext (*)(EGLDisplay, EGLConfig, EGLContext, const EGLint*);
using PFN_eglDestroyContext = EGLBoolean (*)(EGLDisplay, EGLContext);
using PFN_eglTerminate = EGLBoolean (*)(EGLDisplay);

// VkExtensionProperties: char extensionName[256] then a uint32 specVersion.
constexpr size_t kExtensionNameBytes = 256;
constexpr size_t kExtensionBytes = kExtensionNameBytes + 4;

using PFN_vkCreateInstance = VkResult (*)(const VkInstanceCreateInfo*, const void*, VkInstance*);
using PFN_vkDestroyInstance = void (*)(VkInstance, const void*);
using PFN_vkEnumeratePhysicalDevices = VkResult (*)(VkInstance, uint32_t*, VkPhysicalDevice*);
using PFN_vkGetPhysicalDeviceProperties = void (*)(VkPhysicalDevice, void*);
using PFN_vkGetPhysicalDeviceQueueFamilyProperties = void (*)(VkPhysicalDevice, uint32_t*, void*);
using PFN_vkCreateDevice = VkResult (*)(VkPhysicalDevice, const VkDeviceCreateInfo*, const void*, VkDevice*);
using PFN_vkDestroyDevice = void (*)(VkDevice, const void*);
using PFN_vkEnumerateInstanceExtensionProperties = VkResult (*)(const char*, uint32_t*, void*);
using PFN_vkEnumerateDeviceExtensionProperties = VkResult (*)(VkPhysicalDevice, const char*, uint32_t*, void*);

struct Log {
    std::mutex mutex;
    std::string text;
    std::string last;
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();

    void add(const std::string& line) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - started)
                            .count();
        std::lock_guard<std::mutex> lock(mutex);
        text += "[" + std::to_string(ms) + " ms] " + line + "\n";
        last = line;
    }

    std::string copy() {
        std::lock_guard<std::mutex> lock(mutex);
        return text;
    }

    std::string summary(bool finished) {
        std::lock_guard<std::mutex> lock(mutex);
        std::string out = "--- summary\n";
        out += std::string("finished: ") + (finished ? "yes" : "no, the deadline hit first") + "\n";
        out += "last step: " + (last.empty() ? std::string("none") : last) + "\n";
        return out;
    }
};

std::string result_name(VkResult r) {
    switch (r) {
        case 0: return "VK_SUCCESS";
        case 1: return "VK_NOT_READY";
        case 2: return "VK_TIMEOUT";
        case 3: return "VK_EVENT_SET";
        case 4: return "VK_EVENT_RESET";
        case 5: return "VK_INCOMPLETE";
        case -1: return "VK_ERROR_OUT_OF_HOST_MEMORY";
        case -2: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
        case -3: return "VK_ERROR_INITIALIZATION_FAILED";
        case -4: return "VK_ERROR_DEVICE_LOST";
        case -5: return "VK_ERROR_MEMORY_MAP_FAILED";
        case -6: return "VK_ERROR_LAYER_NOT_PRESENT";
        case -7: return "VK_ERROR_EXTENSION_NOT_PRESENT";
        case -8: return "VK_ERROR_FEATURE_NOT_PRESENT";
        case -9: return "VK_ERROR_INCOMPATIBLE_DRIVER";
        case -10: return "VK_ERROR_TOO_MANY_OBJECTS";
        case -11: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
        case -12: return "VK_ERROR_FRAGMENTED_POOL";
        case -1000000000: return "VK_ERROR_SURFACE_LOST_KHR";
        case -1000000001: return "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR";
        case -1000011001: return "VK_ERROR_OUT_OF_DATE_KHR";
        case -1000012000: return "VK_ERROR_VALIDATION_FAILED_EXT";
        default: return "VkResult " + std::to_string(r);
    }
}

void run(Log* log) {
    void* lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (lib == nullptr) {
        const char* why = dlerror();
        log->add(std::string("dlopen libvulkan.so: ") + (why != nullptr ? why : "failed"));
        return;
    }
    log->add("dlopen libvulkan.so: ok");

    auto sym = [&](const char* name) -> void* {
        void* p = dlsym(lib, name);
        log->add(std::string("dlsym ") + name + (p != nullptr ? ": ok" : ": missing"));
        return p;
    };
    auto create_instance = reinterpret_cast<PFN_vkCreateInstance>(sym("vkCreateInstance"));
    auto destroy_instance = reinterpret_cast<PFN_vkDestroyInstance>(sym("vkDestroyInstance"));
    auto enumerate_devices = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(sym("vkEnumeratePhysicalDevices"));
    auto device_props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(sym("vkGetPhysicalDeviceProperties"));
    auto queue_families = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        sym("vkGetPhysicalDeviceQueueFamilyProperties"));
    auto create_device = reinterpret_cast<PFN_vkCreateDevice>(sym("vkCreateDevice"));
    auto destroy_device = reinterpret_cast<PFN_vkDestroyDevice>(sym("vkDestroyDevice"));
    if (create_instance == nullptr || destroy_instance == nullptr || enumerate_devices == nullptr ||
        device_props == nullptr || queue_families == nullptr || create_device == nullptr ||
        destroy_device == nullptr) {
        log->add("the loader is missing a core entry point, stopping");
        return;
    }

    VkApplicationInfo app{};
    app.sType = kAppInfo;
    app.pApplicationName = "vine-probe";
    app.applicationVersion = 1;
    app.pEngineName = "vine-probe";
    app.engineVersion = 1;
    app.apiVersion = kApiVersion10;

    VkInstanceCreateInfo instance_info{};
    instance_info.sType = kInstanceCreate;
    instance_info.pApplicationInfo = &app;

    VkInstance instance = nullptr;
    log->add("vkCreateInstance: entering");
    const VkResult created = create_instance(&instance_info, nullptr, &instance);
    log->add("vkCreateInstance: " + result_name(created));
    if (created != 0 || instance == nullptr) return;

    uint32_t count = 0;
    log->add("vkEnumeratePhysicalDevices: entering");
    const VkResult counted = enumerate_devices(instance, &count, nullptr);
    log->add("vkEnumeratePhysicalDevices: " + result_name(counted) + ", " + std::to_string(count) + " device(s)");
    if (counted != 0 || count == 0) {
        destroy_instance(instance, nullptr);
        return;
    }

    VkPhysicalDevice devices[8] = {};
    const uint32_t want = count < 8 ? count : 8;
    count = want;
    const VkResult listed = enumerate_devices(instance, &count, devices);
    log->add("vkEnumeratePhysicalDevices(array): " + result_name(listed));

    VkPhysicalDevice chosen = nullptr;
    for (uint32_t i = 0; i < count && i < 8; ++i) {
        unsigned char props[kPropsBytes] = {};
        log->add("vkGetPhysicalDeviceProperties(" + std::to_string(i) + "): entering");
        device_props(devices[i], props);
        const auto* words = reinterpret_cast<const uint32_t*>(props);
        const char* name = reinterpret_cast<const char*>(props + kDeviceNameOffset);
        const size_t len = strnlen(name, 256);
        const uint32_t api = words[0], driver = words[1], vendor = words[2], device = words[3];
        log->add("vkGetPhysicalDeviceProperties(" + std::to_string(i) + "): \"" + std::string(name, len) +
                 "\", api " + std::to_string(api >> 22) + "." + std::to_string((api >> 12) & 0x3ff) + "." +
                 std::to_string(api & 0xfff) + ", driver " + std::to_string(driver) + ", vendor 0x" +
                 std::to_string(vendor) + ", device 0x" + std::to_string(device));
        if (chosen == nullptr) chosen = devices[i];
    }
    if (chosen == nullptr) {
        destroy_instance(instance, nullptr);
        return;
    }

    auto enumerate_instance_exts = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
        dlsym(lib, "vkEnumerateInstanceExtensionProperties"));
    auto enumerate_device_exts = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
        dlsym(lib, "vkEnumerateDeviceExtensionProperties"));
    if (enumerate_instance_exts == nullptr || enumerate_device_exts == nullptr) {
        log->add("extension enumeration is missing from the loader, stopping");
        destroy_instance(instance, nullptr);
        return;
    }

    // What this driver offers at instance level, and what gfxstream asks for.
    // The list is gfxstream's own, from host/vulkan/vk_common_operations.cpp at
    // the pinned commit: the instance extensions it enables before it looks for
    // a device.
    const char* const kRequiredInstance[] = {
        "VK_KHR_get_physical_device_properties2",
        "VK_KHR_external_memory_capabilities",
        "VK_KHR_external_semaphore_capabilities",
        "VK_KHR_external_fence_capabilities",
        "VK_KHR_surface",
    };
    uint32_t instance_ext_count = 0;
    enumerate_instance_exts(nullptr, &instance_ext_count, nullptr);
    std::vector<unsigned char> instance_ext_bytes(static_cast<size_t>(instance_ext_count) * kExtensionBytes);
    if (instance_ext_count > 0) {
        enumerate_instance_exts(nullptr, &instance_ext_count, instance_ext_bytes.data());
    }
    std::vector<std::string> instance_names;
    for (uint32_t i = 0; i < instance_ext_count; ++i) {
        const char* name = reinterpret_cast<const char*>(instance_ext_bytes.data() + i * kExtensionBytes);
        instance_names.push_back(std::string(name, strnlen(name, kExtensionNameBytes)));
        log->add("instance extension: " + instance_names.back());
    }
    auto has = [](const std::vector<std::string>& names, const char* needed) {
        for (const auto& n : names) {
            if (n == needed) return true;
        }
        return false;
    };
    std::string missing_instance;
    for (const char* needed : kRequiredInstance) {
        if (!has(instance_names, needed)) missing_instance += std::string(missing_instance.empty() ? "" : ", ") + needed;
    }
    log->add(missing_instance.empty() ? "gfxstream's instance extensions: all present"
                                      : "gfxstream's instance extensions: MISSING " + missing_instance);

    // The same at device level. swapchain, external memory and its fd and
    // dma-buf forms, and the Android hardware buffer import, are the ones the
    // renderer enables unconditionally or as soon as the driver reports them.
    const char* const kRequiredDevice[] = {
        "VK_KHR_swapchain",
        "VK_KHR_external_memory",
        "VK_KHR_external_memory_fd",
        "VK_EXT_external_memory_dma_buf",
        "VK_ANDROID_external_memory_android_hardware_buffer",
    };
    uint32_t device_ext_count = 0;
    enumerate_device_exts(chosen, nullptr, &device_ext_count, nullptr);
    std::vector<unsigned char> device_ext_bytes(static_cast<size_t>(device_ext_count) * kExtensionBytes);
    if (device_ext_count > 0) {
        enumerate_device_exts(chosen, nullptr, &device_ext_count, device_ext_bytes.data());
    }
    std::vector<std::string> device_names;
    for (uint32_t i = 0; i < device_ext_count; ++i) {
        const char* name = reinterpret_cast<const char*>(device_ext_bytes.data() + i * kExtensionBytes);
        device_names.push_back(std::string(name, strnlen(name, kExtensionNameBytes)));
        log->add("device extension: " + device_names.back());
    }
    std::string missing_device;
    for (const char* needed : kRequiredDevice) {
        if (!has(device_names, needed)) missing_device += std::string(missing_device.empty() ? "" : ", ") + needed;
    }
    log->add(missing_device.empty() ? "gfxstream's device extensions: all present"
                                    : "gfxstream's device extensions: MISSING " + missing_device);

    uint32_t families = 0;
    log->add("vkGetPhysicalDeviceQueueFamilyProperties(count): entering");
    queue_families(chosen, &families, nullptr);
    log->add("vkGetPhysicalDeviceQueueFamilyProperties: " + std::to_string(families) + " family(ies)");
    if (families == 0) {
        destroy_instance(instance, nullptr);
        return;
    }
    const uint32_t family_cap = families < 16 ? families : 16;
    unsigned char family_bytes[kQueueFamilyBytes * 16] = {};
    uint32_t family_count = family_cap;
    log->add("vkGetPhysicalDeviceQueueFamilyProperties(array): entering");
    queue_families(chosen, &family_count, family_bytes);
    log->add("vkGetPhysicalDeviceQueueFamilyProperties(array): " + std::to_string(family_count) + " read");

    int32_t graphics_family = -1;
    for (uint32_t i = 0; i < family_count; ++i) {
        const auto* flags = reinterpret_cast<const uint32_t*>(family_bytes + i * kQueueFamilyBytes);
        const auto* queues = flags + 1;
        log->add("family " + std::to_string(i) + ": flags " + std::to_string(*flags) + ", " +
                 std::to_string(*queues) + " queue(s)");
        if (graphics_family < 0 && (*flags & kQueueGraphics) != 0 && *queues > 0) {
            graphics_family = static_cast<int32_t>(i);
        }
    }
    if (graphics_family < 0) {
        log->add("no queue family advertises graphics, stopping");
        destroy_instance(instance, nullptr);
        return;
    }

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info{};
    queue_info.sType = kDeviceQueueCreate;
    queue_info.queueFamilyIndex = static_cast<uint32_t>(graphics_family);
    queue_info.queueCount = 1;
    queue_info.pQueuePriorities = &priority;

    std::vector<const char*> enabled_device_extensions;
    for (const char* needed : kRequiredDevice) {
        if (has(device_names, needed)) enabled_device_extensions.push_back(needed);
    }
    VkDeviceCreateInfo device_info{};
    device_info.sType = kDeviceCreate;
    device_info.queueCreateInfoCount = 1;
    device_info.pQueueCreateInfos = &queue_info;
    device_info.enabledExtensionCount = static_cast<uint32_t>(enabled_device_extensions.size());
    device_info.ppEnabledExtensionNames = enabled_device_extensions.empty() ? nullptr : enabled_device_extensions.data();

    VkDevice device = nullptr;
    log->add("vkCreateDevice: entering (family " + std::to_string(graphics_family) + ")");
    const VkResult device_created = create_device(chosen, &device_info, nullptr, &device);
    log->add("vkCreateDevice: " + result_name(device_created) + " with " +
             std::to_string(enabled_device_extensions.size()) + " extension(s) from gfxstream's set");
    if (device_created == 0) {
        log->add("device created with gfxstream's requirement set");
    } else if (!missing_device.empty()) {
        log->add("device creation failed, and the driver is missing: " + missing_device);
    } else {
        log->add("device creation failed although every extension gfxstream asks for is present");
    }
    if (device_created == 0 && device != nullptr) {
        log->add("tearing down");
        destroy_device(device, nullptr);
    }
    destroy_instance(instance, nullptr);
    log->add("done");
}

// The EGL half: display, config, context, in the same process and with the
// same logging, so a driver that cannot do this is told apart from one that can.
void run_egl(Log* log) {
    void* lib = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
    if (lib == nullptr) {
        const char* why = dlerror();
        log->add(std::string("egl: dlopen libEGL.so: ") + (why != nullptr ? why : "failed"));
        return;
    }
    log->add("egl: dlopen libEGL.so: ok");
    auto sym = [&](const char* name) -> void* {
        void* p = dlsym(lib, name);
        log->add(std::string("egl: dlsym ") + name + (p != nullptr ? ": ok" : ": missing"));
        return p;
    };
    auto get_display = reinterpret_cast<PFN_eglGetDisplay>(sym("eglGetDisplay"));
    auto initialize = reinterpret_cast<PFN_eglInitialize>(sym("eglInitialize"));
    auto query_string = reinterpret_cast<PFN_eglQueryString>(sym("eglQueryString"));
    auto choose_config = reinterpret_cast<PFN_eglChooseConfig>(sym("eglChooseConfig"));
    auto create_context = reinterpret_cast<PFN_eglCreateContext>(sym("eglCreateContext"));
    auto destroy_context = reinterpret_cast<PFN_eglDestroyContext>(sym("eglDestroyContext"));
    auto terminate = reinterpret_cast<PFN_eglTerminate>(sym("eglTerminate"));
    if (get_display == nullptr || initialize == nullptr || choose_config == nullptr ||
        create_context == nullptr) {
        log->add("egl: the library is missing a core entry point, stopping");
        return;
    }

    log->add("eglGetDisplay: entering");
    EGLDisplay display = get_display(nullptr);
    log->add(display != nullptr ? "eglGetDisplay: ok" : "eglGetDisplay: failed");
    if (display == nullptr) return;

    EGLint major = 0, minor = 0;
    log->add("eglInitialize: entering");
    const EGLBoolean initialized = initialize(display, &major, &minor);
    log->add(std::string("eglInitialize: ") + (initialized == kEglTrue ? "ok" : "failed") + ", " +
             std::to_string(major) + "." + std::to_string(minor));
    if (initialized != kEglTrue) return;
    if (query_string != nullptr) {
        const char* vendor = query_string(display, kEglVendor);
        const char* version = query_string(display, kEglVersion);
        log->add(std::string("egl vendor: ") + (vendor != nullptr ? vendor : "?") + ", version " +
                 (version != nullptr ? version : "?"));
    }

    const EGLint config_attribs[] = {kEglSurfaceType, kEglPbufferBit, kEglRenderableType,
                                     kEglOpenglEs2Bit, kEglRedSize, 8, kEglGreenSize, 8,
                                     kEglBlueSize, 8, kEglAlphaSize, 8, kEglNone};
    EGLConfig config = nullptr;
    EGLint configs = 0;
    log->add("eglChooseConfig: entering");
    const EGLBoolean chosen = choose_config(display, config_attribs, &config, 1, &configs);
    log->add(std::string("eglChooseConfig: ") + (chosen == kEglTrue ? "ok" : "failed") + ", " +
             std::to_string(configs) + " config(s)");
    if (chosen != kEglTrue || configs < 1) {
        if (terminate != nullptr) terminate(display);
        return;
    }

    const EGLint context_attribs[] = {kEglContextClientVersion, 2, kEglNone};
    log->add("eglCreateContext: entering");
    EGLContext context = create_context(display, config, nullptr, context_attribs);
    log->add(context != nullptr ? "eglCreateContext: ok" : "eglCreateContext: failed");
    if (context != nullptr && destroy_context != nullptr) destroy_context(display, context);
    if (terminate != nullptr) terminate(display);
    log->add("egl: done");
}

}  // namespace

std::string vulkan_probe(int timeout_ms) {
    Log log;
    std::mutex done_mutex;
    std::condition_variable done_cv;
    int done = 0;
    const int total = 2;
    // Vulkan and EGL run on their own threads: a hang in one must not hide the
    // other, and that is half the point of running both.
    std::thread vulkan([&]() {
        run(&log);
        {
            std::lock_guard<std::mutex> lock(done_mutex);
            ++done;
        }
        done_cv.notify_all();
    });
    std::thread egl([&]() {
        run_egl(&log);
        {
            std::lock_guard<std::mutex> lock(done_mutex);
            ++done;
        }
        done_cv.notify_all();
    });
    bool finished = false;
    {
        std::unique_lock<std::mutex> lock(done_mutex);
        finished = done_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return done == total; });
    }
    if (!finished) {
        // The threads are not joined on purpose: one of them is stuck inside the
        // driver, and a thread cannot be killed. What it reached is in the log.
        log.add("probe did not finish in " + std::to_string(timeout_ms) +
                " ms: the last line before this one is the call it is stuck in");
        vulkan.detach();
        egl.detach();
        return log.copy() + log.summary(false);
    }
    vulkan.join();
    egl.join();
    return log.copy() + log.summary(true);
}

}  // namespace vine
