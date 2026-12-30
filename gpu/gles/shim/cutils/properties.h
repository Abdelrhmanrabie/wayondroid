// Minimal stand-in for AOSP libcutils' cutils/properties.h: the legacy
// property_get/property_set wrappers over bionic's __system_property_*.
#pragma once

#include <cstring>
#include <sys/system_properties.h>

#ifndef PROPERTY_VALUE_MAX
#define PROPERTY_VALUE_MAX PROP_VALUE_MAX
#endif

#ifdef __cplusplus
extern "C" {
#endif

static inline int property_get(const char* key, char* value, const char* default_value) {
    int n = __system_property_get(key, value);
    if (n <= 0 && default_value) {
        strncpy(value, default_value, PROP_VALUE_MAX - 1);
        value[PROP_VALUE_MAX - 1] = '\0';
        return static_cast<int>(strlen(value));
    }
    return n;
}

static inline int property_set(const char* key, const char* value) {
    return __system_property_set(key, value);
}

#ifdef __cplusplus
}
#endif
