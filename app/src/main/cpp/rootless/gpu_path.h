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
// Tried on Vulkan again on Dec 31 with gfxstream patch 04 in the build, and it
// still boot-loops - but not on our side. The tombstone is a SIGSEGV inside the
// image's own libGLESv2_angle.so, gl::VertexArray::detachBuffer reached from
// GL_DeleteBuffers in surfaceflinger's GrGLBuffer::Make: ANGLE dereferences a
// null vertex array when Skia creates and then deletes a GL buffer. Until that
// library is fixed, the Vulkan path cannot composite, and zero-copy needs it.
// He decided to keep going on this path rather than fall back, so the answer to
// that crash is not to retreat from it: SurfaceFlinger's RenderEngine is told
// to compose in Vulkan (rootless_prep.cpp), which never enters ANGLE, and whose
// buffers are the ones the app can be handed without a copy. The GLES encoder
// stays one constant away for a build that has to boot no matter what.
constexpr bool kStageGlesEncoder = false;
