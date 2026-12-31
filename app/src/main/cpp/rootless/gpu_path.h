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
// Tried to dodge it instead: SurfaceFlinger's RenderEngine on its Vulkan backend
// (debug.renderengine.backend), which never enters ANGLE. This image rejects it
// outright - "Unrecognized RenderEngineType skiavkthreaded; ignoring!" - because
// the Android 13 branch it is built from has no Vulkan backend in RenderEngine at
// all; only gles, threaded, skiagl and skiaglthreaded exist there.
//
// So on this image there are exactly two ways to composite: ANGLE, which crashes
// in gl::VertexArray::detachBuffer, and gfxstream's GLES encoder, which works
// and costs one readback a frame. Zero-copy needs a newer base image (Android 14
// has the Vulkan backend in RenderEngine) or a fixed ANGLE inside this one.
// Until that decision is taken, this is the path that boots.
constexpr bool kStageGlesEncoder = false;
