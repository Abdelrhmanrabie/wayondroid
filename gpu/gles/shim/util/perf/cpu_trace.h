// Mesa's CPU tracing macros are no-ops in this build.
#pragma once
#define PERF_TRACE_SCOPE(name)
#define PERF_TRACE_SCOPE_BEGIN(name)
#define PERF_TRACE_SCOPE_END()
#define CPU_TRACE_SCOPE(name)
#define MESA_TRACE_SCOPE(name)
#define MESA_TRACE_FUNC()
