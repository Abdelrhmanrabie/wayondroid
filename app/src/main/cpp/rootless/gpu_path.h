#pragma once

// Which guest EGL an accelerated instance gets.
//
// There are two, and they are not interchangeable:
//
//  - ANGLE over gfxstream's Vulkan HAL. The guest's windows become host
//    ColorBuffers, and because the Vulkan renderer keeps those in memory the
//    guest and the host both see, the app can be handed the AHardwareBuffer
//    behind the frame instead of a copy of it. This is the only zero-copy
//    path there is.
//
//  - gfxstream's own GLES encoder (EglOnEgl). The guest's GLES calls are
//    forwarded to the host's GLES, which is the mature path on every driver,
//    but those frames live in a host GL texture and there is nothing to hand
//    out - every frame has to be read back.
//
// We ran on the GLES encoder because the Vulkan path crashed: Android's global
// Vulkan commands did not resolve and SurfaceFlinger went into a boot loop.
// gfxstream patch 04 in this tree is the fix for that, and it has never been
// built or tried since it landed, so the default is back on Vulkan to find out.
// Flip this to true to go back to the GLES encoder without touching anything
// else; the capset follows it.
constexpr bool kStageGlesEncoder = false;
