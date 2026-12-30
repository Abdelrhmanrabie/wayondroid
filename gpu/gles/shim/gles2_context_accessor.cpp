// gl2_client_context_t::setContextAccessor, which this library cannot get from
// gl2_entry.cpp.
//
// gl2_entry.cpp defines it inside #ifndef GET_CONTEXT - the fallback for a build
// whose entry points read the context from a static accessor. gl2.cpp defines
// GET_CONTEXT before including gl2_entry.cpp, because its entry points ask the
// host connection instead, so that block is compiled out and the symbol does
// not exist here at all. HostConnection::gl2Encoder() calls it to register an
// accessor, so it has to exist.
//
// Nothing in this build reads the stored value - the context comes from
// getEGLThreadInfo() - so storing it is all the caller expects.
#include "gl2_client_context.h"

namespace {
gl2_client_context_t::CONTEXT_ACCESSOR_TYPE* gAccessor = nullptr;
}  // namespace

void gl2_client_context_t::setContextAccessor(CONTEXT_ACCESSOR_TYPE* f) { gAccessor = f; }
