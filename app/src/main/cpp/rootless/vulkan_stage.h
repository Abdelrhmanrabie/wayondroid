#pragma once

#include <string>
#include <vector>

namespace vine::rootless {

// What came of trying to give the app its own copy of the vendor Vulkan driver.
struct VulkanStage {
    int files = 0;                          // files copied into the destination
    std::vector<std::string> names;         // their file names, the driver included
    std::string driver;                     // the driver library, absolute path, empty when none
    std::string source;                     // where it was read from
    std::string error;                      // why it did not work, empty on success
};

// Where the shell (Shizuku) puts its copy when the app cannot read /vendor.
extern const char* const kShellStagedVulkanDir;

// The driver the device's Vulkan ICD declares: /vendor/etc/vulkan/icd.d/*.json
// first, then a scan of /vendor/lib64/hw for vulkan*.so with Mali preferred.
// Empty when the device exposes none the app can name.
std::string vendor_vulkan_driver();

// The DT_NEEDED entries of an ELF64 shared object, in declaration order. Empty
// on a file that is not ELF64 or cannot be read.
std::vector<std::string> elf_needed(const std::string& path);

// Copies the vendor driver and the vendor libraries it needs into dst_dir, which
// the app owns. Libraries the platform itself provides (anything in
// /system/lib64) are never copied: a staged copy shadows the real one, and the
// platform's liblog then binds to the app's libc++_shared.so and fails on
// symbols only the platform libc++ has. Tries a direct read first; when that is denied it copies from the
// directory the shell staged (kShellStagedVulkanDir) instead. A stamp file
// records the driver's size and mtime, so a vendor driver update stages again
// and an unchanged one is a no-op. search_dirs are extra places to resolve a
// needed library name from (the app's own lib dir, typically).
VulkanStage stage_vendor_vulkan(const std::string& dst_dir, const std::vector<std::string>& search_dirs);

} // namespace vine::rootless
