#if defined(_WIN32) || defined(PS2X_X11)

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#define VK_USE_PLATFORM_WIN32_KHR
#define VOLK_IMPLEMENTATION
#include "volk.h"
#include <dbghelp.h>
#include <cstdio>
#include <cstdlib>
#pragma comment(lib, "dbghelp.lib")

namespace
{
    // PS2X_CRASH_TRACE=1: on an access violation or similar, print the
    // faulting thread's stack with symbols before the process dies.
    // (Lives here because this file already includes <windows.h>.)
    LONG WINAPI crashTraceFilter(EXCEPTION_POINTERS *info)
    {
        const DWORD code = info->ExceptionRecord->ExceptionCode;
        if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_STACK_OVERFLOW &&
            code != EXCEPTION_ILLEGAL_INSTRUCTION && code != EXCEPTION_INT_DIVIDE_BY_ZERO)
            return EXCEPTION_CONTINUE_SEARCH;
        static LONG once = 0;
        if (InterlockedExchange(&once, 1) != 0)
            return EXCEPTION_CONTINUE_SEARCH;
        HANDLE process = GetCurrentProcess();
        SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME);
        SymInitialize(process, nullptr, TRUE);
        std::fprintf(stderr, "[crash] code %08lx at %p thread %lu, access %p\n", code,
                     info->ExceptionRecord->ExceptionAddress, GetCurrentThreadId(),
                     info->ExceptionRecord->NumberParameters > 1
                         ? reinterpret_cast<void *>(info->ExceptionRecord->ExceptionInformation[1])
                         : nullptr);
        CONTEXT context = *info->ContextRecord;
        STACKFRAME64 frame{};
        frame.AddrPC.Offset = context.Rip;
        frame.AddrPC.Mode = AddrModeFlat;
        frame.AddrFrame.Offset = context.Rbp;
        frame.AddrFrame.Mode = AddrModeFlat;
        frame.AddrStack.Offset = context.Rsp;
        frame.AddrStack.Mode = AddrModeFlat;
        alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 256];
        for (int depth = 0; depth < 40; ++depth)
        {
            if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, GetCurrentThread(), &frame, &context, nullptr,
                             SymFunctionTableAccess64, SymGetModuleBase64, nullptr) ||
                frame.AddrPC.Offset == 0)
                break;
            SYMBOL_INFO *symbol = reinterpret_cast<SYMBOL_INFO *>(buffer);
            symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
            symbol->MaxNameLen = 255;
            DWORD64 displacement = 0;
            IMAGEHLP_LINE64 line{};
            line.SizeOfStruct = sizeof(line);
            DWORD lineDisplacement = 0;
            const bool named = SymFromAddr(process, frame.AddrPC.Offset, &displacement, symbol) != FALSE;
            const bool lined = SymGetLineFromAddr64(process, frame.AddrPC.Offset, &lineDisplacement, &line) != FALSE;
            std::fprintf(stderr, "  #%02d %p %s+0x%llx %s:%lu\n", depth, reinterpret_cast<void *>(frame.AddrPC.Offset),
                         named ? symbol->Name : "?", static_cast<unsigned long long>(displacement),
                         lined ? line.FileName : "", lined ? line.LineNumber : 0ul);
        }
        std::fflush(stderr);
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const bool g_crashTraceInstalled = []()
    {
        const char *value = std::getenv("PS2X_CRASH_TRACE");
        if (value && value[0] == '1')
            SetUnhandledExceptionFilter(crashTraceFilter);
        return true;
    }();
}
#else
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#define VK_USE_PLATFORM_XLIB_KHR
#define VOLK_IMPLEMENTATION
#include "volk.h"
// Xlib's macros take names used below and in the C++ library.
#undef None
#undef Bool
#undef Status
#undef Success
#undef Always
#undef True
#undef False
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <execinfo.h>
#include <initializer_list>
#include <unistd.h>

namespace
{
    // The faulting thread's stack goes into the log. PS2X_CRASH_TRACE=0: off.
    void crashTrace(int number)
    {
        static volatile sig_atomic_t once = 0;
        if (!once)
        {
            once = 1;
            char line[64];
            const int size = std::snprintf(line, sizeof(line), "[crash] signal %d\n", number);
            (void)!write(STDERR_FILENO, line, static_cast<size_t>(size));
            void *frames[48];
            backtrace_symbols_fd(frames, backtrace(frames, 48), STDERR_FILENO);
        }
        raise(number); // the default action, since the handler is gone (SA_RESETHAND)
    }

    const bool g_crashTraceInstalled = []()
    {
        const char *value = std::getenv("PS2X_CRASH_TRACE");
        if (value && value[0] == '0')
            return false;
        void *frame[1];
        backtrace(frame, 1); // loads what it needs now, not in the handler
        struct sigaction action{};
        action.sa_handler = crashTrace;
        action.sa_flags = static_cast<int>(SA_RESETHAND | SA_NODEFER);
        for (const int number : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT})
            sigaction(number, &action, nullptr);
        return true;
    }();
}
#endif

#include "runtime/gs/gs_gpu.h"
#include "runtime/ps2_remix.h"
#include "runtime/ps2_settings.h"
#include "runtime/ps2_screenshot.h"
#include "ps2_profiler.h"
#include "runtime/gs/ps2_gs_common.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <map>
#include <string>
#include <vector>

namespace
{
#include "gs_vk_comp.inc"
#include "gs_vk_present_vert.inc"
#include "gs_vk_present_frag.inc"
#include "gs_vk_rast_vert.inc"
#include "gs_vk_rast_frag.inc"
#include "gs_vk_rast_frag_early.inc"
#include "gs_vk_rast_color.inc"
#include "gs_vk_rast_color_early.inc"
#include "gs_vk_pack.inc"
#include "gs_vk_unpack.inc"
#include "gs_vk_resolve.inc"
#include "gs_vk_occlusion.inc"

constexpr uint32_t kMaxTarget = 1024u;
constexpr uint32_t kMaxTextures = 1024u;
// Command buffers used in turn. A frame goes out in pieces of kSubmitSlots
// primitives, so the GPU draws while the rest is recorded.
constexpr uint32_t kFlights = 8u;
constexpr uint32_t kMaxTargets = 4u;
constexpr uint32_t kUboSlots = 16384u;
constexpr uint32_t kSubmitSlots = 8192u;
constexpr uint32_t kUboStride = 96u;    // PrimVertex[3]
constexpr uint32_t kStateStride = 256u; // the highest offset alignment a GPU may ask for
constexpr uint32_t kBumpPercent = 120u;

struct Range
{
    uint32_t begin = 0;
    uint32_t end = 0;
};

// PS2X_GS_PROBE="x,y;x,y": on present PS2X_GS_PROBE_FRAME (default 600), log
// every primitive that covers those frame pixels. PS2X_GS_TRACE=1 logs CPU
// copies into a target.
struct GsProbe
{
    int x[8]{};
    int y[8]{};
    int count = 0;
    uint32_t frame = 600u;
    bool trace = false;
};

const GsProbe &gsProbe()
{
    static const GsProbe probe = []
    {
        GsProbe out;
        if (const char *value = std::getenv("PS2X_GS_PROBE"))
        {
            const char *at = value;
            while (*at != '\0' && out.count < 8)
            {
                char *end = nullptr;
                const long px = std::strtol(at, &end, 10);
                if (end == at || *end != ',')
                    break;
                at = end + 1;
                const long py = std::strtol(at, &end, 10);
                if (end == at)
                    break;
                out.x[out.count] = static_cast<int>(px);
                out.y[out.count] = static_cast<int>(py);
                ++out.count;
                at = *end == ';' ? end + 1 : end;
            }
        }
        if (const char *value = std::getenv("PS2X_GS_PROBE_FRAME"))
            out.frame = static_cast<uint32_t>(std::strtoul(value, nullptr, 10));
        if (const char *value = std::getenv("PS2X_GS_TRACE"))
            out.trace = value[0] == '1';
        return out;
    }();
    return probe;
}

uint32_t g_probePresent = 0;
uint64_t g_probeDraw0 = 0;
uint32_t g_traceStale = 0;
uint32_t g_traceDownloads = 0;
uint32_t g_traceTexMiss = 0;
uint32_t g_traceTexRevive = 0;
uint32_t g_traceTexLiveTwin = 0;

bool rangesOverlap(Range a, Range b)
{
    return a.begin < b.end && b.begin < a.end;
}

// PS2X_GS_VK_STRICT=1: treat every overlap as real, without the padding
// heuristics below (diagnostic for stale texture / target blocks).
bool vkStrictOverlap()
{
    static const bool strict = []()
    {
        const char *value = std::getenv("PS2X_GS_VK_STRICT");
        return value && value[0] == '1';
    }();
    return strict;
}

bool overlapsTarget(Range tex, Range target)
{
    if (!rangesOverlap(tex, target))
        return false;
    if (tex.begin >= target.begin || vkStrictOverlap())
        return true;
    const uint32_t dip = std::min(tex.end, target.end) - target.begin;
    return dip > 1024u;
}

uint32_t pageHeight(uint32_t psm)
{
    switch (psm)
    {
    case GS_PSM_CT32:
    case GS_PSM_CT24:
    case GS_PSM_Z32:
    case GS_PSM_Z24:
    case GS_PSM_T8H:
    case GS_PSM_T4HL:
    case GS_PSM_T4HH:
        return 32u;
    case GS_PSM_T8:
        return 64u;
    case GS_PSM_T4:
        return 128u;
    default:
        return 64u;
    }
}

uint32_t pageWidth(uint32_t psm)
{
    switch (psm)
    {
    case GS_PSM_T8:
    case GS_PSM_T4:
        return 128u;
    default:
        return 64u;
    }
}

Range targetBlocks(uint32_t pageBase, uint32_t fbw, uint32_t psm, uint32_t height)
{
    const uint32_t rows = std::max(1u, (height + pageHeight(psm) - 1u) / pageHeight(psm));
    const uint32_t pages = std::max(1u, fbw) * rows;
    const uint32_t begin = pageBase << 5u;
    return {begin, begin + pages * 32u};
}

Range textureBlocks(const GSTex0Reg &tex, uint32_t width, uint32_t height)
{
    const uint32_t pw = pageWidth(tex.psm);
    const uint32_t ph = pageHeight(tex.psm);
    const uint32_t pagesX = std::max<uint32_t>(tex.tbw, (width + pw - 1u) / pw);
    const uint32_t pagesY = std::max(1u, (height + ph - 1u) / ph);
    const uint32_t begin = tex.tbp0 & ~31u;
    return {begin, begin + pagesX * pagesY * 32u};
}

bool textureUsesClut(uint32_t psm)
{
    switch (psm)
    {
    case GS_PSM_T8:
    case GS_PSM_T4:
    case GS_PSM_T8H:
    case GS_PSM_T4HL:
    case GS_PSM_T4HH:
        return true;
    default:
        return false;
    }
}

bool colorWriteHitsTexture(uint32_t framePsm, uint32_t texPsm)
{
    if (framePsm == GS_PSM_CT24 &&
        (texPsm == GS_PSM_T8H || texPsm == GS_PSM_T4HL || texPsm == GS_PSM_T4HH))
        return false;
    return true;
}

bool depthUsed(const GSContext &ctx)
{
    const uint32_t ztest = static_cast<uint32_t>((ctx.test >> 17) & 3u);
    return ztest != 1u || !ctx.zbuf.zmask;
}

// Internal resolution (PS2X_GS_SCALE or the options menu, 1..8). Every target's GPU images are
// that many times larger in each direction; local memory, downloads and
// everything the game sees stay at the native size.
uint32_t gsScale()
{
    // What ray tracing hides needs no detail.
    return ps2x::remix::active() ? 1u : static_cast<uint32_t>(ps2x::settings::get().gsScale);
}

}

// Display aspect of the presented frame (PS2X_ASPECT or the options menu). The
// PS2 shows its frame at 4:3 whatever its pixel size; wider values stretch
// it, for games told to render a wider view (see main.cpp for Kri).
namespace
{
    std::atomic<float> g_presentAspectOverride{0.0f};
}

// How the game turns distance into the depth it writes, for ambient occlusion.
namespace
{
    struct SceneView
    {
        float focal[2]{}, centre[2]{}, depth[2]{}, nearest = 0.0f;
    };
    std::mutex g_sceneViewMutex;
    SceneView g_sceneView;
}

// The scene's camera, from a game hook (see main.cpp for Kri): the screen
// matrix with its centre in GS coordinates, and depth = c + d / distance.
void ps2xSetSceneView(float focalX, float focalY, float centreX, float centreY, float c, float d, float nearest)
{
    std::lock_guard<std::mutex> lock(g_sceneViewMutex);
    g_sceneView = {{focalX, focalY}, {centreX, centreY}, {c, d}, nearest};
}

// A game hook can show some frames at a fixed aspect whatever the setting
// (Kri's movies and loading-screen art are 16:9); 0 clears it.
void ps2xSetPresentAspectOverride(double aspect)
{
    g_presentAspectOverride.store(static_cast<float>(aspect), std::memory_order_relaxed);
}

double ps2xDisplayAspect()
{
    const float override = g_presentAspectOverride.load(std::memory_order_relaxed);
    return override > 0.0f ? override : ps2x::settings::get().aspect;
}

namespace
{
// Repeats each of `count`-element pixels scale x scale times.
template <typename T>
std::vector<T> upscaleRows(const T *src, uint32_t width, uint32_t rows, uint32_t scale, uint32_t count = 1u)
{
    std::vector<T> out(static_cast<size_t>(width) * rows * count * scale * scale);
    const size_t outPitch = static_cast<size_t>(width) * scale * count;
    for (uint32_t y = 0; y < rows; ++y)
    {
        T *dst = out.data() + static_cast<size_t>(y) * scale * outPitch;
        const T *row = src + static_cast<size_t>(y) * width * count;
        for (uint32_t x = 0; x < width; ++x)
        {
            for (uint32_t r = 0; r < scale; ++r)
            {
                for (uint32_t c = 0; c < count; ++c)
                    dst[(static_cast<size_t>(x) * scale + r) * count + c] = row[static_cast<size_t>(x) * count + c];
            }
        }
        for (uint32_t r = 1; r < scale; ++r)
            std::copy(dst, dst + outPitch, dst + r * outPitch);
    }
    return out;
}

struct alignas(16) GpuCb
{
    float pos[3][4]{};
    float col[3][4]{};
    float stq[3][4]{};
    float zf[3][4]{};
    uint32_t box[4]{};
    uint32_t targetW, targetH, texW, texH;
    uint32_t wrapU, wrapV, minU, maxU;
    uint32_t minV, maxV, tfx, tcc;
    uint32_t abe, pabe, fge, fba;
    uint32_t asel, bsel, csel, dsel;
    uint32_t fix, ztest, zwrite, ate;
    uint32_t atst, aref, afail, date;
    uint32_t datm, linear, fst, ct24;
    uint32_t fbmsk, fogR, fogG, fogB;
    uint32_t tme, sprite, iip, padMode;
    uint32_t scale = 1u;
    uint32_t bump = 0u; // percent, see gs_vk_bump.glsl
};
// What the batch shares (GsState in the shaders) starts at targetW.
constexpr size_t kStateBytes = 42u * sizeof(uint32_t);
static_assert(offsetof(GpuCb, bump) + sizeof(uint32_t) - offsetof(GpuCb, targetW) == kStateBytes);

// What each corner of a triangle has of its own (gs_vk_rast.vert).
struct PrimVertex
{
    float x, y, s, t;
    float q, z, fog;
    uint32_t rgba;
};
static_assert(sizeof(PrimVertex) * 3u == kUboStride);

struct PresentPC
{
    int32_t offX = 0;
    int32_t offY = 0;
    int32_t srcW = 0;
    int32_t srcH = 0;
    float scale = 1.f;
    int32_t mergeOffsetY = 0;
    float mergeAlpha = 1.f;
    float scaleY = 1.f;
};

struct TexKey
{
    uint32_t tbp = 0;
    uint64_t paletteHash = 0;
    uint32_t wh = 0;
    uint16_t tbw = 0;
    uint8_t psm = 0;
    uint8_t cpsm = 0;
    uint8_t csa = 0;
    uint8_t csm = 0;
    bool operator==(const TexKey &other) const
    {
        return tbp == other.tbp && paletteHash == other.paletteHash && wh == other.wh && tbw == other.tbw &&
               psm == other.psm && cpsm == other.cpsm && csa == other.csa && csm == other.csm;
    }
};

bool failed(VkResult result, const char *what)
{
    if (result == VK_SUCCESS)
        return false;
    std::fprintf(stderr, "gs vulkan: %s failed (%d)\n", what, static_cast<int>(result));
    return true;
}
}

class GsVkRaster final : public GsGpuRaster
{
public:
    ~GsVkRaster() override
    {
        GsGpuUnpublish(this);
        ps2x::remix::stop();
        if (device)
        {
            vkDeviceWaitIdle(device);
            recording = false;
            submitted = false;
            for (FlightState &slot : flights)
            {
                slot.recording = false;
                slot.submitted = false;
            }
            reap();
            destroySwapchain();
            destroyChild();
            for (Target &slot : targets)
                destroyTarget(slot);
            for (Texture &slot : textures)
                destroyTexture(slot);
            for (Image &cached : imagePool)
                destroyImage(cached);
            imagePool.clear();
            destroyImage(white);
            if (sampler)
                vkDestroySampler(device, sampler, nullptr);
            if (presentSampler)
                vkDestroySampler(device, presentSampler, nullptr);
            if (overlayBuf)
                vkDestroyBuffer(device, overlayBuf, nullptr);
            if (overlayMem)
                vkFreeMemory(device, overlayMem, nullptr);
            if (ubo)
                vkDestroyBuffer(device, ubo, nullptr);
            if (uboMemory)
                vkFreeMemory(device, uboMemory, nullptr);
            if (stateBuffer)
                vkDestroyBuffer(device, stateBuffer, nullptr);
            if (stateMemory)
                vkFreeMemory(device, stateMemory, nullptr);
            auto destroyUploads = [this](std::vector<UploadSlot> &slots)
            {
                for (UploadSlot &slot : slots)
                {
                    if (slot.map)
                        vkUnmapMemory(device, slot.memory);
                    if (slot.buffer)
                        vkDestroyBuffer(device, slot.buffer, nullptr);
                    if (slot.memory)
                        vkFreeMemory(device, slot.memory, nullptr);
                }
                slots.clear();
            };
            destroyUploads(uploadFree);
            destroyUploads(uploadHeld);
            auto destroyStaging = [this](std::vector<StagedBuf> &slots)
            {
                for (StagedBuf &slot : slots)
                {
                    if (slot.buffer)
                        vkDestroyBuffer(device, slot.buffer, nullptr);
                    if (slot.memory)
                        vkFreeMemory(device, slot.memory, nullptr);
                }
                slots.clear();
            };
            destroyStaging(stageFree);
            destroyStaging(stageHeld);
            if (uploadMap)
                vkUnmapMemory(device, uploadMem);
            if (uploadBuf)
                vkDestroyBuffer(device, uploadBuf, nullptr);
            if (uploadMem)
                vkFreeMemory(device, uploadMem, nullptr);
            if (computePipeline)
                vkDestroyPipeline(device, computePipeline, nullptr);
            if (presentPipeline)
                vkDestroyPipeline(device, presentPipeline, nullptr);
            if (rasterPipeline)
                vkDestroyPipeline(device, rasterPipeline, nullptr);
            if (rasterPipelineEarly)
                vkDestroyPipeline(device, rasterPipelineEarly, nullptr);
            if (rasterColorPipeline)
                vkDestroyPipeline(device, rasterColorPipeline, nullptr);
            if (rasterColorPipelineEarly)
                vkDestroyPipeline(device, rasterColorPipelineEarly, nullptr);
            if (packPipeline)
                vkDestroyPipeline(device, packPipeline, nullptr);
            if (unpackPipeline)
                vkDestroyPipeline(device, unpackPipeline, nullptr);
            if (occlusionPipeline)
                vkDestroyPipeline(device, occlusionPipeline, nullptr);
            if (occlusionLayout)
                vkDestroyPipelineLayout(device, occlusionLayout, nullptr);
            if (occlusionSetLayout)
                vkDestroyDescriptorSetLayout(device, occlusionSetLayout, nullptr);
            destroyImage(occlusionImage);
            if (resolvePipeline)
                vkDestroyPipeline(device, resolvePipeline, nullptr);
            if (resolveLayout)
                vkDestroyPipelineLayout(device, resolveLayout, nullptr);
            if (resolveSetLayout)
                vkDestroyDescriptorSetLayout(device, resolveSetLayout, nullptr);
            if (packLayout)
                vkDestroyPipelineLayout(device, packLayout, nullptr);
            if (unpackLayout)
                vkDestroyPipelineLayout(device, unpackLayout, nullptr);
            if (packSetLayout)
                vkDestroyDescriptorSetLayout(device, packSetLayout, nullptr);
            if (unpackSetLayout)
                vkDestroyDescriptorSetLayout(device, unpackSetLayout, nullptr);
            if (rasterFb)
                vkDestroyFramebuffer(device, rasterFb, nullptr);
            if (rasterPass)
                vkDestroyRenderPass(device, rasterPass, nullptr);
            if (rasterLayout)
                vkDestroyPipelineLayout(device, rasterLayout, nullptr);
            if (rasterSetLayout)
                vkDestroyDescriptorSetLayout(device, rasterSetLayout, nullptr);
            destroyImage(rasterDummy);
            if (computeLayout)
                vkDestroyPipelineLayout(device, computeLayout, nullptr);
            if (presentLayout)
                vkDestroyPipelineLayout(device, presentLayout, nullptr);
            if (computeSetLayout)
                vkDestroyDescriptorSetLayout(device, computeSetLayout, nullptr);
            if (presentSetLayout)
                vkDestroyDescriptorSetLayout(device, presentSetLayout, nullptr);
            if (renderPass)
                vkDestroyRenderPass(device, renderPass, nullptr);
            saveFlight();
            for (FlightState &slot : flights)
            {
                if (slot.fence)
                    vkDestroyFence(device, slot.fence, nullptr);
                if (slot.acquire)
                    vkDestroySemaphore(device, slot.acquire, nullptr);
                slot.fence = VK_NULL_HANDLE;
                slot.acquire = VK_NULL_HANDLE;
                if (slot.uploadBuf && slot.uploadBuf != uploadBuf)
                {
                    if (slot.uploadMap)
                        vkUnmapMemory(device, slot.uploadMem);
                    vkDestroyBuffer(device, slot.uploadBuf, nullptr);
                    if (slot.uploadMem)
                        vkFreeMemory(device, slot.uploadMem, nullptr);
                }
                slot.uploadBuf = VK_NULL_HANDLE;
            }
            fence = VK_NULL_HANDLE;
            for (VkSemaphore sem : presentDone)
                vkDestroySemaphore(device, sem, nullptr);
            presentDone.clear();
            if (pool)
                vkDestroyCommandPool(device, pool, nullptr);
            vkDestroyDevice(device, nullptr);
        }
        if (surface)
            vkDestroySurfaceKHR(instance, surface, nullptr);
        if (instance)
            vkDestroyInstance(instance, nullptr);
    }

    bool init()
    {
        if (failed(volkInitialize(), "volk"))
            return false;
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "PS2Recomp";
        app.apiVersion = VK_API_VERSION_1_2;
        const char *instanceExt[3] = {VK_KHR_SURFACE_EXTENSION_NAME, kSurfaceExtension};
        uint32_t instanceExtCount = 2;
#if defined(_WIN32)
        // Needed by VK_EXT_full_screen_exclusive below.
        uint32_t offeredCount = 0;
        vkEnumerateInstanceExtensionProperties(nullptr, &offeredCount, nullptr);
        std::vector<VkExtensionProperties> offered(offeredCount);
        vkEnumerateInstanceExtensionProperties(nullptr, &offeredCount, offered.data());
        for (const VkExtensionProperties &ext : offered)
        {
            if (std::strcmp(ext.extensionName, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) == 0)
                instanceExt[instanceExtCount++] = VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME;
        }
#endif
        VkInstanceCreateInfo instanceInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        instanceInfo.pApplicationInfo = &app;
        instanceInfo.enabledExtensionCount = instanceExtCount;
        instanceInfo.ppEnabledExtensionNames = instanceExt;
        if (failed(vkCreateInstance(&instanceInfo, nullptr, &instance), "instance"))
            return false;
        volkLoadInstance(instance);

        uint32_t deviceCount = 0;
        vkEnumeratePhysicalDevices(instance, &deviceCount, nullptr);
        if (deviceCount == 0u)
            return false;
        std::vector<VkPhysicalDevice> devices(deviceCount);
        vkEnumeratePhysicalDevices(instance, &deviceCount, devices.data());
        physical = devices[0];
        for (VkPhysicalDevice candidate : devices)
        {
            VkPhysicalDeviceProperties props{};
            vkGetPhysicalDeviceProperties(candidate, &props);
            if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
            {
                physical = candidate;
                break;
            }
        }

        uint32_t familyCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &familyCount, nullptr);
        std::vector<VkQueueFamilyProperties> families(familyCount);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &familyCount, families.data());
        queueFamily = UINT32_MAX;
        for (uint32_t i = 0; i < familyCount; ++i)
        {
            if (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)
            {
                queueFamily = i;
                break;
            }
        }
        if (queueFamily == UINT32_MAX)
            return false;

        uint32_t extCount = 0;
        vkEnumerateDeviceExtensionProperties(physical, nullptr, &extCount, nullptr);
        std::vector<VkExtensionProperties> extensions(extCount);
        if (extCount)
            vkEnumerateDeviceExtensionProperties(physical, nullptr, &extCount, extensions.data());
        bool hasSwapchain = false;
        bool hasPush = false;
        bool hasInterlockExt = false;
        bool hasDynExt = false;
        for (const VkExtensionProperties &ext : extensions)
        {
            if (std::strcmp(ext.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0)
                hasSwapchain = true;
            if (std::strcmp(ext.extensionName, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME) == 0)
                hasPush = true;
            if (std::strcmp(ext.extensionName, VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME) == 0)
                hasInterlockExt = true;
            if (std::strcmp(ext.extensionName, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME) == 0)
                hasDynExt = true;
#if defined(_WIN32)
            if (instanceExtCount == 3u && std::strcmp(ext.extensionName, VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME) == 0)
                hasFullScreenExt = true;
#endif
        }
        if (!hasSwapchain || !hasPush || !hasInterlockExt || !hasDynExt)
        {
            std::fprintf(stderr, "gs vulkan: missing swapchain, push descriptors, interlock, or dynamic depth\n");
            return false;
        }
        VkPhysicalDevicePushDescriptorPropertiesKHR pushProps{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR};
        VkPhysicalDeviceProperties2 props2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        props2.pNext = &pushProps;
        vkGetPhysicalDeviceProperties2(physical, &props2);
        if (pushProps.maxPushDescriptors < 3u)
        {
            std::fprintf(stderr, "gs vulkan: push descriptors max %u\n", pushProps.maxPushDescriptors);
            return false;
        }

        VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT interlockFeat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT};
        VkPhysicalDeviceExtendedDynamicStateFeaturesEXT dynFeat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
        dynFeat.pNext = &interlockFeat;
        VkPhysicalDeviceFeatures2 feat2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        feat2.pNext = &dynFeat;
        vkGetPhysicalDeviceFeatures2(physical, &feat2);
        if (!feat2.features.fragmentStoresAndAtomics || !interlockFeat.fragmentShaderPixelInterlock || !dynFeat.extendedDynamicState)
        {
            std::fprintf(stderr, "gs vulkan: fragment stores, pixel interlock, or dynamic depth are unavailable\n");
            return false;
        }
        VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT interlockOn{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT};
        interlockOn.fragmentShaderPixelInterlock = VK_TRUE;
        VkPhysicalDeviceExtendedDynamicStateFeaturesEXT dynOn{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
        dynOn.pNext = &interlockOn;
        dynOn.extendedDynamicState = VK_TRUE;
        VkPhysicalDeviceFeatures2 enabled{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        enabled.pNext = &dynOn;
        enabled.features.fragmentStoresAndAtomics = VK_TRUE;
        const char *deviceExt[5] = {
            VK_KHR_SWAPCHAIN_EXTENSION_NAME,
            VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
            VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME,
            VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME,
        };
        uint32_t deviceExtCount = 4;
#if defined(_WIN32)
        if (hasFullScreenExt)
            deviceExt[deviceExtCount++] = VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME;
#endif
        float priority = 1.f;
        VkDeviceQueueCreateInfo queueInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        queueInfo.queueFamilyIndex = queueFamily;
        queueInfo.queueCount = 1;
        queueInfo.pQueuePriorities = &priority;
        VkDeviceCreateInfo deviceInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        deviceInfo.pNext = &enabled;
        deviceInfo.queueCreateInfoCount = 1;
        deviceInfo.pQueueCreateInfos = &queueInfo;
        deviceInfo.enabledExtensionCount = deviceExtCount;
        deviceInfo.ppEnabledExtensionNames = deviceExt;
        if (failed(vkCreateDevice(physical, &deviceInfo, nullptr, &device), "device"))
            return false;
        volkLoadDevice(device);
        vkGetDeviceQueue(device, queueFamily, 0, &queue);

        VkFormatProperties formatProps{};
        vkGetPhysicalDeviceFormatProperties(physical, VK_FORMAT_R32G32_UINT, &formatProps);
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                           VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        if ((formatProps.optimalTilingFeatures & need) != need)
        {
            std::fprintf(stderr, "gs vulkan: rg32ui storage images are unavailable\n");
            return false;
        }
        VkFormatProperties colorProps{};
        vkGetPhysicalDeviceFormatProperties(physical, VK_FORMAT_R8G8B8A8_UNORM, &colorProps);
        const VkFormatFeatureFlags colorNeed = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                                VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                                                VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        VkFormatProperties depthProps{};
        vkGetPhysicalDeviceFormatProperties(physical, VK_FORMAT_D16_UNORM, &depthProps);
        const VkFormatFeatureFlags depthNeed = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        if ((colorProps.optimalTilingFeatures & colorNeed) != colorNeed || (depthProps.optimalTilingFeatures & depthNeed) != depthNeed)
        {
            std::fprintf(stderr, "gs vulkan: color attachment or sampled depth is unavailable\n");
            return false;
        }

        // PS2X_GS_REFRESH_CPU=1 keeps enlarging refreshed rows on the CPU (to compare).
        const char *refreshCpu = std::getenv("PS2X_GS_REFRESH_CPU");
        const VkFormatFeatureFlags blitNeed = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
        gpuUpscale = !(refreshCpu && refreshCpu[0] == '1') &&
                     (formatProps.optimalTilingFeatures & colorProps.optimalTilingFeatures & depthProps.optimalTilingFeatures & blitNeed) == blitNeed;
        if (!gpuUpscale)
            std::fprintf(stderr, "gs vulkan: refreshed rows are enlarged on the CPU\n");

        VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        poolInfo.queueFamilyIndex = queueFamily;
        if (failed(vkCreateCommandPool(device, &poolInfo, nullptr, &pool), "command pool"))
            return false;
        VkCommandBufferAllocateInfo cmdInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cmdInfo.commandPool = pool;
        cmdInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cmdInfo.commandBufferCount = kFlights;
        VkCommandBuffer allocated[kFlights] = {};
        if (failed(vkAllocateCommandBuffers(device, &cmdInfo, allocated), "command buffer"))
            return false;
        VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        VkSemaphoreCreateInfo semInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        for (uint32_t slot = 0; slot < kFlights; ++slot)
        {
            flights[slot].cmd = allocated[slot];
            if (failed(vkCreateFence(device, &fenceInfo, nullptr, &flights[slot].fence), "fence") ||
                failed(vkCreateSemaphore(device, &semInfo, nullptr, &flights[slot].acquire), "semaphore"))
                return false;
        }
        loadFlight(0);

        if (!createLayouts() || !createPipelines())
            return false;

        VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        samplerInfo.magFilter = VK_FILTER_NEAREST;
        samplerInfo.minFilter = VK_FILTER_NEAREST;
        samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        VkSamplerCreateInfo linearInfo = samplerInfo;
        linearInfo.magFilter = VK_FILTER_LINEAR;
        linearInfo.minFilter = VK_FILTER_LINEAR;
        if (failed(vkCreateSampler(device, &linearInfo, nullptr, &presentSampler), "present sampler"))
            presentSampler = VK_NULL_HANDLE;
        if (failed(vkCreateSampler(device, &samplerInfo, nullptr, &sampler), "sampler"))
            return false;

        const VkDeviceSize uboBytes = static_cast<VkDeviceSize>(kUboStride) * kUboSlots * kFlights;
        if (!createBuffer(uboBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, ubo, uboMemory))
            return false;
        if (failed(vkMapMemory(device, uboMemory, 0, uboBytes, 0, &uboMapped), "map ubo"))
            return false;
        // A batch keeps its state at the index of its first triangle.
        const VkDeviceSize stateBytes = static_cast<VkDeviceSize>(kStateStride) * kUboSlots * kFlights;
        if (!createBuffer(stateBytes, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, stateBuffer, stateMemory))
            return false;
        if (failed(vkMapMemory(device, stateMemory, 0, stateBytes, 0, &stateMapped), "map state"))
            return false;

        const uint32_t whitePixel = 0xFFFFFFFFu;
        if (!createImage(1, 1, VK_FORMAT_R8G8B8A8_UINT,
                         VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, white))
            return false;
        if (!uploadImage(white, 1, 1, &whitePixel, 4u, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL))
            return false;
        white.view = makeView(white.image, VK_FORMAT_R8G8B8A8_UINT, VK_IMAGE_ASPECT_COLOR_BIT);
        if (!white.view)
            return false;

        std::fprintf(stderr, "gs vulkan: hardware raster enabled\n");
        GsGpuPublish(this);
        return true;
    }

    bool Sync(const Ops &ops) override
    {
        std::lock_guard<std::mutex> lock(mu);
        bool wrote = false;
        for (Target &slot : targets)
        {
            if (slot.live && slot.dirty)
                wrote = true;
            download(slot, ops);
        }
        if ((++syncs % 120u) == 0u)
            std::fprintf(stderr, "gs vulkan draws=%llu fast=%llu slow=%llu pack=%llu unpack=%llu reject=%llu\n",
                         static_cast<unsigned long long>(draws),
                         static_cast<unsigned long long>(fastDraws),
                         static_cast<unsigned long long>(slowDraws),
                         static_cast<unsigned long long>(packs),
                         static_cast<unsigned long long>(unpacks),
                         static_cast<unsigned long long>(rejects));
        return wrote;
    }

    void InvalidateAll() override
    {
        std::lock_guard<std::mutex> lock(mu);
        for (Target &slot : targets)
            slot.live = false;
        for (Texture &slot : textures)
        {
            slot.stale = slot.live || slot.stale;
            slot.live = false;
        }
        texHashDirty = true;
    }

    void InvalidateTargets(uint32_t beginBlock, uint32_t endBlock) override
    {
        std::lock_guard<std::mutex> lock(mu);
        if (beginBlock >= endBlock)
            return;
        const Range hit{beginBlock, endBlock};
        for (Target &slot : targets)
        {
            // A depth-only write must not throw away the color image. Downloading
            // the whole frame here was most of the GS thread.
            if (!slot.image.image || !overlapsTarget(hit, slot.color))
                continue;
            const uint32_t span = std::max(1u, slot.color.end - slot.color.begin);
            const uint32_t b0 = std::max(hit.begin, slot.color.begin) - slot.color.begin;
            const uint32_t b1 = std::min(hit.end, slot.color.end) - slot.color.begin;
            // A transfer's block range is padded. A sliver at the base of the
            // frame is that padding; reading the image back here flushes every
            // batched draw. The GPU image stays. A large overlap is a real
            // upload and is copied back before the next draw.
            if (!vkStrictOverlap() && b1 - b0 < 256u)
                continue;
            int y0 = static_cast<int>(static_cast<uint64_t>(b0) * slot.height / span);
            int y1 = static_cast<int>((static_cast<uint64_t>(b1) * slot.height + span - 1u) / span);
            y0 = std::clamp(y0, 0, static_cast<int>(slot.height) - 1);
            y1 = std::clamp(y1, y0 + 1, static_cast<int>(slot.height));
            if (!slot.cpuStale)
            {
                slot.staleY0 = y0;
                slot.staleY1 = y1;
                slot.cpuStale = true;
            }
            else
            {
                slot.staleY0 = std::min(slot.staleY0, y0);
                slot.staleY1 = std::max(slot.staleY1, y1);
            }
        }
    }

    void InvalidateTextures(uint32_t beginBlock, uint32_t endBlock) override
    {
        std::lock_guard<std::mutex> lock(mu);
        if (beginBlock >= endBlock)
            return;
        const Range hit{beginBlock, endBlock};
        for (Texture &slot : textures)
        {
            if (slot.live && rangesOverlap(hit, slot.blocks))
            {
                slot.live = false;
                slot.stale = true;
                texHashDirty = true;
            }
        }
    }

    void InvalidateRange(uint32_t beginBlock, uint32_t endBlock, const Ops &ops) override
    {
        // Kri time-shares VRAM: textures are uploaded into blocks a scene
        // buffer (colour or Z) used earlier in the frame. On the GS the draws
        // land first and the upload replaces them. A GPU target written back
        // later would put the old pixels over the texture (the speckled
        // pillars and flashing floors), so write it back before the upload.
        // Opt-in with PS2X_GS_VK_ORDERED=1: it costs a GPU readback per
        // overlapping upload and did not remove the tavern speckles alone.
        static const bool s_ordered = []()
        {
            const char *value = std::getenv("PS2X_GS_VK_ORDERED");
            return value && value[0] == '1';
        }();
        if (s_ordered && beginBlock < endBlock)
        {
            std::lock_guard<std::mutex> lock(mu);
            const Range hit{beginBlock, endBlock};
            for (Target &slot : targets)
            {
                if (!slot.live || !slot.dirty || !slot.image.image)
                    continue;
                const bool usesZ = slot.zpsm == GS_PSM_Z32 || slot.zpsm == GS_PSM_Z24 ||
                                   slot.zpsm == GS_PSM_Z16 || slot.zpsm == GS_PSM_Z16S;
                const bool colorHit = rangesOverlap(hit, slot.color);
                const bool depthHit = usesZ && rangesOverlap(hit, slot.depth);
                if (!colorHit && !depthHit)
                    continue;
                flushBatch();
                download(slot, ops);
                // The GPU copy of those rows is now older than local memory;
                // reload them before the next draw into this target.
                const auto markRows = [&](Range owned)
                {
                    const uint32_t span = std::max(1u, owned.end - owned.begin);
                    const uint32_t b0 = std::max(hit.begin, owned.begin) - owned.begin;
                    const uint32_t b1 = std::min(hit.end, owned.end) - owned.begin;
                    int y0 = static_cast<int>(static_cast<uint64_t>(b0) * slot.height / span);
                    int y1 = static_cast<int>((static_cast<uint64_t>(b1) * slot.height + span - 1u) / span);
                    y0 = std::clamp(y0, 0, static_cast<int>(slot.height) - 1);
                    y1 = std::clamp(y1, y0 + 1, static_cast<int>(slot.height));
                    slot.staleY0 = slot.cpuStale ? std::min(slot.staleY0, y0) : y0;
                    slot.staleY1 = slot.cpuStale ? std::max(slot.staleY1, y1) : y1;
                    slot.cpuStale = true;
                };
                if (colorHit)
                    markRows(slot.color);
                if (depthHit)
                    markRows(slot.depth);
            }
        }
        InvalidateTargets(beginBlock, endBlock);
        InvalidateTextures(beginBlock, endBlock);
    }

    void LatchPresent(uint32_t fbp) override
    {
        // Frame pipelining: the GS has reached the frame end the EE used to
        // wait for. Copy what the window would have shown then (the same
        // target choice as PresentFrame) so later draws, which the EE now
        // runs ahead into, never reach the screen half done.
        std::lock_guard<std::mutex> lock(mu);
        latchedFbp = fbp;
        ++latchCount;
        // The flip names the buffer just drawn. finishedFbp only follows once
        // the next frame draws, so here it is still the frame before.
        const uint32_t want = fbp;
        Target *source = nullptr;
        Target *newest = nullptr;
        for (Target &slot : targets)
        {
            if (!slot.image.image)
                continue;
            if (!newest || slot.stamp >= newest->stamp)
                newest = &slot;
            if (slot.fbp == want && (!source || slot.stamp >= source->stamp))
                source = &slot;
        }
        if (!source)
            source = newest;
        if (!source || !source->colorImage.view)
            return;
        // Kri writes DISPFB1 three times a frame; only the first follows draws
        // into this buffer.
        if (presentSnapValid && presentSnap.fbp == source->fbp && snapStamp == source->stamp && !source->storageAhead)
            return;
        snapStamp = source->stamp;
        ++latchSerial;
        if (source->storageAhead && !unpackColor(*source))
            return;
        source->storageAhead = false;
        endRaster();
        if (!recording && !beginRecording())
            return;
        Image &snap = presentSnap.colorImage;
        const uint32_t w = source->colorImage.width;
        const uint32_t h = source->colorImage.height;
        if (snap.image && (snap.width != w || snap.height != h))
        {
            Grave grave{};
            grave.coverage = snap;
            grave.owner = flight;
            graves.push_back(grave);
            snap = {};
        }
        if (!snap.image)
        {
            if (!createImage(w, h, VK_FORMAT_R8G8B8A8_UNORM,
                             VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
                             snap))
                return;
            snap.view = makeView(snap.image, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT);
        }
        VkImageMemoryBarrier before[2]{};
        for (VkImageMemoryBarrier &barrier : before)
        {
            barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        }
        before[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        before[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        before[0].oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        before[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        before[0].image = source->colorImage.image;
        before[1].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        before[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        before[1].oldLayout = snap.layout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_UNDEFINED
                                                                       : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        before[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        before[1].image = snap.image;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, before);
        VkImageCopy region{};
        region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.extent = {w, h, 1};
        vkCmdCopyImage(cmd, source->colorImage.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, snap.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        VkImageMemoryBarrier after[2] = {before[0], before[1]};
        after[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        after[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        after[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        after[0].newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        after[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        after[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
        after[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        after[1].newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 2, after);
        snap.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        addOcclusion(*source, snap);
        presentSnap.fbp = source->fbp;
        presentSnap.width = source->width;
        presentSnap.height = source->height;
        presentSnap.scale = source->scale;
        presentSnap.storageAhead = false;
        presentSnapValid = true;
    }

    void NoteClut(uint64_t hash) override
    {
        std::lock_guard<std::mutex> lock(mu);
        paletteHash = hash;
    }

    uint32_t DrawTriangles(const GSDrawState &state, const GSVertex *vertices, uint32_t count, const Ops &ops) override
    {
        GSPrimitiveBatch batch;
        batch.state = state;
        batch.vertexCount = 3u;
        const GSContext &ctx = state.context;
        run.ready = false;
        // A texture inside its own small render target must see each triangle
        // drawn before it, and probes and serial mode look at single draws.
        static const bool s_each = []()
        {
            const char *list = std::getenv("PS2X_GS_VK_TRILIST"); // =0: one by one
            const char *serial = std::getenv("PS2X_GS_VK_SERIAL");
            return (list && list[0] == '0') || (serial && serial[0] == '1');
        }();
        const bool reuse = !s_each && gsProbe().count == 0 && (ctx.frame.fbw >= 8u || !state.prim.tme);
        uint32_t i = 0u;
        std::unique_lock<std::mutex> lock(mu, std::defer_lock);
        for (; i + 2u < count; i += 3u)
        {
            const GSVertex *const v = vertices + i;
            if (reuse && run.ready)
            {
                if (!lock.owns_lock())
                    lock.lock();
                if (!drawRunTriangle(state, v))
                    break;
                continue;
            }
            // Resolves the target, texture and constants for the rest.
            batch.vertices[0] = v[0];
            batch.vertices[1] = v[1];
            batch.vertices[2] = v[2];
            if (lock.owns_lock())
                lock.unlock();
            if (!drawOne(batch, ops))
                break;
        }
        if (i != 0u && ps2x::remix::active())
        {
            if (!lock.owns_lock())
                lock.lock();
            traceDraw(state, vertices, i, ops);
        }
        return i;
    }

    bool Draw(const GSPrimitiveBatch &batch, const Ops &ops) override
    {
        if (!drawOne(batch, ops))
            return false;
        if (ps2x::remix::active())
        {
            std::lock_guard<std::mutex> lock(mu);
            traceDraw(batch.state, batch.vertices.data(), batch.state.prim.type == GS_PRIM_SPRITE ? 2u : 3u, ops);
        }
        return true;
    }

    // Hands what was just drawn to ray tracing too, with the texture submit()
    // found for it.
    void traceDraw(const GSDrawState &state, const GSVertex *vertices, uint32_t count, const Ops &ops)
    {
        const bool fromTarget = lastTexture && lastTexture->copiedFrom != nullptr;
        if (lastTexture && !fromTarget && !lastTexture->traced && ops.expandTexture)
        {
            auto pixels = std::make_shared<ps2x::remix::Pixels>();
            pixels->width = std::max<uint32_t>(state.textureWidth, 1u);
            pixels->height = std::max<uint32_t>(state.textureHeight, 1u);
            pixels->rgba.resize(static_cast<size_t>(pixels->width) * pixels->height);
            ops.expandTexture(ops.user, state, pixels->rgba.data(), pixels->width, pixels->height);
            lastTexture->traced = std::move(pixels);
        }
        ps2x::remix::draw(state, vertices, count, lastTexture && !fromTarget ? lastTexture->traced : nullptr, fromTarget);
    }

    bool drawOne(const GSPrimitiveBatch &batch, const Ops &ops)
    {
        std::lock_guard<std::mutex> lock(mu);
        const GSContext &drawCtx = batch.state.context;
        if (drawCtx.frame.fbw == 8u && drawCtx.scissor.x1 >= 400u && drawCtx.scissor.y1 >= 400u &&
            drawCtx.frame.fbp != sceneFbp)
        {
            finishedFbp = sceneFbp;
            sceneFbp = drawCtx.frame.fbp;
            sceneTurned = true;
            ++gameFrames;
            ps2xperf::frame(draws);
            // PS2X_GS_FRAME_TIMES=1: wall time and draws of each block of 50
            // game frames, to compare runs of one scripted walk.
            static const bool frameTimes = std::getenv("PS2X_GS_FRAME_TIMES") != nullptr;
            if (frameTimes && gameFrames % 50u == 0u)
            {
                static auto blockStart = std::chrono::steady_clock::now();
                static uint64_t blockDraws = 0u;
                const auto now = std::chrono::steady_clock::now();
                std::fprintf(stderr, "[block] %llu ms %.1f draws %llu\n", static_cast<unsigned long long>(gameFrames / 50u),
                             std::chrono::duration<double, std::milli>(now - blockStart).count(),
                             static_cast<unsigned long long>(draws - blockDraws));
                blockStart = now;
                blockDraws = draws;
            }
        }
        if (!submit(batch, ops))
        {
            ++rejects;
            return false;
        }
        // PS2X_GS_VK_SERIAL=1 runs every draw to completion before the next
        // (diagnostic for races between batches).
        static const bool s_serial = []()
        {
            const char *value = std::getenv("PS2X_GS_VK_SERIAL");
            return value && value[0] == '1';
        }();
        if (s_serial)
        {
            flushBatch();
            waitSubmitted();
        }
        return true;
    }

    bool Clear(const GSContext &context, uint32_t rgba, const Ops &ops) override
    {
        std::lock_guard<std::mutex> lock(mu);
        if (context.frame.fbw == 0u)
            return false;
        if (context.frame.psm != GS_PSM_CT32 && context.frame.psm != GS_PSM_CT24)
            return false;
        GSPrimitiveBatch batch{};
        batch.vertexCount = 2;
        batch.state.context = context;
        // Depth is cleared with the color. The raster shader tests against the
        // Z kept beside each pixel, so a color-only clear left last frame's
        // depth under every pixel that an alpha-failed texel painted.
        batch.state.context.test = 1ull << 17;
        batch.state.context.zbuf.zmask = false;
        batch.state.prim.type = GS_PRIM_SPRITE;
        const int ofx = context.xyoffset.ofx >> 4;
        const int ofy = context.xyoffset.ofy >> 4;
        batch.vertices[0].x = static_cast<float>(context.scissor.x0 + ofx);
        batch.vertices[0].y = static_cast<float>(context.scissor.y0 + ofy);
        batch.vertices[1].x = static_cast<float>(context.scissor.x1 + 1 + ofx);
        batch.vertices[1].y = static_cast<float>(context.scissor.y1 + 1 + ofy);
        batch.vertices[1].r = static_cast<uint8_t>(rgba);
        batch.vertices[1].g = static_cast<uint8_t>(rgba >> 8);
        batch.vertices[1].b = static_cast<uint8_t>(rgba >> 16);
        batch.vertices[1].a = static_cast<uint8_t>(rgba >> 24);
        if (!submit(batch, ops))
            return false;
        // The color clear leaves RGB 0, and the shader used to ignore leftover
        // depth on those pixels. The hardware test needs the attachment at 0.
        if (Target *target = findTarget(context, ops, false))
            clearDepthAttachment(*target, context.scissor.x0, context.scissor.y0, context.scissor.x1, context.scissor.y1);
        return true;
    }

    void SetPresentMerge(const PresentMerge &merge) override
    {
        std::lock_guard<std::mutex> lock(mu);
        presentMerge = merge;
    }

    // The performance counter (F3), drawn into the present pass as small
    // clears: no pipeline or texture of its own.
    void drawPerf()
    {
        const int level = ps2x::settings::get().showPerf;
        if (level <= 0)
            return;
        const ps2xperf::Snapshot perf = ps2xperf::get();
        struct Line
        {
            char text[24];
            bool hot = false;
        };
        std::vector<Line> lines(1);
        std::snprintf(lines[0].text, sizeof(lines[0].text), "%3.0f FPS %5.1f MS", perf.fps, perf.ms);
        if (level >= 2)
        {
            const char *names[ps2xperf::kStages] = {"GAME", "VIF", "VU1", "GS", "DRAW"};
            const int slowest = static_cast<int>(std::max_element(perf.stageMs, perf.stageMs + ps2xperf::kStages) - perf.stageMs);
            Line line;
            std::snprintf(line.text, sizeof(line.text), "WORST   %5.1f MS", perf.worstMs);
            lines.push_back(line);
            for (int i = 0; i < ps2xperf::kStages; ++i)
            {
                std::snprintf(line.text, sizeof(line.text), "%-7s %5.1f", names[i], perf.stageMs[i]);
                line.hot = i == slowest;
                lines.push_back(line);
            }
            std::snprintf(line.text, sizeof(line.text), "%-7s %5.1f", "GPU", perf.gpuMs);
            line.hot = perf.gpuMs > perf.stageMs[slowest];
            lines.push_back(line);
        }
        // 5x7 glyphs, one byte per row, bit 4 leftmost.
        static const struct
        {
            char c;
            uint8_t rows[7];
        } font[] = {
            {'0', {14, 17, 19, 21, 25, 17, 14}}, {'1', {4, 12, 4, 4, 4, 4, 14}}, {'2', {14, 17, 1, 2, 4, 8, 31}},
            {'3', {31, 2, 4, 2, 1, 17, 14}}, {'4', {2, 6, 10, 18, 31, 2, 2}}, {'5', {31, 16, 30, 1, 1, 17, 14}},
            {'6', {6, 8, 16, 30, 17, 17, 14}}, {'7', {31, 1, 2, 4, 8, 8, 8}}, {'8', {14, 17, 17, 14, 17, 17, 14}},
            {'9', {14, 17, 17, 15, 1, 2, 12}}, {'.', {0, 0, 0, 0, 0, 12, 12}}, {'A', {14, 17, 17, 31, 17, 17, 17}},
            {'D', {28, 18, 17, 17, 17, 18, 28}}, {'E', {31, 16, 16, 30, 16, 16, 31}}, {'F', {31, 16, 16, 30, 16, 16, 16}},
            {'G', {14, 17, 16, 23, 17, 17, 15}}, {'I', {14, 4, 4, 4, 4, 4, 14}}, {'M', {17, 27, 21, 21, 17, 17, 17}},
            {'O', {14, 17, 17, 17, 17, 17, 14}}, {'P', {30, 17, 17, 30, 16, 16, 16}}, {'R', {30, 17, 17, 30, 20, 18, 17}},
            {'S', {15, 16, 16, 14, 1, 1, 30}}, {'T', {31, 4, 4, 4, 4, 4, 4}}, {'U', {17, 17, 17, 17, 17, 17, 14}},
            {'V', {17, 17, 17, 17, 17, 10, 4}}, {'W', {17, 17, 17, 21, 21, 21, 10}}};
        const uint32_t px = std::max(1u, swapExtent.height / 360u);
        const uint32_t left = 4u * px;
        const uint32_t top = 4u * px;
        const auto fill = [&](const std::vector<VkClearRect> &rects, float r, float g, float b)
        {
            if (rects.empty())
                return;
            VkClearAttachment color{};
            color.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            color.clearValue.color = {{r, g, b, 1.f}};
            vkCmdClearAttachments(cmd, 1, &color, static_cast<uint32_t>(rects.size()), rects.data());
        };
        const auto add = [&](std::vector<VkClearRect> &rects, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
        {
            if (x >= swapExtent.width || y >= swapExtent.height)
                return;
            VkClearRect rect{};
            rect.rect.offset = {static_cast<int32_t>(x), static_cast<int32_t>(y)};
            rect.rect.extent = {std::min(w, swapExtent.width - x), std::min(h, swapExtent.height - y)};
            rect.layerCount = 1;
            rects.push_back(rect);
        };
        size_t widest = 0;
        for (const Line &line : lines)
            widest = std::max(widest, std::strlen(line.text));
        std::vector<VkClearRect> back, normal, hot;
        add(back, left - 2u * px, top - 2u * px, (static_cast<uint32_t>(widest) * 6u + 3u) * px,
            (static_cast<uint32_t>(lines.size()) * 9u + 2u) * px);
        for (size_t n = 0; n < lines.size(); ++n)
        {
            for (size_t i = 0; lines[n].text[i] != '\0'; ++i)
            {
                for (const auto &glyph : font)
                {
                    if (glyph.c != lines[n].text[i])
                        continue;
                    for (uint32_t row = 0; row < 7u; ++row)
                    {
                        for (uint32_t bit = 0; bit < 5u; ++bit)
                        {
                            uint32_t run = 0u;
                            while (bit + run < 5u && ((glyph.rows[row] >> (4u - bit - run)) & 1u))
                                ++run;
                            if (run == 0u)
                                continue;
                            add(lines[n].hot ? hot : normal, left + (static_cast<uint32_t>(i) * 6u + bit) * px,
                                top + (static_cast<uint32_t>(n) * 9u + row) * px, run * px, px);
                            bit += run;
                        }
                    }
                }
            }
        }
        fill(back, 0.f, 0.f, 0.f);
        fill(normal, 0.9f, 0.9f, 0.9f);
        fill(hot, 1.f, 0.6f, 0.1f);
    }

    bool PresentFrame(void *parentWindow, uint32_t fbp, uint32_t width, uint32_t height) override
    {
        std::lock_guard<std::mutex> lock(mu);
        // The window already shows this frame: a vsync tick without a new flip
        // has nothing to present (re-presented now and then for resizes).
        const auto presentNow = std::chrono::steady_clock::now();
        if (presentSnapValid && !GsGpuOverlayActive() && latchSerial == presentedSerial &&
            presentNow - presentedAt < std::chrono::milliseconds(50))
            return true;
        presentedSerial = latchSerial;
        presentedAt = presentNow;
        if (latchedFbp != kNoFbp)
            fbp = latchedFbp;
        else if (finishedFbp != kNoFbp)
            fbp = finishedFbp;
        Target *target = nullptr;
        Target *newest = nullptr;
        if (presentSnapValid)
            target = &presentSnap; // LatchPresent's copy of the last finished frame
        for (Target &slot : targets)
        {
            if (target)
                break;
            if (!slot.image.image)
                continue;
            if (!newest || slot.stamp >= newest->stamp)
                newest = &slot;
            if (slot.fbp == fbp && (!target || slot.stamp >= target->stamp))
                target = &slot;
        }
        if (!target)
            target = newest;
        if (!target || !parentWindow || width < 64u || height < 64u)
        {
            static int skips = 0;
            if (skips < 4)
            {
                ++skips;
                std::fprintf(stderr, "gs vulkan present skip fbp=%u %ux%u parent=%p\n", fbp, width, height, parentWindow);
            }
            showChild(false);
            return false;
        }
        const NativeWindow parent = nativeWindow(parentWindow);
        const bool traced = ps2x::remix::present(parentWindow, GsGpuOverlayActive());
        if (GsGpuOverlayActive())
        {
            showChild(false);
            if (!target->colorImage.view)
                return false;
            if (target->storageAhead && !unpackColor(*target))
                return false;
            target->storageAhead = false;
            return postOverlayFrame(*target, std::min(width, target->width) * target->scale,
                                    std::min(height, target->height) * target->scale);
        }
        if (!ensureChild(parent) || !ensureSwapchain())
            return false;
        showChild(true);
        if (traced)
            return true; // in a window over this one
        if (!target->colorImage.view)
            return false;
        if (target->storageAhead && !unpackColor(*target))
            return false;
        target->storageAhead = false;
        endRaster();
        if (!recording && !beginRecording())
            return false;

        uint32_t imageIndex = 0;
        VkResult acquired = vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, flights[flight].acquire, VK_NULL_HANDLE, &imageIndex);
        if (acquired == VK_ERROR_OUT_OF_DATE_KHR)
        {
            destroySwapchain();
            return false;
        }
        if (acquired != VK_SUCCESS && acquired != VK_SUBOPTIMAL_KHR)
            return false;
        if (imageIndex >= presentDone.size() || !presentDone[imageIndex])
            return false;

        static int presentN = 0;
        ++presentN;
        ++g_probePresent;
        g_probeDraw0 = draws;
        {
            static int fpsFrames = 0;
            static uint64_t fpsDraws = 0;
            static uint64_t fpsBatches = 0;
            static uint64_t fpsGameFrames = 0;
            static auto fpsStart = std::chrono::steady_clock::now();
            ++fpsFrames;
            if (fpsFrames >= 120)
            {
                const auto now = std::chrono::steady_clock::now();
                const double sec = std::chrono::duration<double>(now - fpsStart).count();
                const double fps = sec > 0.0 ? static_cast<double>(fpsFrames) / sec : 0.0;
                const double perFrame = fpsFrames > 0 ? static_cast<double>(draws - fpsDraws) / static_cast<double>(fpsFrames) : 0.0;
                const double perBatch = fpsFrames > 0 ? static_cast<double>(batches - fpsBatches) / static_cast<double>(fpsFrames) : 0.0;
                const double waitMs = static_cast<double>(gpuWaitNs) / 1.0e6 / static_cast<double>(fpsFrames);
                const double recordMs = static_cast<double>(recordNs) / 1.0e6 / static_cast<double>(fpsFrames);
                gpuWaitNs = 0;
                recordNs = 0;
                std::fprintf(stderr, "gs vulkan %.1f fps game %.1f fps draws/frame %.0f batches/frame %.0f gpu %.2f ms early %llu slow %llu wait %.2f ms record %.2f ms downloads/frame %.1f syncs/frame %.1f\n",
                             fps, sec > 0.0 ? static_cast<double>(gameFrames - fpsGameFrames) / sec : 0.0, perFrame, perBatch, gpuBusyNs / 1.0e6 / std::max(1.0, static_cast<double>(gameFrames - fpsGameFrames)), static_cast<unsigned long long>(earlyDraws),
                             static_cast<unsigned long long>(slowDraws), waitMs, recordMs,
                             static_cast<double>(g_traceDownloads) / fpsFrames, static_cast<double>(fullWaits) / fpsFrames);
                fullWaits = 0;
                gpuBusyNs = 0.0;
                if (gsProbe().trace)
                    std::fprintf(stderr, "gs trace per 120 frames: cpu copies %u downloads %u texture misses %u revived %u live twins %u\n",
                                 g_traceStale, g_traceDownloads, g_traceTexMiss, g_traceTexRevive, g_traceTexLiveTwin);
                g_traceTexRevive = 0;
                g_traceTexLiveTwin = 0;
                g_traceStale = 0;
                g_traceDownloads = 0;
                g_traceTexMiss = 0;
                fpsFrames = 0;
                fpsDraws = draws;
                fpsGameFrames = gameFrames;
                fpsBatches = batches;
                fpsStart = now;
            }
        }
        // PS2X_GS_DUMP=<n>[,<n>...] picks the presents dumped (none by default).
        static const std::vector<int> s_dumpAt = []()
        {
            std::vector<int> at;
            const char *value = std::getenv("PS2X_GS_DUMP");
            for (const char *p = value; p && *p;)
            {
                at.push_back(std::atoi(p));
                p = std::strchr(p, ',');
                p = p ? p + 1 : nullptr;
            }
            return at;
        }();
        const bool dump = std::find(s_dumpAt.begin(), s_dumpAt.end(), presentN) != s_dumpAt.end();
        const bool shot = ps2xScreenshotWanted();
        const bool capture = dump || shot;
        static VkBuffer dumpBuf = VK_NULL_HANDLE;
        static VkDeviceMemory dumpMem = VK_NULL_HANDLE;
        static VkDeviceSize dumpCap = 0;
        uint32_t dumpW = 0;
        uint32_t dumpH = 0;
        if (capture)
        {
            dumpW = target->colorImage.width;
            dumpH = target->colorImage.height;
            const VkDeviceSize bytes = static_cast<VkDeviceSize>(dumpW) * dumpH * 4u;
            if (dumpBuf == VK_NULL_HANDLE || dumpCap < bytes)
            {
                if (dumpBuf != VK_NULL_HANDLE)
                    vkDestroyBuffer(device, dumpBuf, nullptr);
                if (dumpMem != VK_NULL_HANDLE)
                    vkFreeMemory(device, dumpMem, nullptr);
                dumpBuf = VK_NULL_HANDLE;
                dumpMem = VK_NULL_HANDLE;
                dumpCap = 0;
                if (createBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                 dumpBuf, dumpMem))
                    dumpCap = bytes;
            }
            if (dumpBuf != VK_NULL_HANDLE)
            {
                VkImageMemoryBarrier toCopy{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                toCopy.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                toCopy.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                toCopy.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                toCopy.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                toCopy.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                toCopy.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                toCopy.image = target->colorImage.image;
                toCopy.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     0, 0, nullptr, 0, nullptr, 1, &toCopy);
                VkBufferImageCopy region{};
                region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                region.imageExtent = {dumpW, dumpH, 1};
                vkCmdCopyImageToBuffer(cmd, target->colorImage.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dumpBuf, 1, &region);
                VkImageMemoryBarrier copied{toCopy};
                copied.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                copied.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                copied.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                copied.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                     0, 0, nullptr, 0, nullptr, 1, &copied);
            }
        }

        VkImageMemoryBarrier toRead{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        toRead.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        toRead.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        toRead.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toRead.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toRead.image = target->colorImage.image;
        toRead.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &toRead);

        VkClearValue clear{};
        clear.color = {{0.f, 0.f, 0.f, 1.f}};
        VkRenderPassBeginInfo pass{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        pass.renderPass = renderPass;
        pass.framebuffer = frames[imageIndex];
        pass.renderArea.extent = swapExtent;
        pass.clearValueCount = 1;
        pass.pClearValues = &clear;
        vkCmdBeginRenderPass(cmd, &pass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, presentPipeline);
        VkViewport viewport{};
        viewport.width = static_cast<float>(swapExtent.width);
        viewport.height = static_cast<float>(swapExtent.height);
        viewport.maxDepth = 1.f;
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        VkRect2D scissor{{0, 0}, swapExtent};
        vkCmdSetScissor(cmd, 0, 1, &scissor);

        // The frame fills the largest rectangle of the display aspect that
        // fits the window.
        const float aspect = static_cast<float>(ps2xDisplayAspect());
        const float swapW = static_cast<float>(swapExtent.width);
        const float swapH = static_cast<float>(swapExtent.height);
        const float fitH = std::min(swapH, swapW / aspect);
        const int dstW = std::max(1, static_cast<int>(fitH * aspect));
        const int dstH = std::max(1, static_cast<int>(fitH));
        PresentPC pc{};
        pc.offX = (static_cast<int>(swapExtent.width) - dstW) / 2;
        pc.offY = (static_cast<int>(swapExtent.height) - dstH) / 2;
        pc.srcW = static_cast<int32_t>(std::min(width, target->width) * target->scale);
        pc.srcH = static_cast<int32_t>(std::min(height, target->height) * target->scale);
        pc.scale = static_cast<float>(dstW) / static_cast<float>(pc.srcW);
        pc.scaleY = static_cast<float>(dstH) / static_cast<float>(pc.srcH);
        pc.mergeOffsetY = presentMerge.offsetY * static_cast<int32_t>(target->scale);
        // The blend calms interlace flicker on a TV and only blurs a progressive
        // display, so it is a setting (off by default).
        pc.mergeAlpha = ps2x::settings::get().flickerFilter ? presentMerge.alpha : 1.f;
        vkCmdPushConstants(cmd, presentLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);

        VkDescriptorImageInfo src{};
        src.sampler = presentSampler ? presentSampler : sampler;
        src.imageView = target->colorImage.view;
        src.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstBinding = 0;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write.pImageInfo = &src;
        vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, presentLayout, 0, 1, &write);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        drawPerf();
        vkCmdEndRenderPass(cmd);
        VkImageMemoryBarrier toColor{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        toColor.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        toColor.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        toColor.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        toColor.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        toColor.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toColor.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toColor.image = target->colorImage.image;
        toColor.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &toColor);
        target->colorImage.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        endGpuTimer();
        if (failed(vkEndCommandBuffer(cmd), "present end"))
            return false;

        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &flights[flight].acquire;
        submit.pWaitDstStageMask = &waitStage;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &presentDone[imageIndex];
        vkResetFences(device, 1, &fence);
        if (failed(vkQueueSubmit(queue, 1, &submit, fence), "present submit"))
            return false;
        recording = false;
        submitted = true;
        saveFlight();

        if (capture && dumpBuf != VK_NULL_HANDLE && dumpW > 0u && dumpH > 0u &&
            vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS)
        {
            void *mapped = nullptr;
            const VkDeviceSize bytes = static_cast<VkDeviceSize>(dumpW) * dumpH * 4u;
            if (vkMapMemory(device, dumpMem, 0, bytes, 0, &mapped) == VK_SUCCESS && mapped != nullptr)
            {
                if (shot)
                    ps2xSaveScreenshot(static_cast<const uint8_t *>(mapped), dumpW, std::min(dumpW, static_cast<uint32_t>(pc.srcW)),
                                       std::min(dumpH, static_cast<uint32_t>(pc.srcH)), aspect);
                if (dump)
                try
                {
                    const std::filesystem::path dir = std::filesystem::current_path() / "ps2_debug_dumps" / "frames";
                    std::filesystem::create_directories(dir);
                    std::ofstream out(dir / ("present_" + std::to_string(presentN) + ".ppm"), std::ios::binary);
                    out << "P6\n" << dumpW << " " << dumpH << "\n255\n";
                    std::vector<char> rgb(static_cast<size_t>(dumpW) * dumpH * 3u);
                    const auto *src = static_cast<const uint8_t *>(mapped);
                    for (uint32_t i = 0; i < dumpW * dumpH; ++i)
                    {
                        rgb[static_cast<size_t>(i) * 3u + 0u] = static_cast<char>(src[static_cast<size_t>(i) * 4u + 0u]);
                        rgb[static_cast<size_t>(i) * 3u + 1u] = static_cast<char>(src[static_cast<size_t>(i) * 4u + 1u]);
                        rgb[static_cast<size_t>(i) * 3u + 2u] = static_cast<char>(src[static_cast<size_t>(i) * 4u + 2u]);
                    }
                    out.write(rgb.data(), static_cast<std::streamsize>(rgb.size()));
                    std::fprintf(stderr, "[kri] present dump %d latch %u %ux%u, displayed %dx%d at %d,%d\n",
                                 presentN, latchCount, dumpW, dumpH, dstW, dstH, pc.offX, pc.offY);
                }
                catch (const std::exception &)
                {
                }
                vkUnmapMemory(device, dumpMem);
            }
        }

        VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        present.waitSemaphoreCount = 1;
        present.pWaitSemaphores = &presentDone[imageIndex];
        present.swapchainCount = 1;
        present.pSwapchains = &swapchain;
        present.pImageIndices = &imageIndex;
        VkResult presented = vkQueuePresentKHR(queue, &present);
        if (presented == VK_ERROR_OUT_OF_DATE_KHR || presented == VK_SUBOPTIMAL_KHR)
            destroySwapchain();
        return presented == VK_SUCCESS || presented == VK_SUBOPTIMAL_KHR;
    }

private:
    struct Image
    {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkFormat format = VK_FORMAT_UNDEFINED;
        VkImageUsageFlags usage = 0;
        VkImageCreateFlags flags = 0;
        uint32_t width = 0;
        uint32_t height = 0;
    };
    struct Target
    {
        bool live = false;
        bool dirty = false;
        bool cpuStale = false;
        bool colorAhead = false;
        bool storageAhead = false;
        // A GPU draw wrote depth since the last download. Targets that share a
        // Z buffer but never write it (a render-to-texture pass with the depth
        // test off) must not copy their stale depth image back over it.
        bool zWritten = false;
        uint32_t sceneTriangles = 0; // of this frame: solid, textured and in perspective
        uint64_t drawSerial = 0; // bumped by every draw, for textures copied from this target
        int staleY0 = 0;
        int staleY1 = 0;
        uint32_t fbp = 0;
        uint32_t fbw = 0;
        uint32_t fpsm = 0;
        uint32_t zbp = 0;
        uint32_t zpsm = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t stamp = 0;
        int dirtyX0 = 0, dirtyY0 = 0, dirtyX1 = 0, dirtyY1 = 0;
        Range color{};
        Range depth{};
        Image image{};
        Image depthImage{};
        Image colorImage{};
        // Upscaled targets: image, depthImage and colorImage are scale times
        // width x height; native is the width x height copy downloads read.
        uint32_t scale = 1;
        Image native{};
        VkImageView sampleView = VK_NULL_HANDLE;
        VkImageView depthView = VK_NULL_HANDLE;
        VkFramebuffer framebuffer = VK_NULL_HANDLE;
        VkBuffer staging = VK_NULL_HANDLE;
        VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
        VkDeviceSize stagingBytes = 0;
    };
    struct Texture
    {
        bool live = false;
        // Overwritten in local memory, image kept: comes back if the bytes
        // it was made from are there again (Kri re-streams the same textures
        // through one window every frame).
        bool stale = false;
        uint64_t content = 0;
        TexKey key{};
        uint32_t texa = 0;
        uint32_t stamp = 0;
        Range blocks{};
        Image image{};
        uint8_t lowestAlpha = 0; // of all its texels; 0 when not known
        // Copied on the GPU from a render target, as of that target's draw serial.
        const Target *copiedFrom = nullptr;
        uint64_t copiedSerial = 0;
        std::shared_ptr<const ps2x::remix::Pixels> traced; // for ray tracing, once it was needed
    };

    std::mutex mu;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;
    struct FlightState
    {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkSemaphore acquire = VK_NULL_HANDLE;
        uint32_t uboSlot = 0;
        bool recording = false;
        bool submitted = false;
        VkBuffer uploadBuf = VK_NULL_HANDLE;
        VkDeviceMemory uploadMem = VK_NULL_HANDLE;
        void *uploadMap = nullptr;
        VkDeviceSize uploadCap = 0;
        VkDeviceSize uploadAt = 0;
    };
    VkCommandPool pool = VK_NULL_HANDLE;
    FlightState flights[kFlights]{};
    uint32_t flight = 0;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    std::vector<VkSemaphore> presentDone;
    bool submitted = false;
    bool recording = false;
    VkQueryPool gpuTimers = VK_NULL_HANDLE;
    bool gpuTimed[kFlights]{};
    double gpuTickNs = 1.0;
    double gpuBusyNs = 0.0;
    VkBuffer ubo = VK_NULL_HANDLE;
    VkDeviceMemory uboMemory = VK_NULL_HANDLE;
    void *uboMapped = nullptr;
    VkBuffer stateBuffer = VK_NULL_HANDLE;
    VkDeviceMemory stateMemory = VK_NULL_HANDLE;
    void *stateMapped = nullptr;
    uint32_t uboSlot = 0;
    struct DrawBatch
    {
        bool open = false;
        Target *target = nullptr;
        VkImageView view = VK_NULL_HANDLE;
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkBool32 depthTest = VK_FALSE;
        VkBool32 depthWrite = VK_FALSE;
        VkCompareOp compare = VK_COMPARE_OP_ALWAYS;
        uint32_t sx0 = 0, sy0 = 0, sx1 = 0, sy1 = 0;
        uint32_t first = 0;
        uint32_t count = 0;
        bool alphaFree = false;
        bool early = false;
    };
    DrawBatch batch;
    uint8_t batchState[kStateBytes]{}; // of the open batch
    struct TexHashEntry
    {
        bool used = false;
        uint32_t index = 0;
        TexKey key{};
        uint32_t texa = 0;
    };
    static constexpr uint32_t kTexHash = 2048u;
    TexHashEntry texHash[kTexHash]{};
    bool texHashDirty = true;
    struct UploadSlot
    {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        void *map = nullptr;
        VkDeviceSize cap = 0;
        uint32_t owner = 0;
    };
    VkBuffer uploadBuf = VK_NULL_HANDLE;
    VkDeviceMemory uploadMem = VK_NULL_HANDLE;
    void *uploadMap = nullptr;
    VkDeviceSize uploadCap = 0;
    VkDeviceSize uploadAt = 0;
    std::vector<UploadSlot> uploadHeld;
    std::vector<UploadSlot> uploadFree;
    struct StagedBuf
    {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize bytes = 0;
        uint32_t owner = 0;
    };
    std::vector<StagedBuf> stageFree;
    std::vector<StagedBuf> stageHeld;
    VkDescriptorSetLayout computeSetLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout presentSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout computeLayout = VK_NULL_HANDLE;
    VkPipelineLayout presentLayout = VK_NULL_HANDLE;
    PresentMerge presentMerge{};
    // Scene buffer tracking as draws arrive here. The frontend's own choice
    // runs ahead of this raster by the threaded backend's queue, so it can
    // name a buffer whose last draws are still on their way.
    static constexpr uint32_t kNoFbp = 0xFFFFFFFFu;
    uint64_t fullWaits = 0; // waitSubmitted calls that blocked on the GPU
    uint32_t sceneFbp = kNoFbp;
    uint32_t finishedFbp = kNoFbp;
    uint64_t gameFrames = 0u; // display buffer switches seen by Draw
    uint32_t latchCount = 0u;
    uint32_t latchedFbp = kNoFbp; // set by LatchPresent (frame pipelining)
    VkPipeline computePipeline = VK_NULL_HANDLE;
    VkPipeline presentPipeline = VK_NULL_HANDLE;
    VkPipeline rasterPipeline = VK_NULL_HANDLE;
    VkPipeline rasterPipelineEarly = VK_NULL_HANDLE;
    VkPipeline rasterColorPipeline = VK_NULL_HANDLE;
    VkPipeline rasterColorPipelineEarly = VK_NULL_HANDLE;
    VkPipeline packPipeline = VK_NULL_HANDLE;
    VkPipeline unpackPipeline = VK_NULL_HANDLE;
    struct OcclusionPC // as in gs_vk_occlusion.comp
    {
        float focal[2], centre[2], depth[2], nearest, strength;
        int32_t scale, fineness, pass, view;
    };
    VkPipeline occlusionPipeline = VK_NULL_HANDLE;
    VkDescriptorSetLayout occlusionSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout occlusionLayout = VK_NULL_HANDLE;
    Image occlusionImage{};
    bool sceneTurned = false; // the next draw is the first into another buffer
    float sceneOffset[2]{};       // XYOFFSET they were drawn with
    VkPipeline resolvePipeline = VK_NULL_HANDLE;
    VkDescriptorSetLayout resolveSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout resolveLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout packSetLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout unpackSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout packLayout = VK_NULL_HANDLE;
    VkPipelineLayout unpackLayout = VK_NULL_HANDLE;
    VkFramebuffer rasterFbCurrent = VK_NULL_HANDLE;
    VkPipelineLayout rasterLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout rasterSetLayout = VK_NULL_HANDLE;
    VkRenderPass rasterPass = VK_NULL_HANDLE;
    VkFramebuffer rasterFb = VK_NULL_HANDLE;
    Image rasterDummy{};
    bool rasterOpen = false;
    VkPipeline boundPipe = VK_NULL_HANDLE;
    bool viewportReady = false;
    uint32_t viewportW = 0;
    uint32_t viewportH = 0;
    bool hazard = false;
    VkImage hazardImage = VK_NULL_HANDLE;
    uint32_t hazardX0 = 0, hazardY0 = 0, hazardX1 = 0, hazardY1 = 0;
    VkRenderPass renderPass = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkSampler presentSampler = VK_NULL_HANDLE; // linear, for scaling the frame to the window
    uint32_t activeScale = 1;                   // scale the live targets were made at
    bool hasFullScreenExt = false;             // VK_EXT_full_screen_exclusive
    VkBuffer overlayBuf = VK_NULL_HANDLE;       // overlay mode readback of the presented frame
    VkDeviceMemory overlayMem = VK_NULL_HANDLE;
    VkDeviceSize overlayCap = 0;
    Image white{};
    Target targets[kMaxTargets]{};
    Target presentSnap{}; // only colorImage and the size fields are used
    bool presentSnapValid = false;
    uint64_t latchSerial = 0u;    // finished frames copied to presentSnap
    uint64_t presentedSerial = 0u; // the one in the window
    uint64_t snapStamp = 0u;
    std::chrono::steady_clock::time_point presentedAt{};
    Texture textures[kMaxTextures]{};
    uint32_t clock = 1;
    uint32_t texClock = 1;
    uint64_t paletteHash = 0;
    uint64_t draws = 0;
    uint64_t batches = 0;
    uint64_t fastDraws = 0;
    uint64_t slowDraws = 0;
    uint64_t earlyDraws = 0;
    uint64_t gpuWaitNs = 0;
    uint64_t recordNs = 0;
    uint64_t packs = 0;
    uint64_t unpacks = 0;
    uint64_t rejects = 0;
    uint32_t syncs = 0;
    int rejectLogs = 0;
    // The window inside the host's that the swapchain draws into.
#if defined(_WIN32)
    using NativeWindow = HWND;
    static constexpr const char *kSurfaceExtension = VK_KHR_WIN32_SURFACE_EXTENSION_NAME;
    static NativeWindow nativeWindow(void *window) { return static_cast<HWND>(window); }
#else
    using NativeWindow = Window;
    static constexpr const char *kSurfaceExtension = VK_KHR_XLIB_SURFACE_EXTENSION_NAME;
    static NativeWindow nativeWindow(void *window) { return static_cast<Window>(reinterpret_cast<uintptr_t>(window)); }
    Display *display = nullptr; // a connection only the renderer uses
    bool childShown = false;
#endif
    NativeWindow child{};
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkExtent2D swapExtent{};
    std::vector<VkImage> swapImages;
    std::vector<VkImageView> swapViews;
    std::vector<VkFramebuffer> frames;

    void noteReject(const char *reason)
    {
        if (rejectLogs >= 12)
            return;
        ++rejectLogs;
        std::fprintf(stderr, "gs vulkan skip: %s\n", reason);
    }

    uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags flags) const
    {
        VkPhysicalDeviceMemoryProperties props{};
        vkGetPhysicalDeviceMemoryProperties(physical, &props);
        for (uint32_t i = 0; i < props.memoryTypeCount; ++i)
        {
            if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags)
                return i;
        }
        return UINT32_MAX;
    }

    bool createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags flags, VkBuffer &buffer, VkDeviceMemory &memory)
    {
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = size;
        info.usage = usage;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (failed(vkCreateBuffer(device, &info, nullptr, &buffer), "buffer"))
            return false;
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(device, buffer, &req);
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = memoryType(req.memoryTypeBits, flags);
        if (alloc.memoryTypeIndex == UINT32_MAX || failed(vkAllocateMemory(device, &alloc, nullptr, &memory), "buffer memory"))
            return false;
        return !failed(vkBindBufferMemory(device, buffer, memory, 0), "bind buffer");
    }

    bool takeStaging(VkDeviceSize bytes, VkBuffer &buffer, VkDeviceMemory &memory)
    {
        for (size_t i = 0; i < stageFree.size(); ++i)
        {
            if (stageFree[i].bytes != bytes)
                continue;
            buffer = stageFree[i].buffer;
            memory = stageFree[i].memory;
            stageFree.erase(stageFree.begin() + static_cast<std::ptrdiff_t>(i));
            return true;
        }
        return createBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, buffer, memory);
    }

    void giveStaging(VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize bytes)
    {
        if (!buffer && !memory)
            return;
        StagedBuf slot{buffer, memory, bytes, flight};
        if (gpuBusy())
            stageHeld.push_back(slot);
        else
            stageFree.push_back(slot);
    }

    bool createImage(uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage, Image &out,
                     VkImageCreateFlags flags = 0)
    {
        for (size_t index = 0; index < imagePool.size(); ++index)
        {
            Image &cached = imagePool[index];
            if (cached.image && cached.width == width && cached.height == height && cached.format == format && cached.usage == usage &&
                cached.flags == flags)
            {
                out = cached;
                imagePool[index] = imagePool.back();
                imagePool.pop_back();
                out.layout = VK_IMAGE_LAYOUT_UNDEFINED;
                out.view = VK_NULL_HANDLE;
                return true;
            }
        }
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = {width, height, 1};
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = usage;
        info.flags = flags;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (failed(vkCreateImage(device, &info, nullptr, &out.image), "image"))
            return false;
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(device, out.image, &req);
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (alloc.memoryTypeIndex == UINT32_MAX || failed(vkAllocateMemory(device, &alloc, nullptr, &out.memory), "image memory"))
            return false;
        if (failed(vkBindImageMemory(device, out.image, out.memory, 0), "bind image"))
            return false;
        out.format = format;
        out.usage = usage;
        out.flags = flags;
        out.width = width;
        out.height = height;
        return true;
    }

    VkImageView makeView(VkImage image, VkFormat format, VkImageAspectFlags aspect) const
    {
        VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        info.image = image;
        info.viewType = VK_IMAGE_VIEW_TYPE_2D;
        info.format = format;
        info.subresourceRange = {aspect, 0, 1, 0, 1};
        VkImageView view = VK_NULL_HANDLE;
        if (failed(vkCreateImageView(device, &info, nullptr, &view), "image view"))
            return VK_NULL_HANDLE;
        return view;
    }

    void destroyImage(Image &image)
    {
        if (image.view)
            vkDestroyImageView(device, image.view, nullptr);
        if (image.image)
            vkDestroyImage(device, image.image, nullptr);
        if (image.memory)
            vkFreeMemory(device, image.memory, nullptr);
        image = {};
    }

    struct Grave
    {
        Image image{};
        Image depth{};
        Image coverage{};
        Image native{};
        VkImageView extra = VK_NULL_HANDLE;
        VkImageView depthView = VK_NULL_HANDLE;
        VkFramebuffer framebuffer = VK_NULL_HANDLE;
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        uint32_t owner = 0;
    };
    std::vector<Grave> graves;
    std::vector<Image> imagePool;
    bool gpuUpscale = false;

    void recycleImage(Image &image)
    {
        if (!image.image)
        {
            image = {};
            return;
        }
        if (image.view)
            vkDestroyImageView(device, image.view, nullptr);
        image.view = VK_NULL_HANDLE;
        image.layout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (imagePool.size() < 256u)
            imagePool.push_back(image);
        else
            destroyImage(image);
        image = {};
    }

    void saveFlight()
    {
        FlightState &slot = flights[flight];
        slot.cmd = cmd;
        slot.fence = fence;
        slot.uboSlot = uboSlot;
        slot.recording = recording;
        slot.submitted = submitted;
        slot.uploadBuf = uploadBuf;
        slot.uploadMem = uploadMem;
        slot.uploadMap = uploadMap;
        slot.uploadCap = uploadCap;
        slot.uploadAt = uploadAt;
    }

    void loadFlight(uint32_t slot)
    {
        flight = slot;
        const FlightState &saved = flights[slot];
        cmd = saved.cmd;
        fence = saved.fence;
        uboSlot = saved.uboSlot;
        recording = saved.recording;
        submitted = saved.submitted;
        uploadBuf = saved.uploadBuf;
        uploadMem = saved.uploadMem;
        uploadMap = saved.uploadMap;
        uploadCap = saved.uploadCap;
        uploadAt = saved.uploadAt;
    }

    bool gpuBusy()
    {
        saveFlight();
        if (recording || submitted)
            return true;
        for (const FlightState &slot : flights)
        {
            if (slot.recording || slot.submitted)
                return true;
        }
        return false;
    }

    void reapHeld(uint32_t slot, bool all)
    {
        std::vector<Grave> gravesLeft;
        for (Grave &grave : graves)
        {
            if (!all && grave.owner != slot)
            {
                gravesLeft.push_back(grave);
                continue;
            }
            if (grave.framebuffer)
                vkDestroyFramebuffer(device, grave.framebuffer, nullptr);
            if (grave.extra)
                vkDestroyImageView(device, grave.extra, nullptr);
            if (grave.depthView)
                vkDestroyImageView(device, grave.depthView, nullptr);
            if (grave.buffer)
                vkDestroyBuffer(device, grave.buffer, nullptr);
            if (grave.memory)
                vkFreeMemory(device, grave.memory, nullptr);
            recycleImage(grave.image);
            recycleImage(grave.depth);
            recycleImage(grave.coverage);
            recycleImage(grave.native);
        }
        graves.swap(gravesLeft);
        std::vector<StagedBuf> stageLeft;
        for (StagedBuf &held : stageHeld)
        {
            if (!all && held.owner != slot)
                stageLeft.push_back(held);
            else
                stageFree.push_back(held);
        }
        stageHeld.swap(stageLeft);
        std::vector<UploadSlot> uploadLeft;
        for (UploadSlot &held : uploadHeld)
        {
            if (!all && held.owner != slot)
                uploadLeft.push_back(held);
            else
                uploadFree.push_back(held);
        }
        uploadHeld.swap(uploadLeft);
    }

    void reapFlight(uint32_t slot)
    {
        reapHeld(slot, false);
    }

    void reap()
    {
        reapHeld(0, true);
    }

    void buryTarget(Target &slot)
    {
        Grave grave{};
        grave.image = slot.image;
        grave.depth = slot.depthImage;
        grave.coverage = slot.colorImage;
        grave.native = slot.native;
        grave.extra = slot.sampleView;
        grave.depthView = slot.depthView;
        grave.framebuffer = slot.framebuffer;
        grave.owner = flight;
        graves.push_back(grave);
        giveStaging(slot.staging, slot.stagingMemory, slot.stagingBytes);
        slot.image = {};
        slot.depthImage = {};
        slot.colorImage = {};
        slot.native = {};
        slot.sampleView = VK_NULL_HANDLE;
        slot.depthView = VK_NULL_HANDLE;
        slot.framebuffer = VK_NULL_HANDLE;
        slot.staging = VK_NULL_HANDLE;
        slot.stagingMemory = VK_NULL_HANDLE;
        slot.stagingBytes = 0;
        slot.colorAhead = false;
        slot.storageAhead = false;
        slot.live = false;
    }

    void buryTexture(Texture &slot)
    {
        Grave grave{};
        grave.image = slot.image;
        grave.owner = flight;
        graves.push_back(grave);
        slot.image = {};
        slot.live = false;
        slot.stale = false;
    }

    void destroyTarget(Target &slot)
    {
        if (gpuBusy())
        {
            buryTarget(slot);
            return;
        }
        if (slot.framebuffer)
            vkDestroyFramebuffer(device, slot.framebuffer, nullptr);
        if (slot.sampleView)
            vkDestroyImageView(device, slot.sampleView, nullptr);
        if (slot.depthView)
            vkDestroyImageView(device, slot.depthView, nullptr);
        giveStaging(slot.staging, slot.stagingMemory, slot.stagingBytes);
        recycleImage(slot.image);
        recycleImage(slot.depthImage);
        recycleImage(slot.colorImage);
        recycleImage(slot.native);
        slot.sampleView = VK_NULL_HANDLE;
        slot.depthView = VK_NULL_HANDLE;
        slot.framebuffer = VK_NULL_HANDLE;
        slot.staging = VK_NULL_HANDLE;
        slot.stagingMemory = VK_NULL_HANDLE;
        slot.stagingBytes = 0;
        slot.colorAhead = false;
        slot.storageAhead = false;
        slot.live = false;
    }

    void destroyTexture(Texture &slot)
    {
        if (gpuBusy())
        {
            buryTexture(slot);
            return;
        }
        recycleImage(slot.image);
        slot.live = false;
        slot.stale = false;
    }

    // Hands the recorded work to the GPU without waiting for it.
    bool submitRecording()
    {
        // An open batch's constants live in this flight's slots, which are
        // reset once it completes; record it before submitting.
        if (batch.open)
            flushBatch();
        if (recording)
        {
            endRaster();
            endGpuTimer();
            if (failed(vkEndCommandBuffer(cmd), "end"))
                return false;
            VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &cmd;
            vkResetFences(device, 1, &fence);
            if (failed(vkQueueSubmit(queue, 1, &submit, fence), "submit"))
                return false;
            recording = false;
            submitted = true;
        }
        saveFlight();
        return true;
    }

    bool waitSubmitted()
    {
        if (!submitRecording())
            return false;
        if (!flights[flight].submitted)
            return true;
        const auto waitStart = std::chrono::steady_clock::now();
        ++fullWaits;
        if (failed(vkWaitForFences(device, 1, &flights[flight].fence, VK_TRUE, UINT64_MAX), "wait"))
            return false;
        gpuWaitNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - waitStart).count());
        flights[flight].submitted = false;
        flights[flight].recording = false;
        flights[flight].uboSlot = 0;
        flights[flight].uploadAt = 0;
        reapFlight(flight);
        loadFlight(flight);
        return true;
    }

    // GPU time of the command buffers, for the fps line. The flight's last
    // use has completed when it is recorded again, so its results are ready.
    void beginGpuTimer()
    {
        if (!gpuTimers)
        {
            VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            info.queryType = VK_QUERY_TYPE_TIMESTAMP;
            info.queryCount = 2u * kFlights;
            if (vkCreateQueryPool(device, &info, nullptr, &gpuTimers) != VK_SUCCESS)
                return;
            VkPhysicalDeviceProperties props{};
            vkGetPhysicalDeviceProperties(physical, &props);
            gpuTickNs = props.limits.timestampPeriod;
        }
        uint64_t ticks[2] = {};
        if (gpuTimed[flight] && vkGetQueryPoolResults(device, gpuTimers, 2u * flight, 2u, sizeof(ticks), ticks, sizeof(uint64_t),
                                                      VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
        {
            gpuBusyNs += static_cast<double>(ticks[1] - ticks[0]) * gpuTickNs;
            ps2xperf::addGpu(static_cast<double>(ticks[1] - ticks[0]) * gpuTickNs);
        }
        gpuTimed[flight] = false;
        vkCmdResetQueryPool(cmd, gpuTimers, 2u * flight, 2u);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, gpuTimers, 2u * flight);
    }

    void endGpuTimer()
    {
        if (!gpuTimers)
            return;
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, gpuTimers, 2u * flight + 1u);
        gpuTimed[flight] = true;
    }

    bool beginRecording()
    {
        if (recording)
            return true;
        if (batch.open)
        {
            flushBatch();
            if (recording)
                return true;
        }
        saveFlight();
        // The current flight is the last one submitted, so the next in the ring
        // is the oldest: the first to be done.
        const uint32_t next = flights[flight].submitted ? (flight + 1u) % kFlights : flight;
        if (flights[next].submitted)
        {
            const auto waitStart = std::chrono::steady_clock::now();
            if (failed(vkWaitForFences(device, 1, &flights[next].fence, VK_TRUE, UINT64_MAX), "wait"))
                return false;
            gpuWaitNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - waitStart).count());
            flights[next].submitted = false;
            flights[next].recording = false;
            flights[next].uboSlot = 0;
            flights[next].uploadAt = 0;
            reapFlight(next);
        }
        loadFlight(next);
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (failed(vkBeginCommandBuffer(cmd, &begin), "begin"))
            return false;
        recording = true;
        beginGpuTimer();
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, computePipeline);
        return true;
    }

    bool reserveUpload(VkDeviceSize bytes, VkBuffer &buffer, VkDeviceSize &offset)
    {
        const VkDeviceSize aligned = (bytes + 255u) & ~VkDeviceSize{255u};
        if (uploadBuf && uploadAt + aligned <= uploadCap)
        {
            buffer = uploadBuf;
            offset = uploadAt;
            uploadAt += aligned;
            return true;
        }
        if (uploadBuf)
        {
            UploadSlot held{uploadBuf, uploadMem, uploadMap, uploadCap};
            held.owner = flight;
            if (gpuBusy())
                uploadHeld.push_back(held);
            else
                uploadFree.push_back(held);
            uploadBuf = VK_NULL_HANDLE;
            uploadMem = VK_NULL_HANDLE;
            uploadMap = nullptr;
            uploadCap = 0;
            uploadAt = 0;
        }
        for (size_t i = 0; i < uploadFree.size(); ++i)
        {
            if (uploadFree[i].cap < aligned)
                continue;
            uploadBuf = uploadFree[i].buffer;
            uploadMem = uploadFree[i].memory;
            uploadMap = uploadFree[i].map;
            uploadCap = uploadFree[i].cap;
            uploadFree.erase(uploadFree.begin() + static_cast<std::ptrdiff_t>(i));
            buffer = uploadBuf;
            offset = 0;
            uploadAt = aligned;
            return true;
        }
        const VkDeviceSize cap = std::max(aligned, VkDeviceSize{16u << 20});
        if (!createBuffer(cap, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, uploadBuf, uploadMem))
            return false;
        if (failed(vkMapMemory(device, uploadMem, 0, cap, 0, &uploadMap), "map upload"))
            return false;
        uploadCap = cap;
        buffer = uploadBuf;
        offset = 0;
        uploadAt = aligned;
        return true;
    }

    bool uploadImage(Image &image, uint32_t width, uint32_t height, const void *pixels, uint32_t pitch, VkImageLayout finalLayout, int originY = 0,
                     VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT, uint32_t upscale = 1u)
    {
        // upscale > 1: width, height, originY and pixels are native size, and
        // the GPU repeats each pixel upscale x upscale times (nearest blit).
        const VkDeviceSize bytes = static_cast<VkDeviceSize>(pitch) * height;
        if (!beginRecording())
            return false;
        endRaster();
        VkBuffer staging = VK_NULL_HANDLE;
        VkDeviceSize stagingOffset = 0;
        if (!reserveUpload(bytes, staging, stagingOffset))
            return false;
        std::memcpy(static_cast<uint8_t *>(uploadMap) + stagingOffset, pixels, static_cast<size_t>(bytes));
        // Full target height, so the pool finds it again whatever the rows.
        Image small{};
        if (upscale > 1u && !createImage(width, std::max(height, image.height / upscale), image.format,
                                         VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, small))
            return false;

        const bool depthAspect = aspect == VK_IMAGE_ASPECT_DEPTH_BIT;
        const bool colorAttach = image.layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        // Textures are sampled, and targets loaded and stored, by the raster
        // fragment shaders as well as the compute paths. Waiting on compute
        // alone let this copy overwrite a reused texture while draws recorded
        // before it were still sampling it: the wrong texture on characters,
        // and floors that flash as textures stream through VRAM.
        constexpr VkPipelineStageFlags kShaderStages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        const VkPipelineStageFlags srcStage = image.layout == VK_IMAGE_LAYOUT_UNDEFINED
                                                   ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                                                   : (depthAspect ? (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT)
                                                                  : (colorAttach ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
                                                                                 : kShaderStages));
        VkImageMemoryBarrier toDst{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        toDst.srcAccessMask = image.layout == VK_IMAGE_LAYOUT_UNDEFINED
                                  ? 0
                                  : (depthAspect ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                                                 : (colorAttach ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
                                                                : (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT)));
        toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toDst.oldLayout = image.layout;
        toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDst.image = image.image;
        toDst.subresourceRange = {aspect, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, srcStage, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &toDst);
        VkBufferImageCopy region{};
        region.bufferOffset = stagingOffset;
        region.imageSubresource = {aspect, 0, 0, 1};
        region.imageOffset = {0, upscale > 1u ? 0 : originY, 0};
        region.imageExtent = {width, height, 1};
        if (upscale > 1u)
        {
            VkImageMemoryBarrier step{toDst};
            step.srcAccessMask = 0;
            step.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            step.image = small.image;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &step);
            vkCmdCopyBufferToImage(cmd, staging, small.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            step.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            step.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            step.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            step.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &step);
            const int sc = static_cast<int>(upscale);
            VkImageBlit blit{};
            blit.srcSubresource = {aspect, 0, 0, 1};
            blit.srcOffsets[1] = {static_cast<int>(width), static_cast<int>(height), 1};
            blit.dstSubresource = {aspect, 0, 0, 1};
            blit.dstOffsets[0] = {0, originY * sc, 0};
            blit.dstOffsets[1] = {static_cast<int>(width) * sc, (originY + static_cast<int>(height)) * sc, 1};
            vkCmdBlitImage(cmd, small.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
            // Back to the pool once this command buffer has finished.
            Grave grave{};
            grave.image = small;
            grave.owner = flight;
            graves.push_back(grave);
            width *= upscale;
            height *= upscale;
        }
        else
            vkCmdCopyBufferToImage(cmd, staging, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        VkImageMemoryBarrier toFinal{toDst};
        toFinal.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        const bool toColor = finalLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        toFinal.dstAccessMask = depthAspect ? (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT)
                                            : (toColor ? (VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT)
                                                       : (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT));
        toFinal.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toFinal.newLayout = finalLayout;
        const VkPipelineStageFlags dstStage = depthAspect ? (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT)
                                                          : (toColor ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
                                                                     : kShaderStages);
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, dstStage, 0, 0, nullptr, 0, nullptr, 1, &toFinal);
        image.layout = finalLayout;
        if (originY == 0)
        {
            image.width = std::max(image.width, width);
            image.height = std::max(image.height, height);
        }
        return true;
    }

    bool flushCpuStale(Target &slot, const GsGpuRaster::Ops &ops)
    {
        if (!slot.cpuStale)
            return true;
        slot.cpuStale = false;
        if (!ops.readPixel || slot.staleY0 >= slot.staleY1 || !slot.image.image)
            return true;
        const uint32_t rows = static_cast<uint32_t>(slot.staleY1 - slot.staleY0);
        ++g_traceStale;
        if (gsProbe().trace)
        {
            static int shown = 0;
            if (shown < 40)
            {
                ++shown;
                std::fprintf(stderr, "gs trace cpu copy fbp %u rows %d..%d present %u draw %llu\n", slot.fbp, slot.staleY0,
                             slot.staleY1, g_probePresent, static_cast<unsigned long long>(draws - g_probeDraw0));
            }
        }
        std::vector<uint32_t> pixels(static_cast<size_t>(slot.width) * rows * 2u);
        const uint32_t colorBase = GSInternal::framePageBaseToBlock(slot.fbp);
        const uint32_t depthBase = GSInternal::framePageBaseToBlock(slot.zbp);
        const bool readZ = slot.zpsm == GS_PSM_Z32 || slot.zpsm == GS_PSM_Z24 || slot.zpsm == GS_PSM_Z16 || slot.zpsm == GS_PSM_Z16S;
        for (uint32_t row = 0; row < rows; ++row)
        {
            uint32_t *dst = pixels.data() + static_cast<size_t>(row) * slot.width * 2u;
            const uint32_t y = static_cast<uint32_t>(slot.staleY0) + row;
            for (uint32_t x = 0; x < slot.width; ++x)
            {
                dst[x * 2u] = ops.readPixel(ops.user, slot.fpsm, colorBase, slot.fbw, x, y);
                dst[x * 2u + 1u] = readZ ? ops.readPixel(ops.user, slot.zpsm, depthBase, slot.fbw, x, y) : 0u;
            }
        }
        if (slot.colorAhead && !packStorage(slot))
            return false;
        if (slot.storageAhead && !unpackColor(slot))
            return false;
        slot.colorAhead = false;
        slot.storageAhead = false;
        std::vector<uint8_t> rgba(static_cast<size_t>(slot.width) * rows * 4u);
        for (uint32_t i = 0; i < slot.width * rows; ++i)
        {
            const uint32_t color = pixels[i * 2u];
            rgba[i * 4u] = static_cast<uint8_t>(color & 255u);
            rgba[i * 4u + 1u] = static_cast<uint8_t>((color >> 8) & 255u);
            rgba[i * 4u + 2u] = static_cast<uint8_t>((color >> 16) & 255u);
            rgba[i * 4u + 3u] = static_cast<uint8_t>((color >> 24) & 255u);
        }
        const uint32_t sc = slot.scale;
        if (sc == 1u)
            return uploadImage(slot.image, slot.width, rows, pixels.data(), slot.width * 8u, VK_IMAGE_LAYOUT_GENERAL, slot.staleY0) &&
                   uploadDepthRows(slot, pixels.data(), rows, slot.staleY0) &&
                   uploadImage(slot.colorImage, slot.width, rows, rgba.data(), slot.width * 4u,
                               VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, slot.staleY0);
        if (gpuUpscale)
            return uploadImage(slot.image, slot.width, rows, pixels.data(), slot.width * 8u, VK_IMAGE_LAYOUT_GENERAL, slot.staleY0,
                               VK_IMAGE_ASPECT_COLOR_BIT, sc) &&
                   uploadDepthRows(slot, pixels.data(), rows, slot.staleY0) &&
                   uploadImage(slot.colorImage, slot.width, rows, rgba.data(), slot.width * 4u,
                               VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, slot.staleY0, VK_IMAGE_ASPECT_COLOR_BIT, sc);
        const std::vector<uint32_t> wide = upscaleRows(pixels.data(), slot.width, rows, sc, 2u);
        const std::vector<uint8_t> wideRgba = upscaleRows(rgba.data(), slot.width, rows, sc, 4u);
        const int y = slot.staleY0 * static_cast<int>(sc);
        return uploadImage(slot.image, slot.width * sc, rows * sc, wide.data(), slot.width * sc * 8u, VK_IMAGE_LAYOUT_GENERAL, y) &&
               uploadDepthRows(slot, pixels.data(), rows, slot.staleY0) &&
               uploadImage(slot.colorImage, slot.width * sc, rows * sc, wideRgba.data(), slot.width * sc * 4u,
                           VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, y);
    }

    bool packStorage(Target &slot)
    {
        if (!slot.colorImage.image || !slot.depthImage.image || !slot.image.view || !packPipeline)
            return false;
        if (!beginRecording())
            return false;
        endRaster();
        VkImageMemoryBarrier toSample[2]{};
        toSample[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toSample[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        toSample[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        toSample[0].oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        toSample[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        toSample[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toSample[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toSample[0].image = slot.colorImage.image;
        toSample[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        toSample[1] = toSample[0];
        toSample[1].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        toSample[1].oldLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        toSample[1].image = slot.depthImage.image;
        toSample[1].subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 2, toSample);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, packPipeline);
        VkDescriptorImageInfo color{};
        color.sampler = sampler;
        color.imageView = slot.colorImage.view;
        color.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkDescriptorImageInfo depth{};
        depth.sampler = sampler;
        depth.imageView = slot.depthView;
        depth.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkDescriptorImageInfo store{};
        store.imageView = slot.image.view;
        store.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        VkWriteDescriptorSet writes[3]{};
        writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[0].dstBinding = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[0].pImageInfo = &color;
        writes[1] = writes[0];
        writes[1].dstBinding = 1;
        writes[1].pImageInfo = &depth;
        writes[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[2].dstBinding = 2;
        writes[2].descriptorCount = 1;
        writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[2].pImageInfo = &store;
        vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, packLayout, 0, 3, writes);
        vkCmdDispatch(cmd, (slot.image.width + 7u) / 8u, (slot.image.height + 7u) / 8u, 1);
        VkImageMemoryBarrier back[3]{};
        back[0] = toSample[0];
        back[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        back[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        back[0].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        back[0].newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        back[1] = toSample[1];
        back[1].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        back[1].dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        back[1].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        back[1].newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        back[2].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        back[2].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        back[2].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        back[2].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        back[2].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        back[2].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        back[2].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        back[2].image = slot.image.image;
        back[2].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 3, back);
        slot.colorImage.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        slot.depthImage.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        ++packs;
        return true;
    }

    // Darkens the copy of a finished frame by its depth. Movies, loading
    // screens and menus have no scene, only an old one's depth.
    void addOcclusion(Target &source, Image &snap)
    {
        if (!ps2x::settings::get().ambientOcclusion || !occlusionPipeline || source.sceneTriangles < 300u ||
            !source.depthView || ps2x::remix::active())
            return;
        SceneView scene;
        {
            std::lock_guard<std::mutex> lock(g_sceneViewMutex);
            scene = g_sceneView;
        }
        if (scene.depth[1] <= 0.0f || scene.focal[0] == 0.0f || scene.focal[1] == 0.0f)
            return;
        // Twice the game's own resolution is enough for something this soft.
        const uint32_t fineness = std::min(source.scale, 2u);
        const uint32_t w = source.width * fineness, h = source.height * fineness;
        if (occlusionImage.image && (occlusionImage.width != w || occlusionImage.height != h))
        {
            Grave grave{};
            grave.coverage = occlusionImage;
            grave.owner = flight;
            graves.push_back(grave);
            occlusionImage = {};
        }
        if (!occlusionImage.image)
        {
            if (!createImage(w, h, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT, occlusionImage))
                return;
            occlusionImage.view = makeView(occlusionImage.image, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT);
        }
        const auto barrier = [](VkImage image, VkImageAspectFlags aspect, VkAccessFlags from, VkAccessFlags to, VkImageLayout before, VkImageLayout after)
        {
            VkImageMemoryBarrier out{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            out.srcAccessMask = from;
            out.dstAccessMask = to;
            out.oldLayout = before;
            out.newLayout = after;
            out.srcQueueFamilyIndex = out.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            out.image = image;
            out.subresourceRange = {aspect, 0, 1, 0, 1};
            return out;
        };
        constexpr VkPipelineStageFlags kDepthStages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        constexpr VkAccessFlags kShader = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        const VkImageMemoryBarrier before[3] = {
            barrier(source.depthImage.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                    VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL),
            barrier(snap.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, kShader, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_IMAGE_LAYOUT_GENERAL),
            barrier(occlusionImage.image, VK_IMAGE_ASPECT_COLOR_BIT, kShader, kShader, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL)};
        vkCmdPipelineBarrier(cmd,
                             kDepthStages | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 3, before);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, occlusionPipeline);
        const VkDescriptorImageInfo images[3] = {{sampler, source.depthView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                                 {VK_NULL_HANDLE, occlusionImage.view, VK_IMAGE_LAYOUT_GENERAL},
                                                 {VK_NULL_HANDLE, snap.view, VK_IMAGE_LAYOUT_GENERAL}};
        VkWriteDescriptorSet writes[3]{};
        for (uint32_t i = 0; i < 3u; ++i)
        {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = i == 0u ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[i].pImageInfo = &images[i];
        }
        vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, occlusionLayout, 0, 3, writes);
        static const bool s_view = std::getenv("PS2X_GS_OCCLUSION_VIEW") != nullptr; // testing: the occlusion alone
        OcclusionPC pc{{scene.focal[0], scene.focal[1]},
                       {scene.centre[0] - sceneOffset[0], scene.centre[1] - sceneOffset[1]},
                       {scene.depth[0], scene.depth[1]},
                       scene.nearest * 1.02f,
                       0.85f,
                       static_cast<int32_t>(source.scale),
                       static_cast<int32_t>(fineness),
                       0,
                       s_view ? 1 : 0};
        vkCmdPushConstants(cmd, occlusionLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        vkCmdDispatch(cmd, (w + 7u) / 8u, (h + 7u) / 8u, 1);
        const VkImageMemoryBarrier between = barrier(occlusionImage.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                                     VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &between);
        pc.pass = 1;
        vkCmdPushConstants(cmd, occlusionLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        vkCmdDispatch(cmd, (snap.width + 7u) / 8u, (snap.height + 7u) / 8u, 1);
        const VkImageMemoryBarrier after[2] = {
            barrier(source.depthImage.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_ACCESS_SHADER_READ_BIT,
                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL),
            barrier(snap.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT,
                    VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             kDepthStages | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 2, after);
    }

    bool unpackColor(Target &slot)
    {
        if (!slot.colorImage.view || !slot.image.view || !unpackPipeline)
            return false;
        if (!beginRecording())
            return false;
        endRaster();
        VkImageMemoryBarrier toStore{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        toStore.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        toStore.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        toStore.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        toStore.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        toStore.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toStore.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toStore.image = slot.colorImage.image;
        toStore.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &toStore);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, unpackPipeline);
        VkDescriptorImageInfo store{};
        store.sampler = sampler;
        store.imageView = slot.sampleView;
        store.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        VkDescriptorImageInfo color{};
        color.imageView = slot.colorImage.view;
        color.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        VkWriteDescriptorSet writes[2]{};
        writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[0].dstBinding = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[0].pImageInfo = &store;
        writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[1].dstBinding = 1;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[1].pImageInfo = &color;
        vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, unpackLayout, 0, 2, writes);
        vkCmdDispatch(cmd, (slot.colorImage.width + 7u) / 8u, (slot.colorImage.height + 7u) / 8u, 1);
        VkImageMemoryBarrier back{toStore};
        back.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        back.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        back.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        back.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &back);
        slot.colorImage.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ++unpacks;
        return true;
    }

    bool uploadDepthRows(Target &slot, const uint32_t *packed, uint32_t rows, int originY)
    {
        if (!slot.depthImage.image || rows == 0u)
            return true;
        std::vector<uint16_t> depth(static_cast<size_t>(slot.width) * rows);
        for (uint32_t i = 0; i < slot.width * rows; ++i)
            depth[i] = static_cast<uint16_t>(std::min(packed[i * 2u + 1u], 65535u));
        const uint32_t sc = slot.scale;
        if (sc != 1u && gpuUpscale)
            return uploadImage(slot.depthImage, slot.width, rows, depth.data(), slot.width * 2u,
                               VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, originY, VK_IMAGE_ASPECT_DEPTH_BIT, sc);
        if (sc != 1u)
            depth = upscaleRows(depth.data(), slot.width, rows, sc);
        return uploadImage(slot.depthImage, slot.width * sc, rows * sc, depth.data(), slot.width * sc * 2u,
                           VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, originY * static_cast<int>(sc), VK_IMAGE_ASPECT_DEPTH_BIT);
    }

    VkShaderModule moduleFrom(const uint32_t *words, size_t bytes)
    {
        VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        info.codeSize = bytes;
        info.pCode = words;
        VkShaderModule module = VK_NULL_HANDLE;
        if (failed(vkCreateShaderModule(device, &info, nullptr, &module), "shader"))
            return VK_NULL_HANDLE;
        return module;
    }

    bool createLayouts()
    {
        VkDescriptorSetLayoutBinding computeBindings[4]{};
        computeBindings[0].binding = 0;
        computeBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        computeBindings[0].descriptorCount = 1;
        computeBindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        computeBindings[1].binding = 1;
        computeBindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        computeBindings[1].descriptorCount = 1;
        computeBindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        computeBindings[2].binding = 2;
        computeBindings[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        computeBindings[2].descriptorCount = 1;
        computeBindings[2].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        VkDescriptorSetLayoutCreateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        setInfo.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        setInfo.bindingCount = 3;
        setInfo.pBindings = computeBindings;
        if (failed(vkCreateDescriptorSetLayout(device, &setInfo, nullptr, &computeSetLayout), "compute set"))
            return false;
        VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layout.setLayoutCount = 1;
        layout.pSetLayouts = &computeSetLayout;
        if (failed(vkCreatePipelineLayout(device, &layout, nullptr, &computeLayout), "compute layout"))
            return false;
        computeBindings[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
        computeBindings[3] = computeBindings[0];
        computeBindings[3].binding = 3;
        computeBindings[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        computeBindings[3].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        setInfo.bindingCount = 4;
        computeBindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        computeBindings[2].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        if (failed(vkCreateDescriptorSetLayout(device, &setInfo, nullptr, &rasterSetLayout), "raster set"))
            return false;
        layout.pSetLayouts = &rasterSetLayout;
        if (failed(vkCreatePipelineLayout(device, &layout, nullptr, &rasterLayout), "raster layout"))
            return false;

        VkDescriptorSetLayoutBinding presentBinding{};
        presentBinding.binding = 0;
        presentBinding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        presentBinding.descriptorCount = 1;
        presentBinding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        setInfo.bindingCount = 1;
        setInfo.pBindings = &presentBinding;
        if (failed(vkCreateDescriptorSetLayout(device, &setInfo, nullptr, &presentSetLayout), "present set"))
            return false;
        VkPushConstantRange range{};
        range.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        range.size = sizeof(PresentPC);
        layout.pSetLayouts = &presentSetLayout;
        layout.pushConstantRangeCount = 1;
        layout.pPushConstantRanges = &range;
        return !failed(vkCreatePipelineLayout(device, &layout, nullptr, &presentLayout), "present layout");
    }

    bool createPipelines()
    {
        VkShaderModule comp = moduleFrom(kGsVkComp, sizeof(kGsVkComp));
        if (!comp)
            return false;
        VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        stage.module = comp;
        stage.pName = "main";
        VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        info.stage = stage;
        info.layout = computeLayout;
        const VkResult created = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &computePipeline);
        vkDestroyShaderModule(device, comp, nullptr);
        if (failed(created, "compute pipeline"))
            return false;

        VkAttachmentDescription color{};
        color.format = VK_FORMAT_B8G8R8A8_UNORM;
        color.samples = VK_SAMPLE_COUNT_1_BIT;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &ref;
        VkSubpassDependency dep{};
        dep.srcSubpass = VK_SUBPASS_EXTERNAL;
        dep.dstSubpass = 0;
        dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        VkRenderPassCreateInfo pass{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        pass.attachmentCount = 1;
        pass.pAttachments = &color;
        pass.subpassCount = 1;
        pass.pSubpasses = &subpass;
        pass.dependencyCount = 1;
        pass.pDependencies = &dep;
        if (failed(vkCreateRenderPass(device, &pass, nullptr, &renderPass), "render pass"))
            return false;

        VkShaderModule vert = moduleFrom(kGsVkPresentVert, sizeof(kGsVkPresentVert));
        VkShaderModule frag = moduleFrom(kGsVkPresentFrag, sizeof(kGsVkPresentFrag));
        if (!vert || !frag)
            return false;
        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vert;
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = frag;
        stages[1].pName = "main";
        VkPipelineVertexInputStateCreateInfo vertex{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        viewport.viewportCount = 1;
        viewport.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        raster.polygonMode = VK_POLYGON_MODE_FILL;
        raster.cullMode = VK_CULL_MODE_NONE;
        raster.lineWidth = 1.f;
        VkPipelineMultisampleStateCreateInfo multi{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        multi.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState blend{};
        blend.colorWriteMask = 0xfu;
        VkPipelineColorBlendStateCreateInfo blending{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        blending.attachmentCount = 1;
        blending.pAttachments = &blend;
        VkDynamicState dynamics[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dynamic.dynamicStateCount = 2;
        dynamic.pDynamicStates = dynamics;
        VkGraphicsPipelineCreateInfo graphics{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        graphics.stageCount = 2;
        graphics.pStages = stages;
        graphics.pVertexInputState = &vertex;
        graphics.pInputAssemblyState = &assembly;
        graphics.pViewportState = &viewport;
        graphics.pRasterizationState = &raster;
        graphics.pMultisampleState = &multi;
        graphics.pColorBlendState = &blending;
        graphics.pDynamicState = &dynamic;
        graphics.layout = presentLayout;
        graphics.renderPass = renderPass;
        const VkResult pipe = vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &graphics, nullptr, &presentPipeline);
        vkDestroyShaderModule(device, vert, nullptr);
        vkDestroyShaderModule(device, frag, nullptr);
        if (failed(pipe, "present pipeline"))
            return false;

        VkAttachmentDescription attachments[2]{};
        attachments[0].format = VK_FORMAT_R8G8B8A8_UNORM;
        attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
        attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachments[0].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        attachments[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        attachments[1].format = VK_FORMAT_D16_UNORM;
        attachments[1].samples = VK_SAMPLE_COUNT_1_BIT;
        attachments[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        attachments[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachments[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachments[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        attachments[1].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        attachments[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        VkAttachmentReference coverageRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkAttachmentReference depthRef{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        VkSubpassDescription rasterSubpass{};
        rasterSubpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        rasterSubpass.colorAttachmentCount = 1;
        rasterSubpass.pColorAttachments = &coverageRef;
        rasterSubpass.pDepthStencilAttachment = &depthRef;
        const VkPipelineStageFlags depthStages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        VkSubpassDependency rasterDeps[3]{};
        rasterDeps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
        rasterDeps[0].dstSubpass = 0;
        rasterDeps[0].srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | depthStages;
        rasterDeps[0].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        rasterDeps[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        rasterDeps[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                       VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        rasterDeps[1].srcSubpass = 0;
        rasterDeps[1].dstSubpass = 0;
        rasterDeps[1].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | depthStages;
        rasterDeps[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
        rasterDeps[1].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        rasterDeps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        rasterDeps[1].dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;
        rasterDeps[2].srcSubpass = 0;
        rasterDeps[2].dstSubpass = VK_SUBPASS_EXTERNAL;
        rasterDeps[2].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        rasterDeps[2].dstStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        rasterDeps[2].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        rasterDeps[2].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        VkRenderPassCreateInfo rasterPassInfo{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        rasterPassInfo.attachmentCount = 2;
        rasterPassInfo.pAttachments = attachments;
        rasterPassInfo.subpassCount = 1;
        rasterPassInfo.pSubpasses = &rasterSubpass;
        rasterPassInfo.dependencyCount = 3;
        rasterPassInfo.pDependencies = rasterDeps;
        if (failed(vkCreateRenderPass(device, &rasterPassInfo, nullptr, &rasterPass), "raster pass"))
            return false;

        VkPipelineDepthStencilStateCreateInfo depthState{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        depthState.depthTestEnable = VK_TRUE;
        depthState.depthWriteEnable = VK_TRUE;
        depthState.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
        VkDynamicState rastDynamics[] = {
            VK_DYNAMIC_STATE_VIEWPORT,
            VK_DYNAMIC_STATE_SCISSOR,
            VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT,
            VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE_EXT,
            VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT,
        };
        dynamic.dynamicStateCount = 5;
        dynamic.pDynamicStates = rastDynamics;
        graphics.pDepthStencilState = &depthState;

        VkShaderModule rastVert = moduleFrom(kGsVkRastVert, sizeof(kGsVkRastVert));
        VkShaderModule rastFrag = moduleFrom(kGsVkRastFrag, sizeof(kGsVkRastFrag));
        VkShaderModule rastEarly = moduleFrom(kGsVkRastFragEarly, sizeof(kGsVkRastFragEarly));
        if (!rastVert || !rastFrag || !rastEarly)
            return false;
        stages[0].module = rastVert;
        stages[1].module = rastFrag;
        blend.colorWriteMask = 0;
        graphics.layout = rasterLayout;
        graphics.renderPass = rasterPass;
        const VkResult rastPipe = vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &graphics, nullptr, &rasterPipeline);
        stages[1].module = rastEarly;
        const VkResult earlyPipe = vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &graphics, nullptr, &rasterPipelineEarly);
        if (failed(rastPipe, "raster pipeline") || failed(earlyPipe, "early raster pipeline"))
            return false;
        VkShaderModule colorFrag = moduleFrom(kGsVkRastColor, sizeof(kGsVkRastColor));
        VkShaderModule colorEarly = moduleFrom(kGsVkRastColorEarly, sizeof(kGsVkRastColorEarly));
        if (!colorFrag || !colorEarly)
        {
            vkDestroyShaderModule(device, rastVert, nullptr);
            vkDestroyShaderModule(device, rastFrag, nullptr);
            vkDestroyShaderModule(device, rastEarly, nullptr);
            if (colorFrag)
                vkDestroyShaderModule(device, colorFrag, nullptr);
            if (colorEarly)
                vkDestroyShaderModule(device, colorEarly, nullptr);
            return false;
        }
        blend.colorWriteMask = 0xfu;
        stages[0].module = rastVert;
        stages[1].module = colorFrag;
        const VkResult colorPipe = vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &graphics, nullptr, &rasterColorPipeline);
        stages[1].module = colorEarly;
        const VkResult colorEarlyPipe = vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &graphics, nullptr, &rasterColorPipelineEarly);
        vkDestroyShaderModule(device, rastVert, nullptr);
        vkDestroyShaderModule(device, rastFrag, nullptr);
        vkDestroyShaderModule(device, rastEarly, nullptr);
        vkDestroyShaderModule(device, colorFrag, nullptr);
        vkDestroyShaderModule(device, colorEarly, nullptr);
        if (failed(colorPipe, "color pipeline") || failed(colorEarlyPipe, "early color pipeline"))
            return false;

        auto makeComputeLayout = [this](VkDescriptorSetLayout &setLayout, VkPipelineLayout &pipeLayout, const VkDescriptorSetLayoutBinding *bindings,
                                        uint32_t bindingCount) {
            VkDescriptorSetLayoutCreateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            setInfo.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
            setInfo.bindingCount = bindingCount;
            setInfo.pBindings = bindings;
            if (failed(vkCreateDescriptorSetLayout(device, &setInfo, nullptr, &setLayout), "pack set"))
                return false;
            VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            layout.setLayoutCount = 1;
            layout.pSetLayouts = &setLayout;
            return !failed(vkCreatePipelineLayout(device, &layout, nullptr, &pipeLayout), "pack layout");
        };
        VkDescriptorSetLayoutBinding packBindings[3]{};
        packBindings[0].binding = 0;
        packBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        packBindings[0].descriptorCount = 1;
        packBindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        packBindings[1] = packBindings[0];
        packBindings[1].binding = 1;
        packBindings[2].binding = 2;
        packBindings[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        packBindings[2].descriptorCount = 1;
        packBindings[2].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        VkDescriptorSetLayoutBinding unpackBindings[2]{};
        unpackBindings[0] = packBindings[0];
        unpackBindings[1].binding = 1;
        unpackBindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        unpackBindings[1].descriptorCount = 1;
        unpackBindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        if (!makeComputeLayout(packSetLayout, packLayout, packBindings, 3) ||
            !makeComputeLayout(unpackSetLayout, unpackLayout, unpackBindings, 2))
            return false;
        auto makeComputePipe = [this](const uint32_t *words, size_t bytes, VkPipelineLayout layout, VkPipeline &pipe, const char *label) {
            VkShaderModule module = moduleFrom(words, bytes);
            if (!module)
                return false;
            VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
            stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            stage.module = module;
            stage.pName = "main";
            VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            info.stage = stage;
            info.layout = layout;
            const VkResult created = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipe);
            vkDestroyShaderModule(device, module, nullptr);
            return !failed(created, label);
        };
        if (!makeComputePipe(kGsVkPack, sizeof(kGsVkPack), packLayout, packPipeline, "pack pipeline") ||
            !makeComputePipe(kGsVkUnpack, sizeof(kGsVkUnpack), unpackLayout, unpackPipeline, "unpack pipeline"))
            return false;
        {
            VkDescriptorSetLayoutBinding bindings[2]{};
            for (uint32_t i = 0; i < 2u; ++i)
            {
                bindings[i].binding = i;
                bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                bindings[i].descriptorCount = 1;
                bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            }
            VkDescriptorSetLayoutCreateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            setInfo.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
            setInfo.bindingCount = 2;
            setInfo.pBindings = bindings;
            VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(int32_t)};
            VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            layout.setLayoutCount = 1;
            layout.pSetLayouts = &resolveSetLayout;
            layout.pushConstantRangeCount = 1;
            layout.pPushConstantRanges = &range;
            // Without it targets stay native size.
            if (failed(vkCreateDescriptorSetLayout(device, &setInfo, nullptr, &resolveSetLayout), "resolve set") ||
                failed(vkCreatePipelineLayout(device, &layout, nullptr, &resolveLayout), "resolve layout") ||
                !makeComputePipe(kGsVkResolve, sizeof(kGsVkResolve), resolveLayout, resolvePipeline, "resolve pipeline"))
                resolvePipeline = VK_NULL_HANDLE;
            if (gsScale() != 1u)
                std::fprintf(stderr, "gs vulkan: internal resolution x%u%s\n", resolvePipeline ? gsScale() : 1u,
                             resolvePipeline ? "" : " (resolve pipeline failed, native)");
        }
        {
            VkDescriptorSetLayoutBinding bindings[3]{};
            for (uint32_t i = 0; i < 3u; ++i)
            {
                bindings[i].binding = i;
                bindings[i].descriptorType = i == 0u ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                bindings[i].descriptorCount = 1;
                bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            }
            VkDescriptorSetLayoutCreateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            setInfo.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
            setInfo.bindingCount = 3;
            setInfo.pBindings = bindings;
            VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(OcclusionPC)};
            VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            layout.setLayoutCount = 1;
            layout.pSetLayouts = &occlusionSetLayout;
            layout.pushConstantRangeCount = 1;
            layout.pPushConstantRanges = &range;
            // Without it the setting does nothing.
            if (failed(vkCreateDescriptorSetLayout(device, &setInfo, nullptr, &occlusionSetLayout), "occlusion set") ||
                failed(vkCreatePipelineLayout(device, &layout, nullptr, &occlusionLayout), "occlusion layout") ||
                !makeComputePipe(kGsVkOcclusion, sizeof(kGsVkOcclusion), occlusionLayout, occlusionPipeline, "occlusion pipeline"))
                occlusionPipeline = VK_NULL_HANDLE;
        }
        if (!createImage(kMaxTarget, kMaxTarget, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, rasterDummy))
            return false;
        rasterDummy.view = makeView(rasterDummy.image, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT);
        return rasterDummy.view != VK_NULL_HANDLE;
    }

#if defined(_WIN32)
    void showChild(bool show)
    {
        if (child)
            ShowWindow(child, show ? SW_SHOW : SW_HIDE);
    }

    void destroyChild()
    {
        if (child)
            DestroyWindow(child);
        child = nullptr;
    }

    VkExtent2D childSize() const
    {
        RECT rect{};
        GetClientRect(child, &rect);
        return {static_cast<uint32_t>(std::max(1L, rect.right - rect.left)), static_cast<uint32_t>(std::max(1L, rect.bottom - rect.top))};
    }

    bool createSurface()
    {
        VkWin32SurfaceCreateInfoKHR surfaceInfo{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
        surfaceInfo.hinstance = GetModuleHandleW(nullptr);
        surfaceInfo.hwnd = child;
        return !failed(vkCreateWin32SurfaceKHR(instance, &surfaceInfo, nullptr, &surface), "surface");
    }

    bool ensureChild(HWND parent)
    {
        RECT rect{};
        GetClientRect(parent, &rect);
        const int w = std::max(1L, rect.right - rect.left);
        const int h = std::max(1L, rect.bottom - rect.top);
        if (!child)
        {
            static bool registered = false;
            if (!registered)
            {
                WNDCLASSW wc{};
                wc.lpfnWndProc = DefWindowProcW;
                wc.hInstance = GetModuleHandleW(nullptr);
                wc.lpszClassName = L"PS2XVkChild";
                wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
                registered = RegisterClassW(&wc) != 0;
            }
            const LONG style = GetWindowLongW(parent, GWL_STYLE);
            SetWindowLongW(parent, GWL_STYLE, style | WS_CLIPCHILDREN | WS_CLIPSIBLINGS);
            child = CreateWindowExW(0, L"PS2XVkChild", L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, 0, 0, w, h, parent, nullptr,
                                    GetModuleHandleW(nullptr), nullptr);
            if (!child)
                return false;
        }
        else
        {
            MoveWindow(child, 0, 0, w, h, FALSE);
        }
        return true;
    }
#else
    void showChild(bool show)
    {
        if (!child || show == childShown)
            return;
        if (show)
            XMapWindow(display, child);
        else
            XUnmapWindow(display, child);
        XSync(display, 0);
        childShown = show;
    }

    void destroyChild()
    {
        if (child)
            XDestroyWindow(display, child);
        child = 0;
        childShown = false;
        if (display)
            XCloseDisplay(display);
        display = nullptr;
    }

    VkExtent2D childExtent{1u, 1u};
    VkExtent2D childSize() const { return childExtent; }

    bool createSurface()
    {
        VkXlibSurfaceCreateInfoKHR surfaceInfo{VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR};
        surfaceInfo.dpy = display;
        surfaceInfo.window = child;
        return !failed(vkCreateXlibSurfaceKHR(instance, &surfaceInfo, nullptr, &surface), "surface");
    }

    bool ensureChild(Window parent)
    {
        if (!display)
        {
            display = XOpenDisplay(nullptr);
            if (!display)
            {
                std::fprintf(stderr, "gs vulkan: no X display\n");
                return false;
            }
            // Xlib ends the program on any error, such as a window closing
            // while a frame is on its way to it.
            XSetErrorHandler([](Display *, XErrorEvent *event)
                             {
                static std::atomic<int> logged{0};
                if (logged.fetch_add(1) < 8)
                    std::fprintf(stderr, "x11: error %d on request %d.%d\n", event->error_code, event->request_code, event->minor_code);
                return 0; });
        }
        XWindowAttributes size{};
        if (!XGetWindowAttributes(display, parent, &size))
            return false;
        const VkExtent2D wanted{static_cast<uint32_t>(std::max(1, size.width)), static_cast<uint32_t>(std::max(1, size.height))};
        if (!child)
        {
            // It asks for no input, so all of that goes on to the host's window.
            XSetWindowAttributes attributes{};
            attributes.background_pixel = BlackPixel(display, DefaultScreen(display));
            child = XCreateWindow(display, parent, 0, 0, wanted.width, wanted.height, 0, CopyFromParent, InputOutput,
                                  nullptr, CWBackPixel, &attributes);
            XSync(display, 0);
            childExtent = wanted;
            return child != 0;
        }
        if (wanted.width != childExtent.width || wanted.height != childExtent.height)
        {
            XResizeWindow(display, child, wanted.width, wanted.height);
            XSync(display, 0);
            childExtent = wanted;
        }
        return true;
    }
#endif

    void destroySwapchain()
    {
        if (!device)
            return;
        vkDeviceWaitIdle(device);
        for (VkFramebuffer fb : frames)
            vkDestroyFramebuffer(device, fb, nullptr);
        for (VkImageView view : swapViews)
            vkDestroyImageView(device, view, nullptr);
        frames.clear();
        swapViews.clear();
        swapImages.clear();
        for (VkSemaphore sem : presentDone)
            vkDestroySemaphore(device, sem, nullptr);
        presentDone.clear();
        if (swapchain)
            vkDestroySwapchainKHR(device, swapchain, nullptr);
        swapchain = VK_NULL_HANDLE;
        if (surface)
            vkDestroySurfaceKHR(instance, surface, nullptr);
        surface = VK_NULL_HANDLE;
    }

    bool ensureSwapchain()
    {
        const auto [w, h] = childSize();
        if (swapchain && swapExtent.width == w && swapExtent.height == h)
            return true;
        destroySwapchain();
        if (!createSurface())
            return false;
        VkBool32 supported = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(physical, queueFamily, surface, &supported);
        if (!supported)
            return false;
        VkSurfaceCapabilitiesKHR caps{};
        vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps);
        uint32_t formatCount = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &formatCount, nullptr);
        std::vector<VkSurfaceFormatKHR> formats(formatCount);
        vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &formatCount, formats.data());
        VkSurfaceFormatKHR format = formats[0];
        for (const VkSurfaceFormatKHR &candidate : formats)
        {
            if (candidate.format == VK_FORMAT_B8G8R8A8_UNORM)
            {
                format = candidate;
                break;
            }
        }
        if (format.format != VK_FORMAT_B8G8R8A8_UNORM)
            return false;
        uint32_t modeCount = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &modeCount, nullptr);
        std::vector<VkPresentModeKHR> modes(modeCount);
        vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &modeCount, modes.data());
        VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
        for (VkPresentModeKHR candidate : modes)
        {
            if (candidate == VK_PRESENT_MODE_IMMEDIATE_KHR)
                mode = candidate;
        }
        if (mode == VK_PRESENT_MODE_FIFO_KHR)
        {
            for (VkPresentModeKHR candidate : modes)
            {
                if (candidate == VK_PRESENT_MODE_MAILBOX_KHR)
                    mode = candidate;
            }
        }
        swapExtent.width = std::clamp(w, caps.minImageExtent.width, caps.maxImageExtent.width);
        swapExtent.height = std::clamp(h, caps.minImageExtent.height, caps.maxImageExtent.height);
        uint32_t imageCount = caps.minImageCount + 1u;
        if (caps.maxImageCount > 0u)
            imageCount = std::min(imageCount, caps.maxImageCount);
        VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        info.surface = surface;
        info.minImageCount = imageCount;
        info.imageFormat = format.format;
        info.imageColorSpace = format.colorSpace;
        info.imageExtent = swapExtent;
        info.imageArrayLayers = 1;
        info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.preTransform = caps.currentTransform;
        info.presentMode = mode;
        info.clipped = VK_TRUE;
#if defined(_WIN32)
        // Never exclusive full screen: that hides the host's window, where the
        // options menu is (see the fullscreen setting in ps2_runtime.cpp).
        VkSurfaceFullScreenExclusiveInfoEXT shared{VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT};
        shared.fullScreenExclusive = VK_FULL_SCREEN_EXCLUSIVE_DISALLOWED_EXT;
        if (hasFullScreenExt)
            info.pNext = &shared;
#endif
        const VkCompositeAlphaFlagBitsKHR alphas[] = {
            VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
            VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        };
        VkResult swapResult = VK_ERROR_INITIALIZATION_FAILED;
        for (VkCompositeAlphaFlagBitsKHR alpha : alphas)
        {
            if ((caps.supportedCompositeAlpha & alpha) == 0)
                continue;
            info.compositeAlpha = alpha;
            swapResult = vkCreateSwapchainKHR(device, &info, nullptr, &swapchain);
            if (swapResult == VK_SUCCESS)
                break;
        }
        if (swapResult != VK_SUCCESS)
        {
            std::fprintf(stderr, "gs vulkan: swapchain failed (%d)\n", static_cast<int>(swapResult));
            return false;
        }
        uint32_t count = 0;
        vkGetSwapchainImagesKHR(device, swapchain, &count, nullptr);
        swapImages.resize(count);
        vkGetSwapchainImagesKHR(device, swapchain, &count, swapImages.data());
        swapViews.resize(count);
        frames.resize(count);
        for (uint32_t i = 0; i < count; ++i)
        {
            swapViews[i] = makeView(swapImages[i], format.format, VK_IMAGE_ASPECT_COLOR_BIT);
            VkFramebufferCreateInfo fb{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
            fb.renderPass = renderPass;
            fb.attachmentCount = 1;
            fb.pAttachments = &swapViews[i];
            fb.width = swapExtent.width;
            fb.height = swapExtent.height;
            fb.layers = 1;
            if (!swapViews[i] || failed(vkCreateFramebuffer(device, &fb, nullptr, &frames[i]), "framebuffer"))
                return false;
        }
        presentDone.resize(count);
        VkSemaphoreCreateInfo semInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        for (uint32_t i = 0; i < count; ++i)
        {
            if (failed(vkCreateSemaphore(device, &semInfo, nullptr, &presentDone[i]), "present semaphore"))
                return false;
        }
        std::fprintf(stderr, "gs vulkan: swapchain %ux%u\n", swapExtent.width, swapExtent.height);
        return true;
    }

    void endRaster()
    {
        flushBatch();
        if (!rasterOpen)
            return;
        vkCmdEndRenderPass(cmd);
        rasterOpen = false;
        rasterFbCurrent = VK_NULL_HANDLE;
        boundPipe = VK_NULL_HANDLE;
        viewportReady = false;
        hazard = false;
        hazardImage = VK_NULL_HANDLE;
    }

    void clearDepthAttachment(Target &target, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
    {
        flushBatch();
        if (!target.framebuffer || target.width == 0u || target.height == 0u || !beginRaster(target))
            return;
        x0 = std::min(x0, target.width - 1u);
        y0 = std::min(y0, target.height - 1u);
        x1 = std::min(std::max(x1, x0), target.width - 1u);
        y1 = std::min(std::max(y1, y0), target.height - 1u);
        const uint32_t sc = target.scale;
        VkViewport viewport{};
        viewport.width = static_cast<float>(target.width * sc);
        viewport.height = static_cast<float>(target.height * sc);
        viewport.maxDepth = 1.f;
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        VkRect2D scissor{};
        scissor.offset = {static_cast<int32_t>(x0 * sc), static_cast<int32_t>(y0 * sc)};
        scissor.extent = {(x1 - x0 + 1u) * sc, (y1 - y0 + 1u) * sc};
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        viewportReady = false;
        VkClearAttachment att{};
        att.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        att.clearValue.depthStencil.depth = 0.f;
        VkClearRect rect{};
        rect.rect = scissor;
        rect.layerCount = 1;
        vkCmdClearAttachments(cmd, 1, &att, 1, &rect);
    }

    bool beginRaster(Target &target)
    {
        if (!target.framebuffer)
            return false;
        if (batch.open && batch.target != &target)
            flushBatch();
        if (rasterOpen && rasterFbCurrent == target.framebuffer)
            return true;
        if (rasterOpen)
            endRaster();
        if (!beginRecording())
            return false;
        VkRenderPassBeginInfo pass{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        pass.renderPass = rasterPass;
        pass.framebuffer = target.framebuffer;
        pass.renderArea.extent = {target.width * target.scale, target.height * target.scale};
        vkCmdBeginRenderPass(cmd, &pass, VK_SUBPASS_CONTENTS_INLINE);
        rasterOpen = true;
        rasterFbCurrent = target.framebuffer;
        boundPipe = VK_NULL_HANDLE;
        viewportReady = false;
        return true;
    }

    static uint32_t texHashCode(const TexKey &key, uint32_t texa)
    {
        uint32_t h = key.tbp;
        h = h * 16777619u ^ static_cast<uint32_t>(key.paletteHash ^ (key.paletteHash >> 32));
        h = h * 16777619u ^ key.wh;
        h = h * 16777619u ^ (static_cast<uint32_t>(key.tbw) | (static_cast<uint32_t>(key.psm) << 16));
        h = h * 16777619u ^ (static_cast<uint32_t>(key.cpsm) | (static_cast<uint32_t>(key.csa) << 8) | (static_cast<uint32_t>(key.csm) << 16));
        h = h * 16777619u ^ texa;
        return h;
    }

    void rebuildTexHash()
    {
        for (TexHashEntry &entry : texHash)
            entry.used = false;
        for (uint32_t i = 0; i < kMaxTextures; ++i)
        {
            Texture &tex = textures[i];
            if (!tex.live || !tex.image.view)
                continue;
            uint32_t slot = texHashCode(tex.key, tex.texa) & (kTexHash - 1u);
            for (uint32_t n = 0; n < kTexHash; ++n)
            {
                if (!texHash[slot].used)
                {
                    texHash[slot].used = true;
                    texHash[slot].index = i;
                    texHash[slot].key = tex.key;
                    texHash[slot].texa = tex.texa;
                    break;
                }
                slot = (slot + 1u) & (kTexHash - 1u);
            }
        }
        texHashDirty = false;
    }

    Texture *cachedTexture(const TexKey &key, uint32_t texa)
    {
        if (texHashDirty)
            rebuildTexHash();
        uint32_t slot = texHashCode(key, texa) & (kTexHash - 1u);
        for (uint32_t n = 0; n < kTexHash; ++n)
        {
            const TexHashEntry &entry = texHash[slot];
            if (!entry.used)
                return nullptr;
            if (entry.key == key && entry.texa == texa)
            {
                Texture &tex = textures[entry.index];
                if (tex.live && tex.key == key && tex.texa == texa && tex.image.view)
                    return &tex;
                return nullptr;
            }
            slot = (slot + 1u) & (kTexHash - 1u);
        }
        return nullptr;
    }

    void writePrim(uint32_t index, const GpuCb &cb)
    {
        PrimVertex prim[3];
        for (uint32_t i = 0; i < 3u; ++i)
        {
            prim[i] = {cb.pos[i][0], cb.pos[i][1], cb.stq[i][0], cb.stq[i][1], cb.stq[i][2], cb.zf[i][0], cb.zf[i][1],
                       static_cast<uint32_t>(cb.col[i][0]) | (static_cast<uint32_t>(cb.col[i][1]) << 8) |
                           (static_cast<uint32_t>(cb.col[i][2]) << 16) | (static_cast<uint32_t>(cb.col[i][3]) << 24)};
        }
        std::memcpy(static_cast<uint8_t *>(uboMapped) + static_cast<size_t>(index) * kUboStride, prim, sizeof(prim));
    }

    static void expandSprite(const GpuCb &cb, GpuCb &a, GpuCb &b)
    {
        const float x0 = cb.pos[0][0];
        const float y0 = cb.pos[0][1];
        const float x1 = cb.pos[1][0];
        const float y1 = cb.pos[1][1];
        const float u0 = cb.stq[0][0];
        const float v0 = cb.stq[0][1];
        const float u1 = cb.stq[1][0];
        const float v1 = cb.stq[1][1];
        a = cb;
        b = cb;
        a.sprite = 0;
        b.sprite = 0;
        auto corner = [&](GpuCb &dst, int slot, float x, float y, float u, float v) {
            dst.pos[slot][0] = x;
            dst.pos[slot][1] = y;
            dst.pos[slot][2] = 0.f;
            dst.pos[slot][3] = 0.f;
            dst.col[slot][0] = cb.col[0][0];
            dst.col[slot][1] = cb.col[0][1];
            dst.col[slot][2] = cb.col[0][2];
            dst.col[slot][3] = cb.col[0][3];
            dst.stq[slot][0] = u;
            dst.stq[slot][1] = v;
            dst.stq[slot][2] = 1.f;
            dst.stq[slot][3] = 0.f;
            dst.zf[slot][0] = cb.zf[0][0];
            dst.zf[slot][1] = cb.zf[0][1];
            dst.zf[slot][2] = 0.f;
            dst.zf[slot][3] = 0.f;
        };
        corner(a, 0, x0, y0, u0, v0);
        corner(a, 1, x1, y0, u1, v0);
        corner(a, 2, x0, y1, u0, v1);
        corner(b, 0, x0, y1, u0, v1);
        corner(b, 1, x1, y0, u1, v0);
        corner(b, 2, x1, y1, u1, v1);
    }

    void flushBatch()
    {
        if (!batch.open)
            return;
        const DrawBatch saved = batch;
        batch.open = false;
        batch.count = 0;
        if (saved.count == 0u || !saved.target || !saved.view || saved.target->width == 0u || saved.target->height == 0u)
            return;
        const auto recordStart = std::chrono::steady_clock::now();
        if (!beginRaster(*saved.target))
            return;
        if (saved.pipeline != boundPipe)
        {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, saved.pipeline);
            boundPipe = saved.pipeline;
        }
        vkCmdSetDepthTestEnableEXT(cmd, saved.depthTest);
        vkCmdSetDepthWriteEnableEXT(cmd, saved.depthWrite);
        vkCmdSetDepthCompareOpEXT(cmd, saved.compare);
        const uint32_t sc = saved.target->scale;
        if (!viewportReady || viewportW != saved.target->width * sc || viewportH != saved.target->height * sc)
        {
            VkViewport viewport{};
            viewport.width = static_cast<float>(saved.target->width * sc);
            viewport.height = static_cast<float>(saved.target->height * sc);
            viewport.maxDepth = 1.f;
            vkCmdSetViewport(cmd, 0, 1, &viewport);
            viewportReady = true;
            viewportW = saved.target->width * sc;
            viewportH = saved.target->height * sc;
        }
        const uint32_t x0 = std::min(saved.sx0, saved.target->width - 1u);
        const uint32_t y0 = std::min(saved.sy0, saved.target->height - 1u);
        const uint32_t x1 = std::min(std::max(saved.sx1, x0), saved.target->width - 1u);
        const uint32_t y1 = std::min(std::max(saved.sy1, y0), saved.target->height - 1u);
        VkRect2D scissor{};
        scissor.offset = {static_cast<int32_t>(x0 * sc), static_cast<int32_t>(y0 * sc)};
        scissor.extent = {(x1 - x0 + 1u) * sc, (y1 - y0 + 1u) * sc};
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        VkDescriptorBufferInfo buf{};
        buf.buffer = ubo;
        buf.range = VK_WHOLE_SIZE;
        VkDescriptorBufferInfo shared{};
        shared.buffer = stateBuffer;
        shared.offset = static_cast<VkDeviceSize>(saved.first) * kStateStride;
        shared.range = kStateBytes;
        VkDescriptorImageInfo store{};
        store.imageView = saved.target->image.view;
        store.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        VkDescriptorImageInfo sample{};
        sample.sampler = sampler;
        sample.imageView = saved.view;
        sample.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkWriteDescriptorSet writes[4]{};
        writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[0].dstBinding = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        writes[0].pBufferInfo = &shared;
        writes[3] = writes[0];
        writes[3].dstBinding = 3;
        writes[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[3].pBufferInfo = &buf;
        writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[1].dstBinding = 1;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[1].pImageInfo = &store;
        writes[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[2].dstBinding = 2;
        writes[2].descriptorCount = 1;
        writes[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[2].pImageInfo = &sample;
        vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, rasterLayout, 0, 4, writes);
        vkCmdDraw(cmd, saved.count * 3u, 1, saved.first * 3u, 0);
        ++batches;
        recordNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - recordStart).count());
    }

    // True when no pixel of the triangle can fail the alpha test: most of the
    // game's world has a test, and textures without holes. Such a draw can
    // test and write depth before it is shaded.
    static bool alphaPasses(const GpuCb &cb, const Texture *texture)
    {
        if (cb.ate == 0u || cb.atst == 1u)
            return true;
        if (cb.atst != 5u && cb.atst != 6u)
            return false;
        const uint32_t needed = cb.aref + (cb.atst == 6u ? 1u : 0u);
        if (needed == 0u)
            return true;
        const uint32_t corners = cb.sprite != 0u ? 1u : 3u;
        uint32_t alpha = 255u;
        for (uint32_t i = 0; i < corners; ++i)
            alpha = std::min(alpha, static_cast<uint32_t>(cb.col[i][3]));
        if (cb.tme != 0u && cb.tcc != 0u)
        {
            if (!texture || cb.tcc != 1u)
                return false;
            const uint32_t lowest = texture->lowestAlpha;
            alpha = cb.tfx == 0u ? (lowest * alpha) >> 7 : cb.tfx == 2u ? lowest + alpha : lowest;
        }
        return alpha >= needed;
    }

    bool recordDraw(const GpuCb &cb, Target &target, Texture *texture, uint32_t groupsX, uint32_t groupsY,
                    uint32_t sx0, uint32_t sy0, uint32_t sx1, uint32_t sy1)
    {
        (void)groupsX;
        (void)groupsY;
        const bool fast = cb.abe == 0u && cb.fbmsk == 0u && cb.date == 0u && cb.ct24 == 0u && (cb.ate == 0u || cb.afail == 0u);
        // atst 1 is ALWAYS, so the alpha test cannot fail and early depth is safe.
        // A real alpha test can reject after the depth write, so those draws stay late.
        const bool alphaFree = alphaPasses(cb, texture);
        // PS2X_GS_VK_NOEARLY=1 keeps every depth test in the shader, against the
        // integer Z in the storage image (diagnostic).
        static const bool s_noEarly = []()
        {
            const char *value = std::getenv("PS2X_GS_VK_NOEARLY");
            return value && value[0] == '1';
        }();
        const bool early = !s_noEarly && alphaFree && cb.date == 0u && (cb.ztest == 2u || cb.ztest == 3u);
        static uint32_t histZ[4] = {};
        static uint32_t histAtst[8] = {};
        static uint32_t histAref[5] = {};
        static uint32_t histAte = 0, histDate = 0, histZwrite = 0, histAbe = 0, histN = 0;
        if (histN < 12000u)
        {
            histZ[cb.ztest & 3u]++;
            histAtst[cb.atst & 7u]++;
            histAref[cb.aref == 0u ? 0u : cb.aref == 1u ? 1u : cb.aref < 16u ? 2u : cb.aref < 128u ? 3u : 4u]++;
            histAte += cb.ate != 0u;
            histDate += cb.date != 0u;
            histZwrite += cb.zwrite != 0u;
            histAbe += cb.abe != 0u;
            if (++histN == 12000u)
            {
                std::fprintf(stderr,
                             "gs state n %u ztest %u %u %u %u atst %u %u %u %u %u %u %u %u aref %u %u %u %u %u ate %u date %u zwrite %u abe %u\n",
                             histN, histZ[0], histZ[1], histZ[2], histZ[3],
                             histAtst[0], histAtst[1], histAtst[2], histAtst[3], histAtst[4], histAtst[5], histAtst[6], histAtst[7],
                             histAref[0], histAref[1], histAref[2], histAref[3], histAref[4],
                             histAte, histDate, histZwrite, histAbe);
            }
        }
        if (early)
            ++earlyDraws;
        else if (fast)
            ++fastDraws;
        else
            ++slowDraws;
        const uint32_t nprim = cb.sprite != 0u ? 2u : 1u;
        // Constants go into the recording flight's slots. Starting the
        // recording later (in flushBatch) could switch flights after they were
        // written; the old flight's slots are then reused while this batch
        // still points at them, which drew random primitives.
        if (uboSlot >= kSubmitSlots && recording && !submitRecording())
            return false;
        if (!batch.open && !recording && !beginRecording())
            return false;
        if (uboSlot + nprim > kUboSlots)
        {
            flushBatch();
            if (!waitSubmitted())
                return false;
        }
        if (uboSlot + nprim > kUboSlots)
            return false;
        VkPipeline pipeline = early ? (fast ? rasterColorPipelineEarly : rasterPipelineEarly)
                                    : (fast ? rasterColorPipeline : rasterPipeline);
        VkCompareOp compare = VK_COMPARE_OP_ALWAYS;
        VkBool32 depthWrite = VK_FALSE;
        VkBool32 depthTest = VK_FALSE;
        if (early)
        {
            depthTest = VK_TRUE;
            depthWrite = cb.zwrite != 0u ? VK_TRUE : VK_FALSE;
            // Only what is surely hidden; the shader compares exactly.
            compare = VK_COMPARE_OP_GREATER_OR_EQUAL;
        }
        else if (cb.zwrite != 0u && cb.ztest != 0u)
        {
            depthTest = VK_TRUE;
            depthWrite = VK_TRUE;
        }
        const VkImageView view = texture && texture->image.view ? texture->image.view : white.view;
        GpuCb shared = cb;
        shared.sprite = 0u; // these two are in the corners already
        shared.iip = 0u;
        const bool same = batch.open && batch.target == &target && batch.view == view && batch.pipeline == pipeline &&
                          batch.depthTest == depthTest && batch.depthWrite == depthWrite && batch.compare == compare &&
                          batch.sx0 == sx0 && batch.sy0 == sy0 && batch.sx1 == sx1 && batch.sy1 == sy1 &&
                          std::memcmp(batchState, &shared.targetW, kStateBytes) == 0;
        if (batch.open && !same)
            flushBatch();
        target.colorAhead = false;
        target.storageAhead = true;
        if (cb.zwrite != 0u && cb.ztest != 0u)
            target.zWritten = true;
        if (!batch.open)
        {
            batch.open = true;
            batch.target = &target;
            batch.view = view;
            batch.pipeline = pipeline;
            batch.depthTest = depthTest;
            batch.depthWrite = depthWrite;
            batch.compare = compare;
            batch.sx0 = sx0;
            batch.sy0 = sy0;
            batch.sx1 = sx1;
            batch.sy1 = sy1;
            batch.first = flight * kUboSlots + uboSlot;
            batch.count = 0;
            batch.alphaFree = alphaFree;
            batch.early = early;
            std::memcpy(batchState, &shared.targetW, kStateBytes);
            std::memcpy(static_cast<uint8_t *>(stateMapped) + static_cast<size_t>(batch.first) * kStateStride, batchState, kStateBytes);
        }
        const uint32_t index = flight * kUboSlots + uboSlot;
        if (cb.sprite != 0u)
        {
            GpuCb a, b;
            expandSprite(cb, a, b);
            writePrim(index, a);
            writePrim(index + 1u, b);
        }
        else
            writePrim(index, cb);
        uboSlot += nprim;
        batch.count += nprim;
        return true;
    }

    // Overlay mode: copies the visible part of the target's colour image to
    // the host loop (GsGpuPostSnapshot).
    bool postOverlayFrame(Target &slot, uint32_t width, uint32_t height)
    {
        width = std::min(width, slot.colorImage.width);
        height = std::min(height, slot.colorImage.height);
        if (width == 0u || height == 0u)
            return false;
        endRaster();
        if (!waitSubmitted())
            return false;
        const VkDeviceSize bytes = static_cast<VkDeviceSize>(width) * height * 4u;
        if (overlayCap < bytes)
        {
            if (overlayBuf)
                vkDestroyBuffer(device, overlayBuf, nullptr);
            if (overlayMem)
                vkFreeMemory(device, overlayMem, nullptr);
            overlayBuf = VK_NULL_HANDLE;
            overlayMem = VK_NULL_HANDLE;
            overlayCap = 0;
            if (!createBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, overlayBuf, overlayMem))
                return false;
            overlayCap = bytes;
        }
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &begin);
        VkImageMemoryBarrier toCopy{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        toCopy.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        toCopy.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        toCopy.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        toCopy.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        toCopy.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toCopy.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toCopy.image = slot.colorImage.image;
        toCopy.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &toCopy);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {width, height, 1};
        vkCmdCopyImageToBuffer(cmd, slot.colorImage.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, overlayBuf, 1, &region);
        VkImageMemoryBarrier back{toCopy};
        back.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        back.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        back.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        back.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &back);
        vkEndCommandBuffer(cmd);
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        vkResetFences(device, 1, &fence);
        vkQueueSubmit(queue, 1, &submit, fence);
        submitted = true;
        waitSubmitted();
        void *mapped = nullptr;
        if (vkMapMemory(device, overlayMem, 0, bytes, 0, &mapped) != VK_SUCCESS || !mapped)
            return false;
        GsGpuPostSnapshot(static_cast<const uint8_t *>(mapped), width, height);
        vkUnmapMemory(device, overlayMem);
        return true;
    }

    void download(Target &slot, const GsGpuRaster::Ops &ops)
    {
        if (!slot.live || !slot.dirty || !ops.writePixel)
        {
            slot.dirty = false;
            return;
        }
        ++g_traceDownloads;
        if (gsProbe().trace)
        {
            static int shown = 0;
            if (shown < 20)
            {
                ++shown;
                std::fprintf(stderr, "gs trace download fbp %u present %u draw %llu\n", slot.fbp, g_probePresent,
                             static_cast<unsigned long long>(draws - g_probeDraw0));
            }
        }
        if (slot.colorAhead && !packStorage(slot))
            return;
        slot.colorAhead = false;
        if (!waitSubmitted())
            return;
        const VkDeviceSize bytes = static_cast<VkDeviceSize>(slot.width) * slot.height * 8u;
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &begin);
        const bool scaled = slot.scale != 1u && slot.native.image && resolvePipeline;
        if (scaled)
        {
            VkMemoryBarrier drawn{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            drawn.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            drawn.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &drawn, 0, nullptr, 0, nullptr);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, resolvePipeline);
            VkDescriptorImageInfo images[2]{};
            images[0].imageView = slot.image.view;
            images[0].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            images[1].imageView = slot.native.view;
            images[1].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            VkWriteDescriptorSet writes[2]{};
            for (uint32_t i = 0; i < 2u; ++i)
            {
                writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                writes[i].dstBinding = i;
                writes[i].descriptorCount = 1;
                writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                writes[i].pImageInfo = &images[i];
            }
            vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, resolveLayout, 0, 2, writes);
            const int32_t scale = static_cast<int32_t>(slot.scale);
            vkCmdPushConstants(cmd, resolveLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(scale), &scale);
            vkCmdDispatch(cmd, (slot.width + 7u) / 8u, (slot.height + 7u) / 8u, 1);
        }
        VkImageMemoryBarrier toSrc{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        toSrc.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        toSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        toSrc.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        toSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        toSrc.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toSrc.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toSrc.image = scaled ? slot.native.image : slot.image.image;
        toSrc.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        // The raster fragment shaders store into this image too.
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &toSrc);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {slot.width, slot.height, 1};
        vkCmdCopyImageToBuffer(cmd, toSrc.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, slot.staging, 1, &region);
        VkImageMemoryBarrier back{toSrc};
        back.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        back.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        back.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        back.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &back);
        vkEndCommandBuffer(cmd);
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        vkResetFences(device, 1, &fence);
        vkQueueSubmit(queue, 1, &submit, fence);
        submitted = true;
        waitSubmitted();
        void *mapped = nullptr;
        vkMapMemory(device, slot.stagingMemory, 0, bytes, 0, &mapped);
        const uint32_t colorBase = GSInternal::framePageBaseToBlock(slot.fbp);
        const uint32_t depthBase = GSInternal::framePageBaseToBlock(slot.zbp);
        const bool writeZ = slot.zWritten &&
                            (slot.zpsm == GS_PSM_Z32 || slot.zpsm == GS_PSM_Z24 || slot.zpsm == GS_PSM_Z16 || slot.zpsm == GS_PSM_Z16S);
        slot.zWritten = false;
        const int x0 = std::max(slot.dirtyX0, 0);
        const int y0 = std::max(slot.dirtyY0, 0);
        const int x1 = std::min(slot.dirtyX1, static_cast<int>(slot.width) - 1);
        const int y1 = std::min(slot.dirtyY1, static_cast<int>(slot.height) - 1);
        for (int y = y0; y <= y1; ++y)
        {
            const auto *row = reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(mapped) + static_cast<size_t>(y) * slot.width * 8u);
            for (int x = x0; x <= x1; ++x)
            {
                ops.writePixel(ops.user, slot.fpsm, colorBase, slot.fbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y), row[x * 2]);
                if (writeZ)
                    ops.writePixel(ops.user, slot.zpsm, depthBase, slot.fbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y), row[x * 2 + 1]);
            }
        }
        vkUnmapMemory(device, slot.stagingMemory);
        slot.dirty = false;
    }

    Target *findTarget(const GSContext &ctx, const GsGpuRaster::Ops &ops, bool create)
    {
        const uint32_t fbp = ctx.frame.fbp;
        const uint32_t fbw = ctx.frame.fbw;
        const uint32_t fpsm = ctx.frame.psm;
        const uint32_t zbp = ctx.zbuf.zbp;
        const uint32_t zpsm = ctx.zbuf.psm;
        uint32_t wantH = ctx.scissor.y1 + 1u;
        if (wantH < 32u || wantH > 512u)
            wantH = 448u;
        Target *slot = nullptr;
        for (Target &candidate : targets)
        {
            if (candidate.live && candidate.fbp == fbp && candidate.fbw == fbw && candidate.fpsm == fpsm &&
                candidate.zbp == zbp && candidate.zpsm == zpsm && candidate.height >= wantH)
            {
                slot = &candidate;
                break;
            }
        }
        if (!create)
            return slot;
        if (!slot)
        {
            slot = &targets[0];
            for (Target &candidate : targets)
            {
                if (!candidate.live || candidate.stamp < slot->stamp)
                    slot = &candidate;
            }
            static const bool s_traceTargets = []()
            {
                const char *value = std::getenv("PS2X_GS_VK_TRACE_TARGETS");
                return value && value[0] == '1';
            }();
            if (s_traceTargets)
                std::fprintf(stderr, "gs vulkan target new fbp %u fbw %u zbp %u zpsm %#x h %u evicts %s fbp %u zbp %u dirty %d\n", fbp, fbw,
                             zbp, zpsm, wantH, slot->live ? "live" : "free", slot->fbp, slot->zbp, slot->dirty ? 1 : 0);
            if (slot->live && slot->dirty)
                download(*slot, ops);
            if (slot->live)
                destroyTarget(*slot);
        }
        if (slot->live)
        {
            slot->stamp = ++clock;
            return slot;
        }
        if (slot->image.image)
            destroyTarget(*slot);
        const uint32_t width = fbw * 64u;
        if (width == 0u || width > kMaxTarget || !ops.readPixel)
            return nullptr;
        std::vector<uint32_t> pixels(static_cast<size_t>(width) * wantH * 2u, 0u);
        const uint32_t colorBase = GSInternal::framePageBaseToBlock(fbp);
        const uint32_t depthBase = GSInternal::framePageBaseToBlock(zbp);
        const bool readZ = zpsm == GS_PSM_Z32 || zpsm == GS_PSM_Z24 || zpsm == GS_PSM_Z16 || zpsm == GS_PSM_Z16S;
        for (uint32_t y = 0; y < wantH; ++y)
        {
            uint32_t *row = pixels.data() + static_cast<size_t>(y) * width * 2u;
            for (uint32_t x = 0; x < width; ++x)
            {
                row[x * 2u] = ops.readPixel(ops.user, fpsm, colorBase, fbw, x, y);
                row[x * 2u + 1u] = readZ ? ops.readPixel(ops.user, zpsm, depthBase, fbw, x, y) : 0u;
            }
        }
        const uint32_t sc = activeScale;
        const uint32_t gpuW = width * sc;
        const uint32_t gpuH = wantH * sc;
        Image native{};
        if (sc != 1u)
        {
            if (!createImage(width, wantH, VK_FORMAT_R32G32_UINT,
                             VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, native) ||
                !uploadImage(native, width, wantH, pixels.data(), width * 8u, VK_IMAGE_LAYOUT_GENERAL))
            {
                destroyImage(native);
                return nullptr;
            }
            native.view = makeView(native.image, VK_FORMAT_R32G32_UINT, VK_IMAGE_ASPECT_COLOR_BIT);
            pixels = upscaleRows(pixels.data(), width, wantH, sc, 2u);
        }
        Image image{};
        if (!createImage(gpuW, gpuH, VK_FORMAT_R32G32_UINT,
                         VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                         image))
        {
            destroyImage(native);
            return nullptr;
        }
        if (!uploadImage(image, gpuW, gpuH, pixels.data(), gpuW * 8u, VK_IMAGE_LAYOUT_GENERAL))
        {
            destroyImage(native);
            destroyImage(image);
            return nullptr;
        }
        image.view = makeView(image.image, VK_FORMAT_R32G32_UINT, VK_IMAGE_ASPECT_COLOR_BIT);
        VkImageView sample = makeView(image.image, VK_FORMAT_R32G32_UINT, VK_IMAGE_ASPECT_COLOR_BIT);
        const VkDeviceSize stagingBytes = static_cast<VkDeviceSize>(width) * wantH * 8u;
        VkBuffer staging = VK_NULL_HANDLE;
        VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
        if (!image.view || !sample || !takeStaging(stagingBytes, staging, stagingMemory))
        {
            if (sample)
                vkDestroyImageView(device, sample, nullptr);
            destroyImage(image);
            return nullptr;
        }
        Image depthImage{};
        if (!createImage(gpuW, gpuH, VK_FORMAT_D16_UNORM,
                         VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                         depthImage))
        {
            giveStaging(staging, stagingMemory, stagingBytes);
            vkDestroyImageView(device, sample, nullptr);
            destroyImage(image);
            return nullptr;
        }
        std::vector<uint16_t> depthPixels(static_cast<size_t>(gpuW) * gpuH);
        std::vector<uint8_t> rgba(static_cast<size_t>(gpuW) * gpuH * 4u);
        for (uint32_t i = 0; i < gpuW * gpuH; ++i)
        {
            depthPixels[i] = static_cast<uint16_t>(std::min(pixels[i * 2u + 1u], 65535u));
            const uint32_t color = pixels[i * 2u];
            rgba[i * 4u] = static_cast<uint8_t>(color & 255u);
            rgba[i * 4u + 1u] = static_cast<uint8_t>((color >> 8) & 255u);
            rgba[i * 4u + 2u] = static_cast<uint8_t>((color >> 16) & 255u);
            rgba[i * 4u + 3u] = static_cast<uint8_t>((color >> 24) & 255u);
        }
        if (!uploadImage(depthImage, gpuW, gpuH, depthPixels.data(), gpuW * 2u,
                         VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 0, VK_IMAGE_ASPECT_DEPTH_BIT))
        {
            giveStaging(staging, stagingMemory, stagingBytes);
            vkDestroyImageView(device, sample, nullptr);
            destroyImage(image);
            destroyImage(depthImage);
            return nullptr;
        }
        Image colorImage{};
        if (!createImage(gpuW, gpuH, VK_FORMAT_R8G8B8A8_UNORM,
                         VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                             VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                         colorImage) ||
            !uploadImage(colorImage, gpuW, gpuH, rgba.data(), gpuW * 4u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL))
        {
            giveStaging(staging, stagingMemory, stagingBytes);
            vkDestroyImageView(device, sample, nullptr);
            destroyImage(image);
            destroyImage(depthImage);
            destroyImage(colorImage);
            return nullptr;
        }
        colorImage.view = makeView(colorImage.image, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT);
        VkImageView depthView = makeView(depthImage.image, VK_FORMAT_D16_UNORM, VK_IMAGE_ASPECT_DEPTH_BIT);
        VkImageView attachments[2] = {colorImage.view, depthView};
        VkFramebufferCreateInfo fbInfo{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fbInfo.renderPass = rasterPass;
        fbInfo.attachmentCount = 2;
        fbInfo.pAttachments = attachments;
        fbInfo.width = gpuW;
        fbInfo.height = gpuH;
        fbInfo.layers = 1;
        VkFramebuffer framebuffer = VK_NULL_HANDLE;
        if (!colorImage.view || !depthView || failed(vkCreateFramebuffer(device, &fbInfo, nullptr, &framebuffer), "target framebuffer"))
        {
            if (depthView)
                vkDestroyImageView(device, depthView, nullptr);
            giveStaging(staging, stagingMemory, stagingBytes);
            vkDestroyImageView(device, sample, nullptr);
            destroyImage(image);
            destroyImage(depthImage);
            destroyImage(colorImage);
            return nullptr;
        }
        depthImage.view = VK_NULL_HANDLE;
        slot->live = true;
        slot->dirty = false;
        slot->colorAhead = false;
        slot->storageAhead = false;
        slot->zWritten = false;
        slot->fbp = fbp;
        slot->fbw = fbw;
        slot->fpsm = fpsm;
        slot->zbp = zbp;
        slot->zpsm = zpsm;
        slot->width = width;
        slot->height = wantH;
        slot->stamp = ++clock;
        slot->color = targetBlocks(fbp, fbw, fpsm, wantH);
        slot->depth = targetBlocks(zbp, fbw, zpsm, wantH);
        slot->image = image;
        slot->depthImage = depthImage;
        slot->colorImage = colorImage;
        slot->scale = sc;
        slot->native = native;
        slot->sampleView = sample;
        slot->depthView = depthView;
        slot->framebuffer = framebuffer;
        slot->staging = staging;
        slot->stagingMemory = stagingMemory;
        slot->stagingBytes = stagingBytes;
        return slot;
    }

    // Hash the local-memory blocks containing the texels. The loaded palette
    // has its own key because it can outlive or differ from its VRAM source.
    static uint64_t vramContent(const GsGpuRaster::Ops &ops, const GSTex0Reg &tex, uint32_t width, uint32_t height)
    {
        uint64_t lanes[4] = {0x9E3779B97F4A7C15ull, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0x27D4EB2F165667C5ull};
        const auto mixBytes = [&](size_t begin, size_t end)
        {
            begin = std::min<size_t>(begin, ops.vramSize);
            end = std::min<size_t>(end, ops.vramSize);
            const uint8_t *bytes = ops.vram + begin;
            const size_t words = (end - begin) / 8u;
            size_t i = 0;
            for (; i + 4u <= words; i += 4u)
            {
                for (size_t lane = 0; lane < 4u; ++lane)
                {
                    uint64_t w;
                    std::memcpy(&w, bytes + (i + lane) * 8u, 8u);
                    lanes[lane] = (lanes[lane] ^ w) * 0x100000001B3ull;
                    lanes[lane] ^= lanes[lane] >> 29;
                }
            }
            for (; i < words; ++i)
            {
                uint64_t w;
                std::memcpy(&w, bytes + i * 8u, 8u);
                lanes[0] = (lanes[0] ^ w) * 0x100000001B3ull;
            }
        };
        if (ops.vram == nullptr)
            return 0;

        // Pixels per block, and the byte address of a pixel, per format.
        uint32_t stepX = 8u;
        uint32_t stepY = 8u;
        uint32_t (*address)(uint32_t, uint32_t, uint32_t, uint32_t) = &GSPSMCT32::addrPSMCT32;
        uint32_t shift = 0u; // T4 addresses are in nibbles
        switch (tex.psm)
        {
        case GS_PSM_CT16:
            stepX = 16u;
            address = &GSPSMCT16::addrPSMCT16;
            break;
        case GS_PSM_CT16S:
            stepX = 16u;
            address = &GSPSMCT16::addrPSMCT16S;
            break;
        case GS_PSM_T8:
            stepX = 16u;
            stepY = 16u;
            address = &GSPSMT8::addrPSMT8;
            break;
        case GS_PSM_T4:
            stepX = 32u;
            stepY = 16u;
            address = &GSPSMT4::addrPSMT4;
            shift = 1u;
            break;
        default:
            break; // 32-bit layout: CT32/CT24 and the T8H/T4HL/T4HH formats
        }
        uint32_t blocks[1024];
        uint32_t count = 0u;
        bool overflow = false;
        for (uint32_t y = 0u; y < height && !overflow; y += stepY)
        {
            for (uint32_t x = 0u; x < width; x += stepX)
            {
                if (count == 1024u)
                {
                    overflow = true;
                    break;
                }
                blocks[count++] = (address(tex.tbp0, tex.tbw, x, y) >> shift) >> 8u;
            }
        }
        if (overflow)
        {
            // Too big to walk block by block; hash the whole span.
            const Range span = textureBlocks(tex, width, height);
            mixBytes(static_cast<size_t>(span.begin) * 256u, static_cast<size_t>(span.end) * 256u);
        }
        else
        {
            for (uint32_t i = 0u; i < count; ++i)
            {
                mixBytes(static_cast<size_t>(blocks[i]) * 256u, static_cast<size_t>(blocks[i]) * 256u + 256u);
            }
        }
        uint64_t h = lanes[0] ^ (lanes[1] * 0x9E3779B97F4A7C15ull) ^ (lanes[2] << 17 | lanes[2] >> 47) ^ (lanes[3] * 31u);
        h ^= h >> 33;
        h *= 0xFF51AFD7ED558CCDull;
        h ^= h >> 33;
        return h;
    }

    // A texture slot to (re)fill: a free one, else the least recently used
    // stale one, else the least recently used live one.
    Texture *takeTextureSlot()
    {
        Texture *oldestStale = nullptr;
        Texture *oldestLive = nullptr;
        for (Texture &candidate : textures)
        {
            if (!candidate.live && !candidate.stale)
                return &candidate;
            Texture *&oldest = candidate.stale ? oldestStale : oldestLive;
            if (oldest == nullptr || candidate.stamp < oldest->stamp)
                oldest = &candidate;
        }
        return oldestStale != nullptr ? oldestStale : oldestLive;
    }

    // The top-left width x height of a target's colour as a CT32 texture (black
    // below the target's end),
    // copied (or, at an internal scale, nearest-sampled) on the GPU. The
    // image is UNORM so it can be blitted, and sampled through a UINT view.
    Texture *copyTargetTexture(Target &target, const TexKey &key, uint32_t texa, Range blocks,
                               uint32_t width, uint32_t height)
    {
        // The copy made last time refreshes in place once the target is drawn again.
        Texture *previous = nullptr;
        for (Texture &cached : textures)
        {
            if (cached.live && cached.copiedFrom == &target && cached.key == key &&
                cached.texa == texa)
            {
                if (cached.copiedSerial == target.drawSerial)
                {
                    cached.stamp = ++texClock;
                    return &cached;
                }
                previous = &cached;
                break;
            }
        }
        flushBatch();
        if (target.storageAhead && !unpackColor(target))
            return nullptr;
        target.storageAhead = false;
        if (!target.colorImage.image || !beginRecording())
            return nullptr;
        endRaster();
        Texture *slot = previous != nullptr ? previous : takeTextureSlot();
        if (slot == nullptr)
            return nullptr;
        constexpr VkImageUsageFlags kUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        const bool reuse = slot->image.image && slot->image.view && slot->image.width == width &&
                           slot->image.height == height && slot->image.format == VK_FORMAT_R8G8B8A8_UNORM &&
                           slot->image.flags == VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        if (!reuse && slot->image.image)
            destroyTexture(*slot);
        Image image = reuse ? slot->image : Image{};
        if (!reuse)
        {
            if (!createImage(width, height, VK_FORMAT_R8G8B8A8_UNORM, kUsage, image, VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT))
                return nullptr;
            image.view = makeView(image.image, VK_FORMAT_R8G8B8A8_UINT, VK_IMAGE_ASPECT_COLOR_BIT);
            if (!image.view)
            {
                destroyImage(image);
                return nullptr;
            }
        }

        constexpr VkPipelineStageFlags kShaderStages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        const VkImageLayout colorLayout = target.colorImage.layout;
        VkImageMemoryBarrier toCopy[2]{};
        toCopy[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toCopy[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        toCopy[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        toCopy[0].oldLayout = colorLayout;
        toCopy[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        toCopy[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toCopy[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toCopy[0].image = target.colorImage.image;
        toCopy[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        toCopy[1] = toCopy[0];
        toCopy[1].srcAccessMask = image.layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_SHADER_READ_BIT;
        toCopy[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toCopy[1].oldLayout = image.layout;
        toCopy[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toCopy[1].image = image.image;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | kShaderStages, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 2, toCopy);
        const uint32_t sc = target.scale;
        const uint32_t rows = std::min(height, target.height);
        if (rows < height && !reuse)
        {
            const VkClearColorValue black{};
            const VkImageSubresourceRange whole{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(cmd, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &whole);
            VkMemoryBarrier cleared{};
            cleared.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
            cleared.srcAccessMask = cleared.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &cleared, 0, nullptr, 0, nullptr);
        }
        if (sc == 1u)
        {
            VkImageCopy region{};
            region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.extent = {width, rows, 1};
            vkCmdCopyImage(cmd, target.colorImage.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        }
        else
        {
            VkImageBlit region{};
            region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.srcOffsets[1] = {static_cast<int32_t>(width * sc), static_cast<int32_t>(rows * sc), 1};
            region.dstOffsets[1] = {static_cast<int32_t>(width), static_cast<int32_t>(rows), 1};
            vkCmdBlitImage(cmd, target.colorImage.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_NEAREST);
        }
        VkImageMemoryBarrier back[2]{toCopy[0], toCopy[1]};
        back[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        back[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        back[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        back[0].newLayout = colorLayout;
        back[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        back[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        back[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        back[1].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | kShaderStages,
                             0, 0, nullptr, 0, nullptr, 2, back);
        image.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        slot->live = true;
        slot->stale = false;
        slot->content = 0; // never revived by content: these bytes are not in local memory
        slot->key = key;
        slot->texa = texa;
        slot->stamp = ++texClock;
        slot->blocks = blocks;
        slot->image = image;
        slot->copiedFrom = &target;
        slot->lowestAlpha = 0;
        slot->copiedSerial = target.drawSerial;
        texHashDirty = true;
        return slot;
    }

    Texture *findTexture(const GSDrawState &state, const GsGpuRaster::Ops &ops, const Target &target)
    {
        const GSTex0Reg &tex = state.context.tex0;
        const uint32_t width = std::max<uint32_t>(state.textureWidth, 1u);
        const uint32_t height = std::max<uint32_t>(state.textureHeight, 1u);
        if (width > 1024u || height > 1024u || !ops.expandTexture)
            return nullptr;
        const Range blocks = textureBlocks(tex, width, height);
        // The two scene buffers occupy the same block range as the static
        // textures. Copying a frame back there replaces the texture with
        // whatever was just drawn, which is the speckled pillar and the
        // flickering materials. Sample the uploaded texture instead.
        const bool feedback = false;
        (void)target;
        const uint32_t texa = static_cast<uint32_t>(state.texa.ta0) |
                              (static_cast<uint32_t>(state.texa.ta1) << 8) |
                              (state.texa.aem ? 0x10000u : 0u);
        TexKey key{};
        key.tbp = tex.tbp0;
        key.paletteHash = textureUsesClut(tex.psm) ? paletteHash : 0;
        key.wh = width | (height << 16);
        key.tbw = tex.tbw;
        key.psm = tex.psm;
        key.cpsm = tex.cpsm;
        key.csa = tex.csa;
        key.csm = tex.csm;
        // Render to texture is the exception: a texture read with the same
        // format and width as a target drawn since its last write-back wants
        // those pixels (Kri draws Rau's shadow at block 10240 as CT32 and
        // samples it straight back). Write the target to local memory first.
        // Not for the 640-wide scene buffers: Kri samples them for full-screen
        // passes about 200 times a frame, and a readback each time costs most
        // of the frame rate.
        // They do matter for the draws that read the other scene buffer as a
        // picture: Kri's targeting beam adds the previous frame to this one,
        // and Kuzo in flight is blurred with it. Local memory has never seen
        // that frame, and shows whatever an earlier level left there. Copied
        // once a frame. The alpha byte, where textures live, comes along but
        // isn't read: a CT24 texture takes its alpha from TEXA (cb.tcc).
        for (Target &slot : targets)
        {
            if (&slot != &target && slot.live && slot.dirty && slot.image.image && slot.fbw >= 8u && slot.fbw == tex.tbw &&
                slot.fpsm == GS_PSM_CT24 && tex.psm == GS_PSM_CT24 && width <= slot.width &&
                tex.tbp0 == GSInternal::framePageBaseToBlock(slot.fbp))
            {
                if (Texture *copied = copyTargetTexture(slot, key, texa, blocks, width, height))
                    return copied;
            }
        }
        for (Target &slot : targets)
        {
            if (!slot.live || !slot.dirty || !slot.image.image || slot.fbw >= 8u || slot.fpsm != tex.psm ||
                slot.fbw != tex.tbw || !rangesOverlap(blocks, slot.color))
                continue;
            // A CT32 texture at the target's base is its pixels as they are:
            // copy them on the GPU. Reading the target back to local memory
            // waited for the GPU every frame (a quarter of the GS thread).
            if (tex.psm == GS_PSM_CT32 && tex.tbp0 == GSInternal::framePageBaseToBlock(slot.fbp) &&
                width <= slot.width && height <= slot.height)
            {
                if (Texture *copied = copyTargetTexture(slot, key, texa, blocks, width, height))
                    return copied;
            }
            flushBatch();
            download(slot, ops);
            for (Texture &cached : textures)
            {
                if (cached.live && rangesOverlap(slot.color, cached.blocks))
                {
                    cached.live = false;
                    cached.stale = true;
                    texHashDirty = true;
                }
            }
        }
        if (!feedback)
        {
            if (Texture *hit = cachedTexture(key, texa))
            {
                hit->stamp = ++texClock;
                return hit;
            }
        }
        const uint64_t content = vramContent(ops, tex, width, height);
        // The image depends on the bytes, not on where they were uploaded:
        // a stale copy with the same content and layout takes the new key.
        const auto sameLayout = [&](const TexKey &other)
        {
            return other.wh == key.wh && other.psm == key.psm && other.cpsm == key.cpsm &&
                   other.csa == key.csa && other.csm == key.csm && other.paletteHash == key.paletteHash;
        };
        // PS2X_GS_VK_NOREVIVE=1 always expands a fresh copy (bisecting).
        static const bool s_noRevive = []()
        {
            const char *value = std::getenv("PS2X_GS_VK_NOREVIVE");
            return value && value[0] == '1';
        }();
        for (Texture &candidate : textures)
        {
            if (s_noRevive)
                break;
            if (candidate.content != content || candidate.texa != texa || !candidate.image.view ||
                !sameLayout(candidate.key))
                continue;
            if (candidate.live)
            {
                ++g_traceTexLiveTwin;
                continue;
            }
            if (!candidate.stale)
                continue;
            ++g_traceTexRevive;
            candidate.live = true;
            candidate.stale = false;
            candidate.key = key;
            candidate.stamp = ++texClock;
            candidate.blocks = blocks;
            texHashDirty = true;
            return &candidate;
        }
        ++g_traceTexMiss;
        flushBatch();
        std::vector<uint32_t> pixels(static_cast<size_t>(width) * height);
        ops.expandTexture(ops.user, state, pixels.data(), width, height);
        if (tex.tbp0 == 5184u || tex.tbp0 == 2528u || tex.tbp0 == 1600u || tex.tbp0 == 11572u)
        {
            static uint32_t dumped[4] = {};
            static int dumpedN = 0;
            bool already = false;
            for (int n = 0; n < dumpedN; ++n)
                already = already || dumped[n] == tex.tbp0;
            if (!already && dumpedN < 4)
            {
                dumped[dumpedN++] = tex.tbp0;
                char path[96];
                std::snprintf(path, sizeof(path), "ps2_debug_dumps/frames/tex_%u.ppm", tex.tbp0);
                if (std::FILE *out = std::fopen(path, "wb"))
                {
                    std::fprintf(out, "P6\n%u %u\n255\n", width, height);
                    for (uint32_t p : pixels)
                    {
                        const unsigned char rgb[3] = {
                            static_cast<unsigned char>(p & 255u),
                            static_cast<unsigned char>((p >> 8) & 255u),
                            static_cast<unsigned char>((p >> 16) & 255u)};
                        std::fwrite(rgb, 1, 3, out);
                    }
                    std::fclose(out);
                }
            }
        }
        // An empty slot first, then the oldest stale copy, then the least
        // recently used live texture.
        Texture *slot = nullptr;
        Texture *oldestStale = nullptr;
        Texture *oldestLive = nullptr;
        for (Texture &candidate : textures)
        {
            if (!candidate.live && !candidate.stale)
            {
                slot = &candidate;
                break;
            }
            Texture *&oldest = candidate.stale ? oldestStale : oldestLive;
            if (oldest == nullptr || candidate.stamp < oldest->stamp)
                oldest = &candidate;
        }
        if (slot == nullptr)
            slot = oldestStale != nullptr ? oldestStale : oldestLive;
        static const bool s_noReuse = []()
        {
            const char *value = std::getenv("PS2X_GS_VK_NOREUSE");
            return value && value[0] == '1';
        }();
        const bool reuse = !s_noReuse && slot->image.image && slot->image.view && slot->image.width == width && slot->image.height == height;
        if (!reuse && slot->image.image)
            destroyTexture(*slot);
        Image image = reuse ? slot->image : Image{};
        if (!reuse && !createImage(width, height, VK_FORMAT_R8G8B8A8_UINT,
                                   VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, image))
            return nullptr;
        if (!uploadImage(image, width, height, pixels.data(), width * 4u, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL))
        {
            if (!reuse)
                destroyImage(image);
            return nullptr;
        }
        if (!reuse)
        {
            image.view = makeView(image.image, VK_FORMAT_R8G8B8A8_UINT, VK_IMAGE_ASPECT_COLOR_BIT);
            if (!image.view)
            {
                destroyImage(image);
                return nullptr;
            }
        }
        slot->live = !feedback;
        slot->stale = false;
        uint32_t lowest = 255u << 24;
        for (const uint32_t pixel : pixels)
            lowest = std::min(lowest, pixel & 0xFF000000u);
        slot->lowestAlpha = static_cast<uint8_t>(lowest >> 24);
        slot->copiedFrom = nullptr;
        slot->traced.reset();
        slot->content = content;
        slot->key = key;
        slot->texa = texa;
        slot->stamp = ++texClock;
        slot->blocks = blocks;
        slot->image = image;
        texHashDirty = true;
        return slot;
    }

    Texture *lastTexture = nullptr; // of the last submit()

    // What submit() resolved for the first triangle of a DrawTriangles run.
    struct Run
    {
        GpuCb cb{};
        Target *target = nullptr;
        Texture *texture = nullptr;
        uint32_t sx0 = 0, sy0 = 0, sx1 = 0, sy1 = 0;
        bool ready = false;
        bool scene = false;
    } run;

    // submit()'s triangle path with everything but the vertices known.
    bool drawRunTriangle(const GSDrawState &state, const GSVertex *v)
    {
        if (v[0].z > 16777215.0 || v[1].z > 16777215.0 || v[2].z > 16777215.0)
        {
            noteReject("z range");
            ++rejects;
            return false;
        }
        const float denom = (v[1].y - v[2].y) * (v[0].x - v[2].x) + (v[2].x - v[1].x) * (v[0].y - v[2].y);
        if (std::fabs(denom) < 0.001f)
            return true;
        const GSContext &ctx = state.context;
        const float ofx = static_cast<float>(ctx.xyoffset.ofx >> 4);
        const float ofy = static_cast<float>(ctx.xyoffset.ofy >> 4);
        GpuCb &cb = run.cb;
        for (uint32_t i = 0; i < 3u; ++i)
        {
            const GSVertex &src = state.prim.iip ? v[i] : v[2];
            cb.pos[i][0] = v[i].x - ofx;
            cb.pos[i][1] = v[i].y - ofy;
            cb.col[i][0] = static_cast<float>(src.r);
            cb.col[i][1] = static_cast<float>(src.g);
            cb.col[i][2] = static_cast<float>(src.b);
            cb.col[i][3] = static_cast<float>(src.a);
            if (state.prim.fst)
            {
                cb.stq[i][0] = static_cast<float>(v[i].u) / 16.0f;
                cb.stq[i][1] = static_cast<float>(v[i].v) / 16.0f;
                cb.stq[i][2] = 1.0f;
            }
            else
            {
                cb.stq[i][0] = v[i].s;
                cb.stq[i][1] = v[i].t;
                cb.stq[i][2] = v[i].q;
            }
            cb.zf[i][0] = static_cast<float>(v[i].z);
            cb.zf[i][1] = static_cast<float>(src.fog);
        }
        const float minFx = std::min(cb.pos[0][0], std::min(cb.pos[1][0], cb.pos[2][0]));
        const float maxFx = std::max(cb.pos[0][0], std::max(cb.pos[1][0], cb.pos[2][0]));
        const float minFy = std::min(cb.pos[0][1], std::min(cb.pos[1][1], cb.pos[2][1]));
        const float maxFy = std::max(cb.pos[0][1], std::max(cb.pos[1][1], cb.pos[2][1]));
        const int left = ctx.scissor.x0, right = ctx.scissor.x1, top = ctx.scissor.y0, bottom = ctx.scissor.y1;
        Target &target = *run.target;
        const int minX = std::max(std::clamp(static_cast<int>(std::floor(minFx)), left, right), 0);
        const int maxX = std::min(std::clamp(static_cast<int>(std::ceil(maxFx)), left, right), static_cast<int>(target.width) - 1);
        const int minY = std::max(std::clamp(static_cast<int>(std::floor(minFy)), top, bottom), 0);
        const int maxY = std::min(std::clamp(static_cast<int>(std::ceil(maxFy)), top, bottom), static_cast<int>(target.height) - 1);
        if (minX > maxX || minY > maxY)
            return true;
        cb.box[0] = static_cast<uint32_t>(minX);
        cb.box[1] = static_cast<uint32_t>(minY);
        cb.box[2] = static_cast<uint32_t>(maxX);
        cb.box[3] = static_cast<uint32_t>(maxY);
        if (this->batch.open && uboSlot < kSubmitSlots && alphaPasses(cb, run.texture) == this->batch.alphaFree)
        {
            // Same state as the triangle before: only its constants are new.
            writePrim(flight * kUboSlots + uboSlot, cb);
            ++uboSlot;
            ++this->batch.count;
            ++(this->batch.early ? earlyDraws : slowDraws);
        }
        else if (!recordDraw(cb, target, run.texture, 0u, 0u, run.sx0, run.sy0, run.sx1, run.sy1))
        {
            return false;
        }
        target.dirtyX0 = std::min(target.dirtyX0, minX);
        target.dirtyY0 = std::min(target.dirtyY0, minY);
        target.dirtyX1 = std::max(target.dirtyX1, maxX);
        target.dirtyY1 = std::max(target.dirtyY1, maxY);
        ++target.drawSerial;
        ++draws;
        target.sceneTriangles += run.scene;
        return true;
    }

    bool submit(const GSPrimitiveBatch &batch, const GsGpuRaster::Ops &ops)
    {
        const GSDrawState &state = batch.state;
        const GSContext &ctx = state.context;
        const uint8_t kind = state.prim.type;
        if (kind != GS_PRIM_SPRITE && kind != GS_PRIM_TRIANGLE && kind != GS_PRIM_TRISTRIP && kind != GS_PRIM_TRIFAN)
        {
            noteReject("primitive");
            return false;
        }
        if ((kind == GS_PRIM_SPRITE && batch.vertexCount < 2u) || (kind != GS_PRIM_SPRITE && batch.vertexCount < 3u))
            return false;
        if (ctx.frame.psm != GS_PSM_CT32 && ctx.frame.psm != GS_PSM_CT24)
        {
            noteReject("frame format");
            return false;
        }
        if (ctx.frame.fbw == 0u || ctx.frame.fbw * 64u > kMaxTarget)
        {
            noteReject("frame width");
            return false;
        }
        const bool usesZ = depthUsed(ctx);
        if (usesZ && ctx.zbuf.psm == GS_PSM_Z32)
        {
            noteReject("z32");
            return false;
        }
        if (usesZ && ctx.zbuf.psm != GS_PSM_Z16 && ctx.zbuf.psm != GS_PSM_Z16S && ctx.zbuf.psm != GS_PSM_Z24 && ctx.zbuf.psm != GS_PSM_Z32)
        {
            noteReject("z format");
            return false;
        }
        for (uint8_t i = 0; i < batch.vertexCount && i < 3u; ++i)
        {
            if (batch.vertices[i].z > 16777215.0)
            {
                noteReject("z range");
                return false;
            }
        }
        // PS2X_GS_VK_NOTEX=1 leaves textured draws to the CPU raster (bisecting).
        static const bool s_noTex = []()
        {
            const char *value = std::getenv("PS2X_GS_VK_NOTEX");
            return value && value[0] == '1';
        }();
        if (s_noTex && state.prim.tme)
            return false;
        if (const uint32_t wanted = resolvePipeline ? gsScale() : 1u; wanted != activeScale)
        {
            // The internal resolution changed: local memory gets every target's
            // pixels, and the targets come back at the new size as they are used.
            flushBatch();
            for (Target &slot : targets)
            {
                if (!slot.live)
                    continue;
                if (slot.dirty)
                    download(slot, ops);
                destroyTarget(slot);
            }
            activeScale = wanted;
        }
        Target *target = findTarget(ctx, ops, true);
        if (!target)
        {
            noteReject("target");
            return false;
        }
        if (!flushCpuStale(*target, ops))
            return false;
        Texture *texture = nullptr;
        lastTexture = nullptr;
        if (state.prim.tme)
        {
            texture = findTexture(state, ops, *target);
            lastTexture = texture;
            if (!texture || !texture->image.view)
            {
                noteReject("texture");
                return false;
            }
        }
        const int ofx = ctx.xyoffset.ofx >> 4;
        const int ofy = ctx.xyoffset.ofy >> 4;
        struct V
        {
            float x, y, r, g, b, a, s, t, q, z, fog;
        };
        V vert[6]{};
        bool fst = state.prim.fst;
        if (kind == GS_PRIM_SPRITE)
        {
            const GSVertex &v0 = batch.vertices[0];
            const GSVertex &v1 = batch.vertices[1];
            float x0 = static_cast<float>(static_cast<int>(v0.x) - ofx);
            float y0 = static_cast<float>(static_cast<int>(v0.y) - ofy);
            float x1 = static_cast<float>(static_cast<int>(v1.x) - ofx);
            float y1 = static_cast<float>(static_cast<int>(v1.y) - ofy);
            if (x0 > x1)
                std::swap(x0, x1);
            if (y0 > y1)
                std::swap(y0, y1);
            const float texW = static_cast<float>(std::max<uint32_t>(state.textureWidth, 1u));
            const float texH = static_cast<float>(std::max<uint32_t>(state.textureHeight, 1u));
            float u0 = 0, v0u = 0, u1 = 0, v1u = 0;
            if (state.prim.fst)
            {
                u0 = static_cast<float>(v0.u >> 4);
                v0u = static_cast<float>(v0.v >> 4);
                u1 = static_cast<float>(v1.u >> 4);
                v1u = static_cast<float>(v1.v >> 4);
            }
            else
            {
                const float q0 = std::fabs(v0.q) > 1.0e-8f ? v0.q : 1.0f;
                const float q1 = std::fabs(v1.q) > 1.0e-8f ? v1.q : 1.0f;
                u0 = (v0.s / q0) * texW;
                v0u = (v0.t / q0) * texH;
                u1 = (v1.s / q1) * texW;
                v1u = (v1.t / q1) * texH;
                fst = true;
            }
            vert[0] = {x0, y0, static_cast<float>(v1.r), static_cast<float>(v1.g), static_cast<float>(v1.b),
                       static_cast<float>(v1.a), u0, v0u, 1.f, static_cast<float>(v1.z), static_cast<float>(v1.fog)};
            vert[4] = {x1, y1, static_cast<float>(v1.r), static_cast<float>(v1.g), static_cast<float>(v1.b),
                       static_cast<float>(v1.a), u1, v1u, 1.f, static_cast<float>(v1.z), static_cast<float>(v1.fog)};
        }
        else
        {
            const GSVertex &flat = batch.vertices[2];
            const float denom = (batch.vertices[1].y - batch.vertices[2].y) * (batch.vertices[0].x - batch.vertices[2].x) +
                                (batch.vertices[2].x - batch.vertices[1].x) * (batch.vertices[0].y - batch.vertices[2].y);
            if (std::fabs(denom) < 0.001f)
                return true;
            for (uint32_t i = 0; i < 3u; ++i)
            {
                const GSVertex &src = state.prim.iip ? batch.vertices[i] : flat;
                float s = 0, t = 0, q = 1;
                if (state.prim.fst)
                {
                    s = static_cast<float>(batch.vertices[i].u) / 16.0f;
                    t = static_cast<float>(batch.vertices[i].v) / 16.0f;
                }
                else
                {
                    s = batch.vertices[i].s;
                    t = batch.vertices[i].t;
                    q = batch.vertices[i].q;
                }
                vert[i] = {batch.vertices[i].x - static_cast<float>(ofx), batch.vertices[i].y - static_cast<float>(ofy),
                           static_cast<float>(src.r), static_cast<float>(src.g), static_cast<float>(src.b),
                           static_cast<float>(src.a), s, t, q, static_cast<float>(batch.vertices[i].z),
                           static_cast<float>(state.prim.iip ? batch.vertices[i].fog : flat.fog)};
            }
        }
        int minX = 0, minY = 0, maxX = 0, maxY = 0;
        if (kind == GS_PRIM_SPRITE)
        {
            const int x1i = std::max(static_cast<int>(vert[4].x), static_cast<int>(vert[0].x) + 1);
            const int y1i = std::max(static_cast<int>(vert[4].y), static_cast<int>(vert[0].y) + 1);
            minX = std::max(static_cast<int>(vert[0].x), static_cast<int>(ctx.scissor.x0));
            minY = std::max(static_cast<int>(vert[0].y), static_cast<int>(ctx.scissor.y0));
            maxX = std::min(x1i - 1, static_cast<int>(ctx.scissor.x1));
            maxY = std::min(y1i - 1, static_cast<int>(ctx.scissor.y1));
        }
        else
        {
            const float minFx = std::min(vert[0].x, std::min(vert[1].x, vert[2].x));
            const float maxFx = std::max(vert[0].x, std::max(vert[1].x, vert[2].x));
            const float minFy = std::min(vert[0].y, std::min(vert[1].y, vert[2].y));
            const float maxFy = std::max(vert[0].y, std::max(vert[1].y, vert[2].y));
            minX = std::clamp(static_cast<int>(std::floor(minFx)), static_cast<int>(ctx.scissor.x0), static_cast<int>(ctx.scissor.x1));
            maxX = std::clamp(static_cast<int>(std::ceil(maxFx)), static_cast<int>(ctx.scissor.x0), static_cast<int>(ctx.scissor.x1));
            minY = std::clamp(static_cast<int>(std::floor(minFy)), static_cast<int>(ctx.scissor.y0), static_cast<int>(ctx.scissor.y1));
            maxY = std::clamp(static_cast<int>(std::ceil(maxFy)), static_cast<int>(ctx.scissor.y0), static_cast<int>(ctx.scissor.y1));
        }
        minX = std::max(minX, 0);
        minY = std::max(minY, 0);
        maxX = std::min(maxX, static_cast<int>(target->width) - 1);
        maxY = std::min(maxY, static_cast<int>(target->height) - 1);
        if (minX > maxX || minY > maxY)
            return true;

        if (gsProbe().count != 0 && g_probePresent == gsProbe().frame)
        {
            const GsProbe &probe = gsProbe();
            for (int n = 0; n < probe.count; ++n)
            {
                const float px = static_cast<float>(probe.x[n]) + 0.5f;
                const float py = static_cast<float>(probe.y[n]) + 0.5f;
                float w0 = 0.0f, w1 = 0.0f, w2 = 0.0f;
                bool inside = false;
                if (kind == GS_PRIM_SPRITE)
                {
                    inside = px >= vert[0].x && px < vert[4].x && py >= vert[0].y && py < vert[4].y;
                    w0 = 1.0f;
                }
                else
                {
                    const float d = (vert[1].y - vert[2].y) * (vert[0].x - vert[2].x) + (vert[2].x - vert[1].x) * (vert[0].y - vert[2].y);
                    w0 = ((vert[1].y - vert[2].y) * (px - vert[2].x) + (vert[2].x - vert[1].x) * (py - vert[2].y)) / d;
                    w1 = ((vert[2].y - vert[0].y) * (px - vert[2].x) + (vert[0].x - vert[2].x) * (py - vert[2].y)) / d;
                    w2 = 1.0f - w0 - w1;
                    inside = w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f;
                }
                if (!inside || px < static_cast<float>(ctx.scissor.x0) || px > static_cast<float>(ctx.scissor.x1) + 1.0f ||
                    py < static_cast<float>(ctx.scissor.y0) || py > static_cast<float>(ctx.scissor.y1) + 1.0f)
                    continue;
                const V &a0 = vert[0];
                const V &a1 = kind == GS_PRIM_SPRITE ? vert[4] : vert[1];
                const V &a2 = kind == GS_PRIM_SPRITE ? vert[4] : vert[2];
                const float z = a0.z * w0 + a1.z * w1 + a2.z * w2;
                std::fprintf(stderr,
                             "gs probe %d,%d draw %llu kind %u tme %u tbp %u psm %u cbp %u tw %u th %u tfx %u tcc %u z %.1f (%.0f %.0f %.0f) "
                             "zmsk %u ztst %u ate %u atst %u aref %u afail %u abe %u alpha %llx fbmsk %x iip %u fst %u "
                             "rgba %.0f %.0f %.0f %.0f st %.4f %.4f q %.5f xy %.1f,%.1f %.1f,%.1f %.1f,%.1f fbp %u\n",
                             probe.x[n], probe.y[n], static_cast<unsigned long long>(draws - g_probeDraw0), kind,
                             state.prim.tme ? 1u : 0u, ctx.tex0.tbp0, ctx.tex0.psm, ctx.tex0.cbp, state.textureWidth,
                             state.textureHeight, ctx.tex0.tfx, ctx.tex0.tcc, z, a0.z, a1.z, a2.z, ctx.zbuf.zmask ? 1u : 0u,
                             static_cast<uint32_t>((ctx.test >> 17) & 3u), static_cast<uint32_t>(ctx.test & 1u),
                             static_cast<uint32_t>((ctx.test >> 1) & 7u), static_cast<uint32_t>((ctx.test >> 4) & 0xFFu),
                             static_cast<uint32_t>((ctx.test >> 12) & 3u), state.prim.abe ? 1u : 0u,
                             static_cast<unsigned long long>(ctx.alpha), ctx.frame.fbmsk, state.prim.iip ? 1u : 0u,
                             state.prim.fst ? 1u : 0u, a0.r * w0 + a1.r * w1 + a2.r * w2, a0.g * w0 + a1.g * w1 + a2.g * w2,
                             a0.b * w0 + a1.b * w1 + a2.b * w2, a0.a * w0 + a1.a * w1 + a2.a * w2,
                             a0.s * w0 + a1.s * w1 + a2.s * w2, a0.t * w0 + a1.t * w1 + a2.t * w2,
                             a0.q * w0 + a1.q * w1 + a2.q * w2, a0.x, a0.y, a1.x, a1.y, a2.x, a2.y, ctx.frame.fbp);
            }
        }
        GpuCb cb{};
        const uint32_t vertCount = kind == GS_PRIM_SPRITE ? 1u : 3u;
        for (uint32_t i = 0; i < vertCount; ++i)
        {
            cb.pos[i][0] = vert[i].x;
            cb.pos[i][1] = vert[i].y;
            cb.col[i][0] = vert[i].r;
            cb.col[i][1] = vert[i].g;
            cb.col[i][2] = vert[i].b;
            cb.col[i][3] = vert[i].a;
            cb.stq[i][0] = vert[i].s;
            cb.stq[i][1] = vert[i].t;
            cb.stq[i][2] = vert[i].q;
            cb.zf[i][0] = vert[i].z;
            cb.zf[i][1] = vert[i].fog;
        }
        if (kind == GS_PRIM_SPRITE)
        {
            cb.pos[1][0] = vert[4].x;
            cb.pos[1][1] = vert[4].y;
            cb.stq[1][0] = vert[4].s;
            cb.stq[1][1] = vert[4].t;
        }
        cb.box[0] = static_cast<uint32_t>(minX);
        cb.box[1] = static_cast<uint32_t>(minY);
        cb.box[2] = static_cast<uint32_t>(maxX);
        cb.box[3] = static_cast<uint32_t>(maxY);
        cb.targetW = target->width;
        cb.targetH = target->height;
        cb.texW = std::max<uint32_t>(state.textureWidth, 1u);
        cb.texH = std::max<uint32_t>(state.textureHeight, 1u);
        cb.wrapU = static_cast<uint32_t>(ctx.clamp & 3u);
        cb.wrapV = static_cast<uint32_t>((ctx.clamp >> 2) & 3u);
        cb.minU = static_cast<uint32_t>((ctx.clamp >> 4) & 0x3FFu);
        cb.maxU = static_cast<uint32_t>((ctx.clamp >> 14) & 0x3FFu);
        cb.minV = static_cast<uint32_t>((ctx.clamp >> 24) & 0x3FFu);
        cb.maxV = static_cast<uint32_t>((ctx.clamp >> 34) & 0x3FFu);
        cb.tfx = ctx.tex0.tfx;
        cb.tcc = ctx.tex0.tcc;
        if (cb.tcc != 0u && texture && texture->copiedFrom != nullptr && ctx.tex0.psm == GS_PSM_CT24)
            cb.tcc = 2u | (static_cast<uint32_t>(state.texa.ta0) << 8) | (state.texa.aem ? 0x10000u : 0u);
        cb.abe = state.prim.abe ? 1u : 0u;
        cb.pabe = state.pabe ? 1u : 0u;
        cb.fge = state.prim.fge ? 1u : 0u;
        cb.fba = (ctx.fba & 1ull) != 0ull ? 1u : 0u;
        cb.asel = static_cast<uint32_t>(ctx.alpha & 3u);
        cb.bsel = static_cast<uint32_t>((ctx.alpha >> 2) & 3u);
        cb.csel = static_cast<uint32_t>((ctx.alpha >> 4) & 3u);
        cb.dsel = static_cast<uint32_t>((ctx.alpha >> 6) & 3u);
        cb.fix = static_cast<uint32_t>((ctx.alpha >> 32) & 0xFFu);
        cb.ztest = static_cast<uint32_t>((ctx.test >> 17) & 3u);
        cb.zwrite = ctx.zbuf.zmask ? 0u : 1u;
        cb.ate = static_cast<uint32_t>(ctx.test & 1u);
        cb.atst = static_cast<uint32_t>((ctx.test >> 1) & 7u);
        cb.aref = static_cast<uint32_t>((ctx.test >> 4) & 0xFFu);
        cb.afail = static_cast<uint32_t>((ctx.test >> 12) & 3u);
        cb.date = static_cast<uint32_t>((ctx.test >> 14) & 1u);
        cb.datm = static_cast<uint32_t>((ctx.test >> 15) & 1u);
        cb.linear = state.linearFilter ? 1u : 0u;
        cb.fst = fst ? 1u : 0u;
        cb.ct24 = ctx.frame.psm == GS_PSM_CT24 ? 1u : 0u;
        cb.fbmsk = ctx.frame.fbmsk;
        cb.fogR = state.fogR;
        cb.fogG = state.fogG;
        cb.fogB = state.fogB;
        cb.tme = state.prim.tme ? 1u : 0u;
        cb.sprite = kind == GS_PRIM_SPRITE ? 1u : 0u;
        cb.iip = state.prim.iip ? 1u : 0u;
        cb.scale = target->scale;
        if (target->fbp == sceneFbp && sceneTurned)
        {
            sceneTurned = false;
            target->sceneTriangles = 0u;
        }
        const bool scene = kind != GS_PRIM_SPRITE && state.prim.tme && !state.prim.fst && cb.zwrite != 0u && cb.ztest >= 2u &&
                           target->fbp == sceneFbp && !(texture && texture->copiedFrom);
        if (scene)
        {
            ++target->sceneTriangles;
            sceneOffset[0] = static_cast<float>(ofx);
            sceneOffset[1] = static_cast<float>(ofy);
            if (ps2x::settings::get().bumpMaps)
                cb.bump = kBumpPercent;
        }
        run.scene = scene;
        const uint32_t groupsX = (static_cast<uint32_t>(maxX - minX) + 8u) / 8u;
        const uint32_t groupsY = (static_cast<uint32_t>(maxY - minY) + 8u) / 8u;
        const uint32_t sx0 = std::min<uint32_t>(ctx.scissor.x0, target->width - 1u);
        const uint32_t sy0 = std::min<uint32_t>(ctx.scissor.y0, target->height - 1u);
        const uint32_t sx1 = std::min<uint32_t>(ctx.scissor.x1, target->width - 1u);
        const uint32_t sy1 = std::min<uint32_t>(ctx.scissor.y1, target->height - 1u);
        if (!recordDraw(cb, *target, texture, groupsX, groupsY, sx0, sy0, sx1, sy1))
            return false;
        run.cb = cb;
        run.target = target;
        run.texture = texture;
        run.sx0 = sx0;
        run.sy0 = sy0;
        run.sx1 = sx1;
        run.sy1 = sy1;
        run.ready = true;
        if (!target->dirty)
        {
            target->dirtyX0 = minX;
            target->dirtyY0 = minY;
            target->dirtyX1 = maxX;
            target->dirtyY1 = maxY;
        }
        else
        {
            target->dirtyX0 = std::min(target->dirtyX0, minX);
            target->dirtyY0 = std::min(target->dirtyY0, minY);
            target->dirtyX1 = std::max(target->dirtyX1, maxX);
            target->dirtyY1 = std::max(target->dirtyY1, maxY);
        }
        target->dirty = true;
        ++target->drawSerial;
        ++draws;
        // A palette that merely shares a block range with the frame is not a
        // write. Dropping it here re-expanded the texture from VRAM the frame
        // download had already overwritten, which is the speckled close-up.
        // A real CLUT or image upload still goes through InvalidateTextures.
        return true;
    }
};

std::unique_ptr<GsGpuRaster> CreateVulkanGsRaster()
{
    auto raster = std::unique_ptr<GsVkRaster>(new GsVkRaster());
    if (!raster->init())
        return nullptr;
    return raster;
}

#else

// No Vulkan renderer on this system.
void ps2xSetPresentAspectOverride(double) {}
void ps2xSetSceneView(float, float, float, float, float, float, float) {}

#endif
