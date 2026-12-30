// Minimal stand-in for AOSP's libbase android-base/properties.h, for the
// gfxstream guest build. Only the two calls the guest makes are provided.
#pragma once

#include <climits>
#include <cstdint>
#include <cstdlib>
#include <string>

#include <sys/system_properties.h>

namespace android {
namespace base {

inline std::string GetProperty(const std::string& key, const std::string& def) {
    char buf[PROP_VALUE_MAX] = {};
    int n = __system_property_get(key.c_str(), buf);
    return n > 0 ? std::string(buf, static_cast<size_t>(n)) : def;
}

inline uint32_t GetUintProperty(const std::string& key, uint32_t def,
                                uint32_t max = UINT_MAX) {
    std::string v = GetProperty(key, "");
    if (v.empty()) return def;
    char* end = nullptr;
    unsigned long n = strtoul(v.c_str(), &end, 0);
    if (end == v.c_str() || (end && *end != '\0') || n > max) return def;
    return static_cast<uint32_t>(n);
}

}  // namespace base
}  // namespace android
