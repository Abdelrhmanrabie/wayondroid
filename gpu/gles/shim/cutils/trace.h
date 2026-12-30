// Minimal stand-in for AOSP libcutils' cutils/trace.h. The guest does not
// need atrace in this build; the calls become no-ops.
#pragma once

#include <cstdint>

#define ATRACE_TAG_NEVER 0
#define ATRACE_TAG_GRAPHICS (1u << 1)
#ifndef ATRACE_TAG
#define ATRACE_TAG ATRACE_TAG_GRAPHICS
#endif

static inline void atrace_begin(uint64_t, const char*) {}
static inline void atrace_end(uint64_t) {}
static inline void atrace_int(uint64_t, const char*, int32_t) {}
static inline void atrace_init(void) {}
#define ATRACE_INIT() atrace_init()
#define ATRACE_BEGIN(name) atrace_begin(ATRACE_TAG, name)
#define ATRACE_END() atrace_end(ATRACE_TAG)
