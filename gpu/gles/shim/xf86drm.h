// egl.cpp includes <xf86drm.h> but uses nothing from libdrm. Providing an
// empty header keeps libdrm out of the build instead of pulling a whole
// dependency in for an unused include.
#pragma once
