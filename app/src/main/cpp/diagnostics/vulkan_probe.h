#pragma once

#include <string>

namespace vine {

// Brings Vulkan up in this process the way the GPU server has to - instance,
// physical device, logical device with a graphics queue - and returns one line
// per step, with the result and how long it took. Written for the case where
// the server's renderer build never returns: the last line names the call it is
// stuck in. Runs the steps on their own thread, so a call that never returns is
// reported as "did not finish" after `timeout_ms` instead of hanging the caller.
std::string vulkan_probe(int timeout_ms);

}  // namespace vine
