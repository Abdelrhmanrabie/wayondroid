// gl_client_context_t::setContextAccessor, which this library cannot get from
// gl_entry.cpp.
//
// gl_entry.cpp defines it inside #ifndef GET_CONTEXT - the fallback for a build
// whose entry points read the context from a static accessor. gl.cpp defines
// GET_CONTEXT before including gl_entry.cpp, because its entry points ask the
// host connection instead, so that block is compiled out and the symbol does
// not exist here at all. HostConnection::glEncoder() calls it to register an
// accessor, so it has to exist.
//
// Nothing in this build reads the stored value - the context comes from
// getEGLThreadInfo() - so storing it is all the caller expects.
#include "gl_client_context.h"

namespace {
gl_client_context_t::CONTEXT_ACCESSOR_TYPE* gAccessor = nullptr;
}  // namespace

void gl_client_context_t::setContextAccessor(CONTEXT_ACCESSOR_TYPE* f) { gAccessor = f; }
