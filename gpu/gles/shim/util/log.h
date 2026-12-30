// Stand-in for Mesa's src/util/log.h for the guest gfxstream platform files.
#pragma once
#include <android/log.h>

#include "util/macros.h"
#include <cstdarg>
static inline void mesa_loge(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    __android_log_vprint(ANDROID_LOG_ERROR, "gfxstream-guest", fmt, ap);
    va_end(ap);
}
static inline void mesa_logw(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    __android_log_vprint(ANDROID_LOG_WARN, "gfxstream-guest", fmt, ap);
    va_end(ap);
}
static inline void mesa_logd(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    __android_log_vprint(ANDROID_LOG_DEBUG, "gfxstream-guest", fmt, ap);
    va_end(ap);
}
static inline void mesa_logi(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    __android_log_vprint(ANDROID_LOG_INFO, "gfxstream-guest", fmt, ap);
    va_end(ap);
}
