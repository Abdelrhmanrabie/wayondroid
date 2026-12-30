// Mesa's os_get_page_size over sysconf, for the guest gfxstream platform.
#pragma once
#include <unistd.h>
static inline int os_get_page_size(size_t* page_size) {
    long n = sysconf(_SC_PAGESIZE);
    if (n <= 0) return -1;
    *page_size = static_cast<size_t>(n);
    return 0;
}
