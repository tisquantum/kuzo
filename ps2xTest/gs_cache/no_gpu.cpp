// These tests cover the software renderer and run with PS2X_GS_GPU=0. This
// stands in for the parts of the runtime it can call but doesn't need.
#include "runtime/gs/gs_gpu.h"
#include "runtime/ps2_settings.h"

#include <cstdint>

uintptr_t g_vuJitArenaBegin = 0u;
uintptr_t g_vuJitArenaEnd = 0u;

ps2x::settings::Values ps2x::settings::get()
{
    return {};
}

#if defined(_WIN32)
std::unique_ptr<GsGpuRaster> CreateVulkanGsRaster()
{
    return nullptr;
}
#endif
