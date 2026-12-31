#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"
#include "ps2_runtime_macros.h"
#include "games_database.h"
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
#include "ps2_debug_panel.h"
#include "ps2_options_menu.h"
#endif

#ifdef _DEBUG
#include "ps2_log.h"
#endif

void ps2xSetPresentAspectOverride(double aspect);   // gs_vk.cpp
void ps2xSetCsrFieldRead(bool active);              // ps2_memory.cpp
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_threaded_backend.h"
#include "runtime/ps2_remix.h"
#include "runtime/ps2_settings.h"
#include "runtime/ps2_input.h"
#include "runtime/ps2_prompts.h"
#include "runtime/ps2_launch.h"
#include "runtime/ps2_game_build.h"
#include "runtime/gs/gs_gpu.h"
#include <thread>

#include <iostream>
#include <string>
#include <filesystem>
#include <fstream>
#include <vector>
#include <exception>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cstdint>

extern int g_gsDirectDraw;
extern void ps2NoteVif1Origin(uint32_t ra);
// EeScheduler.cpp: vblank rate from the next vblank on.
void ps2xSetVBlankHz(double hz);
// gs_frontend.cpp: narrows screen-space sprites (z at the far plane) toward
// the centre of the screen by this factor (1 = off).
void gsSetHudSqueeze(float factor);
void ps2xSetSceneView(float focalX, float focalY, float centreX, float centreY, float c, float d, float nearest);

#if defined(__ANDROID__)
#include <android/log.h>
#include <unistd.h>
#include <thread>
#include <cstdio>
#include <cstring>
#endif

namespace
{
#if defined(__ANDROID__)
    int g_logcatPipeFds[2]{-1, -1};
    std::thread g_logcatThread;

    void stopLogcatRedirect()
    {
        std::fflush(stdout);
        std::fflush(stderr);
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        if (g_logcatPipeFds[1] >= 0)
        {
            close(g_logcatPipeFds[1]);
            g_logcatPipeFds[1] = -1;
        }
        if (g_logcatThread.joinable())
        {
            g_logcatThread.join();
        }
    }

    void redirectStdioToLogcat()
    {
        if (pipe(g_logcatPipeFds) != 0)
        {
            return;
        }

        setvbuf(stdout, nullptr, _IOLBF, 0);
        setvbuf(stderr, nullptr, _IONBF, 0);
        dup2(g_logcatPipeFds[1], STDOUT_FILENO);
        dup2(g_logcatPipeFds[1], STDERR_FILENO);

        g_logcatThread = std::thread([]()
                                     {
                                         FILE *reader = fdopen(g_logcatPipeFds[0], "r");
                                         if (!reader)
                                         {
                                             return;
                                         }
                                         char line[1024];
                                         while (fgets(line, sizeof(line), reader))
                                         {
                                             size_t len = std::strlen(line);
                                             if (len > 0 && line[len - 1] == '\n')
                                             {
                                                 line[len - 1] = '\0';
                                             }
                                             __android_log_write(ANDROID_LOG_INFO, "ps2x", line);
                                         }
                                         fclose(reader);
                                         g_logcatPipeFds[0] = -1;
                                     });
        if (std::atexit(stopLogcatRedirect) != 0)
        {
            close(STDOUT_FILENO);
            close(STDERR_FILENO);
            close(g_logcatPipeFds[1]);
            g_logcatPipeFds[1] = -1;
            if (g_logcatThread.joinable())
            {
                g_logcatThread.join();
            }
        }
    }
#endif

    void setupTerminateLogger() // to help on release build crashs
    {
        std::set_terminate([]()
                           {
                               std::cerr << "[terminate] unhandled exception" << std::endl;
                               const std::exception_ptr ep = std::current_exception();
                               if (ep)
                               {
                                   try
                                   {
                                       std::rethrow_exception(ep);
                                   }
                                   catch (const std::system_error &e)
                                   {
                                       std::cerr << "[terminate] std::system_error code=" << e.code().value()
                                                 << " category=" << e.code().category().name()
                                                 << " message=" << e.what() << std::endl;
                                   }
                                   catch (const std::exception &e)
                                   {
                                       std::cerr << "[terminate] std::exception: " << e.what() << std::endl;
                                   }
                                   catch (...)
                                   {
                                       std::cerr << "[terminate] non-std exception" << std::endl;
                                   }
                               }
                               std::abort(); });
    }

    std::string normalizeGameId(const std::string &folderName)
    {
        std::string result = folderName;

        size_t underscore = result.find('_');
        if (underscore != std::string::npos)
            result[underscore] = '-';

        size_t dot = result.find('.');
        if (dot != std::string::npos)
            result.erase(dot, 1);

        std::ranges::transform(result, result.begin(), [](unsigned char character)
                               { return static_cast<char>(std::toupper(character)); });

        return result;
    }

    // The Mark of Kri (SCUS-97140) debug shortcuts. ps2_main loops on
    // next = doLevel(level, previous), starting at level 7 (title and front end).
    namespace kri
    {
        constexpr uint32_t kShowBootSequence = 0x102bc8u;
        constexpr uint32_t kDoLevel = 0x1008d8u;
        constexpr uint32_t kGetPreLevelMovie = 0x104850u;
        constexpr uint32_t kSceneManagerGpOffset = 0xFFFFD0C0u; // -0x2F40($gp)
        constexpr uint32_t kLevelCount = 0x27u;
        constexpr uint32_t kLevelTableOffset = 0xF0u;
        constexpr uint32_t kLevelInfoSize = 0x68u;
        constexpr uint32_t kLevelNameOffset = 0x45u;

        constexpr uint32_t kGetLevelInfo = 0x21d738u;

        PS2Runtime::RecompiledFunction g_doLevel = nullptr;
        PS2Runtime::RecompiledFunction g_getLevelInfo = nullptr;
        int g_startLevel = -1;
        bool g_levelTablePrinted = false;

        uint8_t *guestPtr(uint8_t *rdram, uint32_t address)
        {
            return rdram + (address & (PS2_RAM_SIZE - 1u));
        }

        void printLevelTable(uint8_t *rdram, R5900Context *ctx)
        {
            const uint32_t sceneManager = *reinterpret_cast<uint32_t *>(guestPtr(rdram, GPR_U32(ctx, 28) + kSceneManagerGpOffset));
            if (sceneManager == 0u)
                return;
            bool anyName = false;
            for (uint32_t i = 0; i < kLevelCount; ++i)
            {
                const char *name = reinterpret_cast<const char *>(
                    guestPtr(rdram, sceneManager + kLevelTableOffset + i * kLevelInfoSize + kLevelNameOffset));
                anyName = anyName || name[0] != '\0';
            }
            if (!anyName)
                return;
            g_levelTablePrinted = true;
            for (uint32_t i = 0; i < kLevelCount; ++i)
            {
                const char *name = reinterpret_cast<const char *>(
                    guestPtr(rdram, sceneManager + kLevelTableOffset + i * kLevelInfoSize + kLevelNameOffset));
                std::cout << "[kri] level " << i << " = " << std::string(name, strnlen(name, 0x20)) << std::endl;
            }
        }

        void doLevelHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_startLevel >= 0)
            {
                std::cout << "[kri] PS2X_KRI_LEVEL: starting level " << g_startLevel
                          << " instead of " << static_cast<int32_t>(GPR_U32(ctx, 4)) << std::endl;
                SET_GPR_S32(ctx, 4, g_startLevel);
                g_startLevel = -1;
            }
            if (!g_levelTablePrinted)
                printLevelTable(rdram, ctx);
            std::cout << "[kri] doLevel level=" << static_cast<int32_t>(GPR_U32(ctx, 4))
                      << " previous=" << static_cast<int32_t>(GPR_U32(ctx, 5)) << std::endl;
            g_doLevel(rdram, ctx, runtime);
        }

        void getLevelInfoHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!g_levelTablePrinted)
                printLevelTable(rdram, ctx);
            g_getLevelInfo(rdram, ctx, runtime);
        }

        // EndFrame (0x101cd8) sets the frame time slice to recentVblanks * 1/60:
        // raw at 0x3DBA78, min(raw, 0.05) * timeScale(0x3DBDF4) at 0x3DBA70, and
        // counts the pause timer at 0x3DBDF8 down by the scaled slice unless it
        // holds the 99999 sentinel. Animation, NPCs, doors and the camera all
        // advance by that slice, so it is the one place the tick rate comes from.
        // PS2X_KRI_DT=host feeds it real elapsed time; PS2X_KRI_DT=<hz> feeds a
        // fixed 1/hz for comparing tick rates. The original still runs first;
        // the values are replaced only when it returned without suspending.
        constexpr uint32_t kEndFrame = 0x101cd8u;
        constexpr uint32_t kEndFrameResume1 = 0x101ce8u; // after engEndFrame
        constexpr uint32_t kEndFrameResume2 = 0x101cf0u; // after the second call
        constexpr uint32_t kFrameSliceAddr = 0x3DBA70u;
        constexpr uint32_t kFrameRawAddr = 0x3DBA78u;
        constexpr uint32_t kTimeScaleAddr = 0x3DBDF4u;
        constexpr uint32_t kPauseTimerAddr = 0x3DBDF8u;
        constexpr uint32_t kSliceCapGpOffset = 0xFFFF8014u;    // -0x7FEC($gp), 0.05
        constexpr uint32_t kTimerSentinelGpOffset = 0xFFFF8018u; // -0x7FE8($gp), 99999
        PS2Runtime::RecompiledFunction g_endFrame = nullptr;
        double g_fixedDt = 0.0; // 0 = host clock

        // Every texture loader takes a size's log2 as (int)(logf(n) / logf(2)).
        // The EE divider rounds to nearest; ps2_fdiv (inlined in the game code)
        // chops, so 8, 64 and 128 came out one power short and the lower half
        // of those textures repeated one row (title and combo text). Until the
        // game code is rebuilt with a rounding divide, powers of two get a log
        // whose chopped quotient is exact. PS2X_KRI_LOG2=0 turns it off.
        constexpr uint32_t kLogf = 0x377B28u;
        PS2Runtime::RecompiledFunction g_logf = nullptr;

        void logfHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            uint32_t bits = 0u;
            std::memcpy(&bits, &ctx->f[12], sizeof(bits));
            const int power = static_cast<int>(bits >> 23) - 127;
            if (ctx->pc != kLogf || (bits & 0x807FFFFFu) != 0u || power < 1 || power > 24)
            {
                g_logf(rdram, ctx, runtime);
                return;
            }
            // What the game's logf returns for 2^n: n * ln2_hi + n * ln2_lo, chopped.
            const volatile float n = static_cast<float>(power);
            const volatile float high = n * 6.9313812256e-01f;
            const volatile float low = n * 9.0580006145e-06f;
            float value = high + low;
            for (int i = 0; i < 4; ++i)
            {
                const volatile float quotient = value / 0.693147122859955f;
                if (quotient >= n)
                    break;
                value = std::nextafter(value, 1000.0f);
            }
            ctx->f[0] = value;
            ctx->pc = GPR_U32(ctx, 31);
        }

        // PS2X_KRI_FPS=<hz>: gameplay waits for one vblank per frame, so the
        // vblank rate is its frame rate cap. Movies count vblanks to pace
        // video and audio, so they keep 60 Hz while a movie player exists.
        constexpr uint32_t kMovieInit = 0x34a8d8u;
        constexpr uint32_t kMovieDestroy = 0x34a6a8u;
        PS2Runtime::RecompiledFunction g_movieInit = nullptr;
        PS2Runtime::RecompiledFunction g_movieDestroy = nullptr;
        bool g_replaceDt = false;  // EndFrame replaces the frame slice (PS2X_KRI_DT, default host clock)
        bool g_movieActive = false;

        float guestFloat(uint8_t *rdram, uint32_t address)
        {
            float value = 0.0f;
            std::memcpy(&value, guestPtr(rdram, address), sizeof(value));
            return value;
        }

        void setGuestFloat(uint8_t *rdram, uint32_t address, float value)
        {
            std::memcpy(guestPtr(rdram, address), &value, sizeof(value));
        }

        // PS2X_KRI_SNDCD_TRACE=1: 989snd CD reads. sysCDFile::Read goes through
        // these while sound streams; the IOP clears the busy word by SIF DMA.
        constexpr uint32_t kSndCdRead = 0x35cb50u;
        constexpr uint32_t kSndCdSync = 0x35cc10u;
        constexpr uint32_t kSndCdStatus = 0x3ECB80u;
        PS2Runtime::RecompiledFunction g_sndCdRead = nullptr;
        PS2Runtime::RecompiledFunction g_sndCdSync = nullptr;

        uint32_t guestWord(const uint8_t *rdram, uint32_t addr)
        {
            uint32_t value = 0u;
            std::memcpy(&value, rdram + addr, sizeof(value));
            return value;
        }

        void traceSndCd(const char *what, const uint8_t *rdram, const R5900Context *ctx)
        {
            static uint32_t count = 0u;
            std::fprintf(stderr, "[sndcd] %u %s a0=%x a1=%x a2=%x ra=%x status=%x,%x,%x,%x,%x pending=%x,%x,%x\n",
                         ++count, what, GPR_U32(ctx, 4), GPR_U32(ctx, 5), GPR_U32(ctx, 6), GPR_U32(ctx, 31),
                         guestWord(rdram, kSndCdStatus), guestWord(rdram, kSndCdStatus + 4u),
                         guestWord(rdram, kSndCdStatus + 8u), guestWord(rdram, kSndCdStatus + 12u),
                         guestWord(rdram, kSndCdStatus + 16u), guestWord(rdram, 0x3E9488u),
                         guestWord(rdram, 0x3E9490u), guestWord(rdram, 0x3E9494u));
        }

        void sndCdReadHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc == kSndCdRead)
                traceSndCd("read", rdram, ctx);
            g_sndCdRead(rdram, ctx, runtime);
        }

        void sndCdSyncHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // Sync(1) is a poll, called thousands of times; only blocking waits.
            const bool blocking = ctx->pc == kSndCdSync && GPR_U32(ctx, 4) == 0u;
            if (blocking)
                traceSndCd("sync", rdram, ctx);
            g_sndCdSync(rdram, ctx, runtime);
            if (blocking && ctx->pc == GPR_U32(ctx, 31))
                std::fprintf(stderr, "[sndcd]   sync -> %d\n", static_cast<int>(GPR_U32(ctx, 2)));
        }

        // Widescreen: tCamera::Build (0x3506e0) makes the screen matrix from
        // the focal length (+0x00) times an X scale (+0x28) and a Y scale
        // (+0x2C), and the culling matrix from a 700x600 clip window
        // (+0x30, +0x34). For a display aspect A wider than 4:3, the X scale
        // shrinks by (4/3)/A, so the same 512 pixels show a wider view that
        // the presenter stretches back to A, and the clip window widens by
        // as much so nothing at the new edges is culled. Both are restored
        // afterwards: only the matrices see the change.
        constexpr uint32_t kCameraBuild = 0x3506e0u;
        constexpr uint32_t kCameraScaleX = 0x28u;
        constexpr uint32_t kCameraClipW = 0x30u;
        constexpr uint32_t kModelCullMatrix = 0x210u;
        constexpr uint32_t kCameraBuildResume[] = {0x350854u, 0x350a94u, 0x350b5cu, 0x350d78u};
        PS2Runtime::RecompiledFunction g_cameraBuild = nullptr;
        float g_wideScale = 1.0f; // (4/3) / display aspect, 1 at 4:3; refreshed per camera build

        float currentWideScale()
        {
            const double aspect = ps2x::settings::get().aspect;
            return aspect > 4.0 / 3.0 + 0.01 ? static_cast<float>((4.0 / 3.0) / aspect) : 1.0f;
        }

        bool needsCamera() { return ps2x::remix::active() || ps2x::settings::get().ambientOcclusion; }

        // Ambient occlusion needs to know what depth means. Ray tracing puts the frame's triangles back where they were in the
        // level: Build's screen matrix (0x350db8..0x350fec), as its parts.
        void traceCamera(uint8_t *rdram, uint32_t camera)
        {
            if (!needsCamera())
                return;
            const auto field = [&](uint32_t offset) { return guestFloat(rdram, camera + offset); };
            ps2x::remix::Camera to;
            const float focal = field(0x00u);
            to.scale[0] = focal * field(kCameraScaleX) * g_wideScale;
            to.scale[1] = focal * field(0x2Cu);
            to.centre[0] = field(0x20u);
            to.centre[1] = field(0x24u);
            to.nearest = field(0x10u);
            to.farthest = field(0x14u);
            const float range = to.farthest - to.nearest, atFar = field(0x18u), atNear = field(0x1Cu);
            to.depthC = (atFar * to.farthest - atNear * to.nearest) / range;
            to.depthD = to.farthest * to.nearest * (atNear - atFar) / range;
            for (uint32_t i = 0; i < 16u; ++i)
                to.toWorld[i] = field(0xD0u + i * 4u);
            to.valid = range > 0.0f && to.scale[0] != 0.0f && to.scale[1] != 0.0f && to.depthD != 0.0f;
            // Sky and shadows have cameras of their own, with depths beyond the scene's.
            if (to.valid && to.depthD > 2000.0f)
                ps2xSetSceneView(to.scale[0], to.scale[1], to.centre[0], to.centre[1], to.depthC, to.depthD, to.nearest);
            if (ps2x::remix::active())
                ps2x::remix::setCamera(to);
        }

        void cameraBuildHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // The aspect can change in the options menu: follow it per frame.
            g_wideScale = currentWideScale();
            gsSetHudSqueeze(g_wideScale);
            if (g_wideScale == 1.0f && !needsCamera())
            {
                g_cameraBuild(rdram, ctx, runtime);
                return;
            }
            // Build keeps this in s0 and its return address at sp+0xE0
            // across its sqrt and matrix inverse calls. Either can yield.
            const bool entering = ctx->pc == kCameraBuild;
            const uint32_t camera = entering ? GPR_U32(ctx, 4) : GPR_U32(ctx, 16);
            const uint32_t ra = entering ? GPR_U32(ctx, 31) : READ32(GPR_U32(ctx, 29) + 0xE0u);
            const float scaleX = guestFloat(rdram, camera + kCameraScaleX);
            const float clipW = guestFloat(rdram, camera + kCameraClipW);
            setGuestFloat(rdram, camera + kCameraScaleX, scaleX * g_wideScale);
            setGuestFloat(rdram, camera + kCameraClipW, clipW / g_wideScale);
            g_cameraBuild(rdram, ctx, runtime);
            setGuestFloat(rdram, camera + kCameraScaleX, scaleX);
            setGuestFloat(rdram, camera + kCameraClipW, clipW);
            if (ctx->pc != ra)
                return;
            traceCamera(rdram, camera);
            if (g_wideScale == 1.0f)
                return;

            // draw3 tests bounds with a separate world-to-clip matrix. Build
            // derives it from half the viewport width (0x3513e8), independently
            // of clipW. Scale clip-space X, including the translation term.
            for (uint32_t column = 0; column < 4; ++column)
            {
                const uint32_t x = camera + kModelCullMatrix + column * 16u;
                setGuestFloat(rdram, x, guestFloat(rdram, x) * g_wideScale);
            }
        }

        // Modern camera (options menu): the right stick or mouse orbits the
        // camera around the player. Camera::update (0x105f58) runs the current
        // mode, moves the camera (+0x2B0) and look point (+0x290) toward the
        // mode's targets (+0x2A0, +0x280) and hands both to
        // updateEnvironmentCollisions (0x106b90; a1 = new position, look point
        // 0x10 after it). The orbit replaces both there, so walls, shake and
        // everything after stay the game's. It starts at the first input, from
        // wherever the camera is, and only in the follow (11) and lock-on (7)
        // modes: story, look, bow, wall and roof cameras are untouched.
        constexpr uint32_t kCameraCollide = 0x106b90u;
        PS2Runtime::RecompiledFunction g_cameraCollide = nullptr;

        struct Orbit
        {
            bool active = false;
            bool recentering = false;
            float yaw = 0.0f;
            float pitch = 0.0f;
            float distance = 0.0f;
            float reach = 1.0f;        // part of the distance the level leaves free
            float offset[3] = {};      // look point minus pivot, fades out
            float headHeight = 2.6f;   // learned from the follow camera
            float followDistance = 6.4f;
            float walking = 0.0f;      // seconds of walking without camera input
        } g_orbit;

        // How much of the way from one point to another is clear of the level's
        // collision geometry, 0..1. This is the game's own segment test
        // (EnvironmentCollisionManager::Test, 0x2bf838; result: hit point at
        // +0, hit flag at +0x10), which takes about 6 units at a time.
        float clearPath(uint8_t *rdram, R5900Context *call, PS2Runtime *runtime, const float *from, const float *to)
        {
            constexpr uint32_t kSegmentTest = 0x2bf838u;
            constexpr uint32_t kCollisionManager = 0x3DA524u; // evcollis_getBase
            constexpr uint32_t kReturned = kCameraCollide;    // only marks the return
            const uint32_t frame = (GPR_U32(call, 29) - 0x200u) & ~0xFu;
            const uint32_t input = frame + 0x100u;
            const uint32_t result = frame + 0x140u;
            float d[3];
            for (uint32_t i = 0; i < 3u; ++i)
                d[i] = to[i] - from[i];
            const float length = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            if (!(length > 0.01f) || length > 60.0f)
                return 1.0f;
            const int parts = static_cast<int>(std::ceil(length / 6.0f));
            // The test runs a VU0 program: it has to use the thread's own
            // context, and what it leaves in VU0 stays. The rest is put back.
            struct Restore
            {
                R5900Context *context;
                R5900Context saved;
                ~Restore()
                {
                    std::memcpy(context->r, saved.r, sizeof(saved.r));
                    std::memcpy(context->f, saved.f, sizeof(saved.f));
                    context->pc = saved.pc;
                    context->hi = saved.hi;
                    context->lo = saved.lo;
                    context->hi1 = saved.hi1;
                    context->lo1 = saved.lo1;
                    context->sa = saved.sa;
                    context->fcr31 = saved.fcr31;
                    context->in_delay_slot = saved.in_delay_slot;
                    context->branch_pc = saved.branch_pc;
                }
            } restore{call, *call};
            for (int part = 0; part < parts; ++part)
            {
                for (uint32_t end = 0; end < 2u; ++end)
                {
                    const float t = static_cast<float>(part + static_cast<int>(end)) / static_cast<float>(parts);
                    for (uint32_t i = 0; i < 3u; ++i)
                        setGuestFloat(rdram, input + end * 16u + i * 4u, from[i] + d[i] * t);
                    setGuestFloat(rdram, input + end * 16u + 12u, 1.0f);
                }
                const uint32_t flags = 1u;
                std::memcpy(guestPtr(rdram, input + 0x20u), &flags, sizeof(flags));
                SET_GPR_U32(call, 4, kCollisionManager);
                SET_GPR_U32(call, 5, input);
                SET_GPR_U32(call, 6, result);
                SET_GPR_U32(call, 29, frame);
                SET_GPR_U32(call, 31, kReturned);
                call->pc = kSegmentTest;
                // A due checkpoint unwinds to here with the pc to go on from.
                // The switch itself waits until the camera update returns.
                int steps = 0;
                while (call->pc != kReturned && ++steps < 20000)
                {
                    const PS2Runtime::RecompiledFunction next = runtime->lookupFunction(call->pc);
                    if (!next || runtime->isStopRequested())
                        return 1.0f;
                    next(rdram, call, runtime);
                }
                if (call->pc != kReturned)
                    return 1.0f;
                static const bool log = std::getenv("PS2X_KRI_CAM_LOG") != nullptr;
                static uint32_t tests = 0;
                if (log && (++tests % 40u) == 0u)
                    std::fprintf(stderr, "[camtest] base %x %x n %x sp %x steps %d v0 %x from %.2f %.2f %.2f to %.2f %.2f %.2f hit %.2f %.2f %.2f flag %x frac %.3f\n",
                                 guestWord(rdram, kCollisionManager), guestWord(rdram, kCollisionManager + 4u), guestWord(rdram, kCollisionManager + 0x108u),
                                 frame, steps, GPR_U32(call, 2), from[0], from[1], from[2], to[0], to[1], to[2],
                                 guestFloat(rdram, result), guestFloat(rdram, result + 4u), guestFloat(rdram, result + 8u),
                                 guestWord(rdram, result + 0x10u), guestFloat(rdram, result + 0x14u));
                if (GPR_U32(call, 2) == 0u)
                    continue;
                float along = 0.0f;
                for (uint32_t i = 0; i < 3u; ++i)
                    along += (guestFloat(rdram, result + i * 4u) - from[i]) * d[i];
                return std::clamp(along / (length * length), 0.0f, 1.0f);
            }
            return 1.0f;
        }

        // Position and look point of this frame, in place; false leaves the game's.
        bool orbitCamera(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t camera, uint32_t position)
        {
            constexpr float kPi = 3.14159265f;
            const uint32_t gp = GPR_U32(ctx, 28);
            const ps2x::input::Camera input = ps2x::input::takeCamera();
            const ps2x::settings::Controls controls = ps2x::settings::controls();
            const uint32_t mode = guestWord(rdram, camera + 0x270u);
            const uint32_t player = guestWord(rdram, gp - 0x2F4Cu);
            const uint32_t object = player ? guestWord(rdram, player + 0x10u) : 0u;
            const uint32_t node = object ? guestWord(rdram, object + 0xA50u) : 0u;
            if (!controls.modernCamera || !node || (mode != 7u && mode != 11u))
            {
                g_orbit.active = false;
                return false;
            }
            const float dt = guestFloat(rdram, kFrameSliceAddr);
            const float base[3] = {guestFloat(rdram, node + 0x40u), guestFloat(rdram, node + 0x44u), guestFloat(rdram, node + 0x48u)};
            const float facing = guestFloat(rdram, node + 0x4u);
            const uint32_t look = position + 0x10u;
            if (mode == 11u)
            {
                float d[3];
                for (uint32_t i = 0; i < 3u; ++i)
                    d[i] = guestFloat(rdram, camera + 0x2A0u + i * 4u) - guestFloat(rdram, camera + 0x280u + i * 4u);
                const float length = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
                // Level openings and close-ups leave other targets here.
                if (length > 3.0f && length < 15.0f)
                    g_orbit.followDistance = length;
                const float head = guestFloat(rdram, camera + 0x284u) - base[1];
                if (head > 1.6f && head < 4.0f)
                    g_orbit.headHeight = head;
            }
            const float pivot[3] = {base[0], base[1] + g_orbit.headHeight, base[2]};
            const bool used = input.stickX != 0.0f || input.stickY != 0.0f || input.mouseX != 0.0f || input.mouseY != 0.0f;
            if (!g_orbit.active)
            {
                if (!used && !input.recenter)
                    return false;
                // Take over from the picture on screen (+0x2B0, +0x290).
                float d[3];
                for (uint32_t i = 0; i < 3u; ++i)
                {
                    const float at = guestFloat(rdram, camera + 0x290u + i * 4u);
                    g_orbit.offset[i] = at - pivot[i];
                    d[i] = guestFloat(rdram, camera + 0x2B0u + i * 4u) - at;
                }
                const float flat = std::sqrt(d[0] * d[0] + d[2] * d[2]);
                g_orbit.distance = std::sqrt(flat * flat + d[1] * d[1]);
                g_orbit.yaw = std::atan2(d[0], d[2]);
                g_orbit.pitch = std::atan2(d[1], flat);
                g_orbit.walking = 0.0f;
                g_orbit.reach = 1.0f;
                g_orbit.recentering = false;
                g_orbit.active = true;
            }
            if (input.recenter)
                g_orbit.recentering = true;
            if (used)
            {
                g_orbit.recentering = false;
                g_orbit.walking = 0.0f;
            }
            else if (input.moving && mode == 11u)
                g_orbit.walking += dt;
            if (controls.recenterSeconds > 0.0f && g_orbit.walking > controls.recenterSeconds)
            {
                g_orbit.active = false; // the follow camera drifts back by itself
                return false;
            }

            g_orbit.yaw = std::remainder(g_orbit.yaw - input.stickX * 2.8f * dt - input.mouseX, 2.0f * kPi);
            g_orbit.pitch = std::clamp(g_orbit.pitch + input.stickY * 1.8f * dt + input.mouseY, -0.45f, 1.25f);
            if (g_orbit.recentering)
            {
                const float left = std::remainder(facing + kPi - g_orbit.yaw, 2.0f * kPi);
                g_orbit.yaw += left * (1.0f - std::exp(-8.0f * dt));
                g_orbit.pitch += (0.25f - g_orbit.pitch) * (1.0f - std::exp(-8.0f * dt));
                if (std::fabs(left) < 0.02f)
                {
                    g_orbit.active = g_orbit.recentering = false;
                }
            }
            const float ease = 1.0f - std::exp(-6.0f * dt);
            // A little farther out in a fight, to see the enemies around.
            const float wanted = g_orbit.followDistance * controls.cameraDistance * (mode == 7u ? 1.25f : 1.0f);
            g_orbit.distance += (wanted - g_orbit.distance) * ease;
            const float flat = std::cos(g_orbit.pitch) * g_orbit.distance;
            const float arm[3] = {std::sin(g_orbit.yaw) * flat, std::sin(g_orbit.pitch) * g_orbit.distance, std::cos(g_orbit.yaw) * flat};
            float at[3];
            float end[3];
            // Test a little past the camera so that it keeps off the surface.
            constexpr float kMargin = 0.6f;
            const float beyond = 1.0f + kMargin / std::max(g_orbit.distance, 1.0f);
            for (uint32_t i = 0; i < 3u; ++i)
            {
                g_orbit.offset[i] -= g_orbit.offset[i] * ease;
                at[i] = pivot[i] + g_orbit.offset[i];
                end[i] = at[i] + arm[i] * beyond;
            }
            // In front of a wall or hill at once, back out gently.
            const float clear = clearPath(rdram, ctx, runtime, at, end) * beyond;
            const float reach = clear >= beyond ? 1.0f : std::clamp(clear - (beyond - 1.0f), 0.15f, 1.0f);
            g_orbit.reach = reach < g_orbit.reach ? reach : g_orbit.reach + (reach - g_orbit.reach) * (1.0f - std::exp(-4.0f * dt));
            for (uint32_t i = 0; i < 3u; ++i)
            {
                setGuestFloat(rdram, look + i * 4u, at[i]);
                setGuestFloat(rdram, position + i * 4u, at[i] + arm[i] * g_orbit.reach);
            }
            return true;
        }

        void cameraCollideHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc == kCameraCollide)
            {
                static const bool log = std::getenv("PS2X_KRI_CAM_LOG") != nullptr;
                const uint32_t camera = GPR_U32(ctx, 4);
                const uint32_t position = GPR_U32(ctx, 5);
                const bool ours = orbitCamera(rdram, ctx, runtime, camera, position);
                static uint32_t calls = 0;
                if (log && (++calls % 15u) == 0u)
                    std::fprintf(stderr, "[cam] mode %u orbit %d pos %.2f %.2f %.2f look %.2f %.2f %.2f was %.2f %.2f %.2f yaw %.2f pitch %.2f reach %.2f dist %.2f follow %.2f head %.2f\n",
                                 guestWord(rdram, camera + 0x270u), ours ? 1 : 0, guestFloat(rdram, position), guestFloat(rdram, position + 4u),
                                 guestFloat(rdram, position + 8u), guestFloat(rdram, position + 16u), guestFloat(rdram, position + 20u),
                                 guestFloat(rdram, position + 24u), guestFloat(rdram, camera + 0x2B0u), guestFloat(rdram, camera + 0x2B4u),
                                 guestFloat(rdram, camera + 0x2B8u), g_orbit.yaw, g_orbit.pitch, g_orbit.reach, g_orbit.distance,
                                 g_orbit.followDistance, g_orbit.headHeight);
                if (ours)
                {
                    // The game's step stops the camera on each axis 1.5 units
                    // from anything, which pins a turning camera; clearPath did
                    // the work. Leave the state it would: no contact, player seen.
                    const uint16_t contacts = 0u;
                    const uint32_t seen = 1u, hidden = 0u;
                    std::memcpy(guestPtr(rdram, camera + 0x354u), &contacts, sizeof(contacts));
                    std::memcpy(guestPtr(rdram, camera + 0x34Cu), &seen, sizeof(seen));
                    std::memcpy(guestPtr(rdram, camera + 0x344u), &hidden, sizeof(hidden));
                    ctx->pc = GPR_U32(ctx, 31);
                    return;
                }
            }
            g_cameraCollide(rdram, ctx, runtime);
        }

        // envYModel::UpdateViewBoundingBox (0x328758) culls level strips
        // against a view box built from the focal length (camera +0x00, the
        // camera at renderEnv +0x14) and a fixed 640-pixel width: the 4:3
        // view whatever the camera build did. In a wider view the side strips
        // were dropped (black edges at 21:9). The focal length shrinks by the
        // widescreen factor for this call only, so only the culling box widens.
        constexpr uint32_t kUpdateViewBox = 0x328758u;
        PS2Runtime::RecompiledFunction g_updateViewBox = nullptr;

        void updateViewBoxHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc != kUpdateViewBox || g_wideScale == 1.0f)
            {
                g_updateViewBox(rdram, ctx, runtime);
                return;
            }
            const uint32_t camera = READ32(GPR_U32(ctx, 5) + 0x14u);
            const uint32_t ra = GPR_U32(ctx, 31);
            const float focal = guestFloat(rdram, camera);
            setGuestFloat(rdram, camera, focal * g_wideScale);
            g_updateViewBox(rdram, ctx, runtime);
            if (ctx->pc == ra)
                setGuestFloat(rdram, camera, focal);
        }

        // sysConsole::ShowConsole (0x352090) ends in sceDevConsDrawS, which sends
        // the 60x40 debug console as 600 small DMA packets, each after a
        // sceGsSyncPath, every frame. In the retail game it only holds spaces
        // (0x0720), which draw nothing. While every cell is blank, the hook
        // hides the rows for the call (the draw copies the count before its
        // loop). PS2X_KRI_CONSOLE=1 always draws.
        constexpr uint32_t kShowConsole = 0x352090u;
        PS2Runtime::RecompiledFunction g_showConsole = nullptr;
        void showConsoleHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            static const bool always = []
            {
                const char *v = std::getenv("PS2X_KRI_CONSOLE");
                return v && v[0] == '1';
            }();
            uint32_t rowsAddr = 0u;
            uint32_t rows = 0u;
            if (ctx->pc == kShowConsole && !always)
            {
                const uint32_t self = GPR_U32(ctx, 4) & PS2_RAM_MASK;
                const uint32_t console = Ps2FastRangeIsContiguous(self, 4u) ? guestWord(rdram, self) & PS2_RAM_MASK : 0u;
                const bool header = console != 0u && Ps2FastRangeIsContiguous(console, 12u);
                const uint32_t cols = header ? guestWord(rdram, console) : 0u;
                rows = header ? guestWord(rdram, console + 4u) : 0u;
                const uint32_t cells = header ? guestWord(rdram, console + 8u) & PS2_RAM_MASK : 0u;
                if (header && cols <= 256u && rows <= 256u && Ps2FastRangeIsContiguous(cells, cols * rows * 2u))
                {
                    const uint8_t *cell = rdram + cells;
                    bool blank = true;
                    for (uint32_t i = 0; i < cols * rows && blank; ++i)
                        blank = cell[2u * i] == 0x20u || cell[2u * i] == 0u;
                    if (blank && rows != 0u)
                    {
                        rowsAddr = console + 4u;
                        WRITE32(rowsAddr, 0u);
                    }
                }
            }
            g_showConsole(rdram, ctx, runtime);
            if (rowsAddr != 0u)
                WRITE32(rowsAddr, rows);
        }

        // Two functions read GS CSR only for FIELD: sysDisplayEnv::EndFrame2's
        // tail (entry 0x356728) and engPutAARegisters (0x2e1028, from
        // BeginFrame). Those reads need not wait for the transfer workers
        // (frame pipelining, ps2_memory.cpp).
        struct FieldReadHook
        {
            uint32_t addr;
            PS2Runtime::RecompiledFunction orig;
        };
        FieldReadHook g_fieldReadHooks[] = {
            {0x356728u, nullptr}, // EndFrame2 tail
            {0x2e1028u, nullptr}, // engPutAARegisters
        };

        // EndFrame2 (0x356668) ends the frame by spinning at 0x356698 until the
        // vblank counter moves. PS2X_KRI_VBLANK_WAIT=0 keeps the fixed grid,
        // where a frame just over one period waited for the second.
        constexpr uint32_t kEndFrame2 = 0x356668u;
        constexpr uint32_t kEndFrame2Spin = 0x356698u;
        PS2Runtime::RecompiledFunction g_endFrame2 = nullptr;
        void endFrame2Hook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc == kEndFrame2 && !g_movieActive)
                runtime->eeScheduler().armVBlankWait(&ctx->pc, kEndFrame2Spin);
            g_endFrame2(rdram, ctx, runtime);
        }

        template <int I>
        void fieldReadHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            ps2xSetCsrFieldRead(true);
            g_fieldReadHooks[I].orig(rdram, ctx, runtime);
            ps2xSetCsrFieldRead(false);
        }

        PS2Runtime::RecompiledFunction g_envModelDraw = nullptr;
        void envModelDrawColl(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc == 0x326368u)
            {
                // +0x63AC draws collision strips, +0x63B4 also draws invisible ones.
                static const bool forced = []
                {
                    const char *v = std::getenv("PS2X_KRI_COLDRAW");
                    return v && v[0] == '1';
                }();
                const uint32_t show = (forced || ps2x::settings::get().showCollision) ? 1u : 0u;
                WRITE32(GPR_U32(ctx, 4) + 0x63ACu, show);
                WRITE32(GPR_U32(ctx, 4) + 0x63B4u, show);
            }
            g_envModelDraw(rdram, ctx, runtime);
        }

        // envYModel::CalculateClipMatrices (0x3294e8) builds three matrices
        // the VU1 renderers use: +0x460 from a fixed 320x224 view (triangles
        // outside it are rejected), +0x4A0 (square), and +0x4E0 from the
        // camera's clip window (the guard band; triangles crossing it are
        // clipped). Only +0x460 widens with the screen. Widening all three
        // told the renderer that side triangles needed no clipping, and those
        // crossing the camera plane spread across the screen; with +0x460
        // alone at 4:3, NPCs and level pieces at the 21:9 edges vanished.
        constexpr uint32_t kCalcClipMatrices = 0x3294e8u;
        constexpr uint32_t kViewClipMatrix = 0x460u;
        PS2Runtime::RecompiledFunction g_calcClipMatrices = nullptr;

        void calcClipMatricesHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc != kCalcClipMatrices || g_wideScale == 1.0f)
            {
                g_calcClipMatrices(rdram, ctx, runtime);
                return;
            }
            const uint32_t model = GPR_U32(ctx, 4);
            const uint32_t ra = GPR_U32(ctx, 31);
            g_calcClipMatrices(rdram, ctx, runtime);
            if (ctx->pc != ra)
                return;
            for (uint32_t column = 0u; column < 4u; ++column)
            {
                const uint32_t x = model + kViewClipMatrix + column * 16u;
                setGuestFloat(rdram, x, guestFloat(rdram, x) * g_wideScale);
            }
        }

        // World sprites (prompts, effects) go through SpriteManager::DrawSprite
        // (0x307af8 with the Sprite in a1, 0x307e78 with it in a2). Their size
        // is in screen terms, so in a wider view they come out too wide: the
        // width at +0x60 shrinks by the widescreen factor while it is queued.
        constexpr uint32_t kSpriteDraw = 0x307af8u;
        constexpr uint32_t kSpriteDrawTextured = 0x307e78u;
        constexpr uint32_t kSpriteWidth = 0x60u;
        PS2Runtime::RecompiledFunction g_spriteDraw = nullptr;
        PS2Runtime::RecompiledFunction g_spriteDrawTextured = nullptr;
        bool isScreenSprite(const uint8_t *rdram, uint32_t sprite);

        // SplashScreen (company titles, legal text): full-screen 2D pictures
        // laid out for 4:3. Shown at 4:3 as a whole; shrinking their tiles
        // like world sprites pinned them to the left.
        constexpr uint32_t kSplashSpriteReturn = 0x2d2ae4u; // DrawSprite call in DisplayImages
        constexpr uint32_t kSplashKillSprites = 0x2d2660u;
        PS2Runtime::RecompiledFunction g_splashKillSprites = nullptr;
        bool g_splashActive = false;
        void updatePictureAspect();

        void splashKillSpritesHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc == kSplashKillSprites && g_splashActive)
            {
                g_splashActive = false;
                updatePictureAspect();
            }
            g_splashKillSprites(rdram, ctx, runtime);
        }

        void spriteDrawCall(PS2Runtime::RecompiledFunction original, uint32_t entry, int spriteReg, uint8_t *rdram,
                            R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc != entry)
            {
                original(rdram, ctx, runtime);
                return;
            }
            const uint32_t sprite = GPR_U32(ctx, spriteReg);
            const uint32_t ra = GPR_U32(ctx, 31);
            if (ra == kSplashSpriteReturn && !g_splashActive)
            {
                g_splashActive = true;
                updatePictureAspect();
            }
            if (ra == kSplashSpriteReturn || isScreenSprite(rdram, sprite))
            {
                original(rdram, ctx, runtime);
                return;
            }
            const float width = guestFloat(rdram, sprite + kSpriteWidth);
            setGuestFloat(rdram, sprite + kSpriteWidth, width * g_wideScale);
            original(rdram, ctx, runtime);
            if (ctx->pc == ra)
                setGuestFloat(rdram, sprite + kSpriteWidth, width);
        }

        void spriteDrawHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            spriteDrawCall(g_spriteDraw, kSpriteDraw, 5, rdram, ctx, runtime);
        }

        void spriteDrawTexturedHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            spriteDrawCall(g_spriteDrawTextured, kSpriteDrawTextured, 6, rdram, ctx, runtime);
        }

        // SpriteManager sprites whose flags at +0x78 have bit 49 set and bit
        // 51 clear are screen-space (HUD text and icons, drawn by
        // TexNoRotScreenLoop). The GS squeezes those (gsSetHudSqueeze).
        constexpr uint32_t kSpriteFlags = 0x78u;

        bool isScreenSprite(const uint8_t *rdram, uint32_t sprite)
        {
            uint64_t flags = 0;
            std::memcpy(&flags, rdram + (sprite & 0x01FFFFFFu) + kSpriteFlags, sizeof(flags));
            return (flags & (0xA000ull << 36)) == (0x8000ull << 34);
        }

        // Movies and the loading indicator's slideshow / full-screen art are
        // 16:9 pictures letterboxed in the 4:3 frame: they are shown at 16:9
        // whatever the display aspect (a 21:9 setting stretched them).
        bool g_loadImageActive = false;

        void updatePictureAspect()
        {
            ps2xSetPresentAspectOverride((g_movieActive || g_loadImageActive) ? 16.0 / 9.0 : g_splashActive ? 4.0 / 3.0 : 0.0);
        }

        void movieInitHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc == kMovieInit)
            {
                g_movieActive = true;
                ps2xSetVBlankHz(60000.0 / 1001.0); // in step with the 48 kHz soundtrack
                updatePictureAspect();
            }
            g_movieInit(rdram, ctx, runtime);
        }

        void movieDestroyHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc == kMovieDestroy)
            {
                g_movieActive = false;
                updatePictureAspect();
            }
            g_movieDestroy(rdram, ctx, runtime);
        }

        // engLoadIndicator: ActivateSlideShow / ActivateFullScreen show the
        // loading art, ActivateMinimal the small in-game indicator.
        struct LoadIndicatorHook
        {
            uint32_t addr;
            bool picture;
            PS2Runtime::RecompiledFunction orig;
        };
        LoadIndicatorHook g_loadIndicatorHooks[] = {
            {0x2e51e0u, true, nullptr},  // ActivateSlideShow
            {0x2e6480u, true, nullptr},  // ActivateFullScreen(bool)
            {0x2e2400u, false, nullptr}, // ActivateMinimal
            {0x2e2808u, false, nullptr}, // Deactivate
        };

        template <int I>
        void loadIndicatorHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            LoadIndicatorHook &hook = g_loadIndicatorHooks[I];
            if (ctx->pc == hook.addr)
            {
                g_loadImageActive = hook.picture;
                updatePictureAspect();
            }
            hook.orig(rdram, ctx, runtime);
        }

        // Holds the game between two frames while the window is in the
        // background or the options menu is open. A change of the settings (or
        // of the menu itself) lets a few frames through with next to no game
        // time, so the picture behind the menu follows. True after a wait.
        bool holdFrame(PS2Runtime *runtime)
        {
            static int through = 0;
            static bool wasOverlay = false;
            static ps2x::settings::Values seen{};
            static bool muted = false;
            bool held = false;
            while (runtime && !runtime->isStopRequested() && !ps2x::input::scripted())
            {
                const ps2x::settings::Values values = ps2x::settings::get();
                const bool overlay = GsGpuOverlayActive();
                if (!((values.pauseInMenu && overlay) || (values.pauseUnfocused && !ps2x::host::windowFocused())))
                    break;
                if (overlay != wasOverlay || values.gsScale != seen.gsScale || values.aspect != seen.aspect ||
                    values.flickerFilter != seen.flickerFilter || values.showCollision != seen.showCollision)
                {
                    wasOverlay = overlay;
                    seen = values;
                    through = 4;
                }
                if (!muted)
                    ps2x::input::muteRumble(true);
                held = muted = true;
                if (through > 0)
                {
                    --through;
                    return true;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
            }
            wasOverlay = GsGpuOverlayActive();
            if (muted)
                ps2x::input::muteRumble(false);
            muted = false;
            return held;
        }

        // Testing: PS2X_KRI_NEXT_LEVEL=<level>@<frame> leaves the level at that
        // frame, through the game's own Game::exitLevel, for that one. Some
        // things only go wrong in a level that follows another.
        void leaveLevelForTest(uint8_t *rdram, R5900Context *ctx)
        {
            constexpr uint32_t kGame = 0x3C4590u;
            constexpr uint32_t kExitLevel = 0x2BE5F0u; // __4Gamei
            static const char *const value = std::getenv("PS2X_KRI_NEXT_LEVEL");
            static uint32_t frame = 0;
            const char *at = value ? std::strchr(value, '@') : nullptr;
            if (!at || ++frame != static_cast<uint32_t>(std::atoi(at + 1)))
                return;
            g_startLevel = std::atoi(value);
            // EndFrame has returned: go there first, and on from there.
            SET_GPR_U32(ctx, 4, kGame);
            SET_GPR_U32(ctx, 5, 1u);
            ctx->pc = kExitLevel;
            std::cout << "[kri] PS2X_KRI_NEXT_LEVEL: leaving for level " << g_startLevel << std::endl;
        }

        void endFrameHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            using Clock = std::chrono::steady_clock;
            static Clock::time_point last{};
            static uint32_t frames = 0;
            static double vblankTime = 0.0;
            static double hostTime = 0.0;

            const float timerBefore = guestFloat(rdram, kPauseTimerAddr);
            ps2x::prompts::update(rdram, PS2_RAM_SIZE);
            g_endFrame(rdram, ctx, runtime);
            // A finished EndFrame jumps to the ra it reloaded from the stack.
            // A suspend leaves pc inside a callee and resumes at 0x101ce8 or
            // 0x101cf0, which land here again.
            if (ctx->pc != GPR_U32(ctx, 31))
                return;

            leaveLevelForTest(rdram, ctx);

            // Gameplay waits for one vblank per frame: the frame rate cap.
            if (!g_movieActive)
                ps2xSetVBlankHz(ps2x::settings::get().fps);
            if (!g_replaceDt)
                return;

            const bool held = holdFrame(runtime);
            const Clock::time_point now = Clock::now();
            const float vblankRaw = guestFloat(rdram, kFrameRawAddr);
            float raw = vblankRaw;
            if (g_fixedDt > 0.0)
                raw = static_cast<float>(g_fixedDt);
            else if (held)
                raw = 0.001f;
            else if (last != Clock::time_point{})
                raw = static_cast<float>(std::min(std::chrono::duration<double>(now - last).count(), 0.25));
            last = now;

            const uint32_t gp = GPR_U32(ctx, 28);
            const float cap = guestFloat(rdram, gp + kSliceCapGpOffset);
            const float slice = (raw < cap ? raw : cap) * guestFloat(rdram, kTimeScaleAddr);
            setGuestFloat(rdram, kFrameRawAddr, raw);
            setGuestFloat(rdram, kFrameSliceAddr, slice);
            if (timerBefore != guestFloat(rdram, gp + kTimerSentinelGpOffset))
                setGuestFloat(rdram, kPauseTimerAddr, timerBefore - slice);

            ++frames;
            vblankTime += vblankRaw;
            hostTime += raw;
            if ((frames % 600u) == 0u)
            {
                std::cout << "[kri] dt frames " << frames << " game time " << hostTime
                          << " s, vblank time " << vblankTime << " s" << std::endl;
            }
        }

        // Some levels (village2, village3, island2, island exam) load behind a
        // slide show. startLevel reads the level's opening picture into the
        // shared temp buffer and then waits for the slides still to come, each
        // of which reads the loading cursor into that same buffer. A PS2 loads
        // slowly enough to be through them by then; here slides were left, the
        // picture was overwritten and the game stopped with "expect image to be
        // 16-bit". So wait for the slides first, then read the picture.
        constexpr uint32_t kInitInitialImage = 0x2B2AF8u; // __12LevelManager
        constexpr uint32_t kWaitUntilFinished = 0x2E6080u; // __16engLoadIndicator
        constexpr uint32_t kLoadIndicatorGpOffset = static_cast<uint32_t>(-0x28A4);
        PS2Runtime::RecompiledFunction g_initInitialImage = nullptr;

        void initInitialImageHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            static bool s_waited = false;
            static uint32_t s_manager = 0u;
            static uint32_t s_return = 0u;
            const uint32_t indicator = guestWord(rdram, GPR_U32(ctx, 28) + kLoadIndicatorGpOffset);
            if (s_waited)
            {
                // Back from the wait, which returned to this function.
                s_waited = false;
                SET_GPR_U32(ctx, 4, s_manager);
                SET_GPR_U32(ctx, 31, s_return);
            }
            else if (indicator != 0u && guestWord(rdram, indicator + 0x10u) != 0u &&
                     (guestWord(rdram, indicator + 0x20u) & 0xFFu) == 2u) // active, a slide show
            {
                s_waited = true;
                s_manager = GPR_U32(ctx, 4);
                s_return = GPR_U32(ctx, 31);
                SET_GPR_U32(ctx, 4, indicator);
                SET_GPR_U32(ctx, 31, kInitInitialImage);
                ctx->pc = kWaitUntilFinished;
                return;
            }
            g_initInitialImage(rdram, ctx, runtime);
        }

        PS2Runtime::RecompiledFunction g_preLevelMovie = nullptr;
        PS2Runtime::RecompiledFunction g_bootSequence = nullptr;
        bool g_skipMovies = false; // PS2X_KRI_SKIP_MOVIES
        bool g_skipBoot = false;   // that, or a start level

        void noPreLevelMovie(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // PS2X_KRI_MOVIE=<number> (testing) plays that one ahead of any level.
            static const char *const forced = std::getenv("PS2X_KRI_MOVIE");
            if (forced)
            {
                SET_GPR_U64(ctx, 2, static_cast<uint64_t>(std::atoi(forced)));
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
            if (!g_skipMovies && !ps2x::settings::get().skipLevelMovies)
            {
                g_preLevelMovie(rdram, ctx, runtime);
                return;
            }
            SET_GPR_U64(ctx, 2, 0u);
            ctx->pc = GPR_U32(ctx, 31);
        }

        void noBootSequence(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // For tests only: this also leaves out the memory card check, the
            // title and its menu, and so every way to load a game.
            if (!g_skipBoot)
            {
                g_bootSequence(rdram, ctx, runtime);
                return;
            }
            ctx->pc = GPR_U32(ctx, 31);
        }

        // The parts of the boot sequence that "Skip logos and intro movie"
        // leaves out: GameShell's ShowSCEAScreen, ShowStudioScreen,
        // ShowLegalScreen and ShowIntroMovie. None returns anything.
        constexpr std::array<uint32_t, 4> kIntroParts = {0x2d8730u, 0x2d8860u, 0x2d8990u, 0x2dcae0u};
        std::array<PS2Runtime::RecompiledFunction, kIntroParts.size()> g_introParts{};

        template <size_t Part>
        void introPart(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!ps2x::settings::get().skipIntro)
            {
                g_introParts[Part](rdram, ctx, runtime);
                return;
            }
            ctx->pc = GPR_U32(ctx, 31);
        }

        template <size_t... Part>
        void hookIntroParts(PS2Runtime &runtime, std::index_sequence<Part...>)
        {
            const auto hook = [&runtime](uint32_t address, PS2Runtime::RecompiledFunction &original, PS2Runtime::RecompiledFunction replacement)
            {
                original = runtime.lookupFunction(address);
                if (original)
                    runtime.registerFunction(address, replacement);
            };
            (hook(kIntroParts[Part], g_introParts[Part], introPart<Part>), ...);
        }

        constexpr uint32_t kUpdateJoint = 0x2fc258u;
        constexpr uint32_t kPreDraw = 0x2f90c8u;
        PS2Runtime::RecompiledFunction g_updateJoint = nullptr;
        PS2Runtime::RecompiledFunction g_preDraw = nullptr;

        void readQword(const uint8_t *rdram, uint32_t addr, float out[4])
        {
            out[0] = out[1] = out[2] = out[3] = 0.0f;
            if (rdram && Ps2FastRangeIsContiguous(addr & PS2_RAM_MASK, 16u))
                std::memcpy(out, rdram + (addr & PS2_RAM_MASK), sizeof(float) * 4u);
        }

        // Joint::Update stores the posed matrix at +0x40, then multiplies it by
        // the record at +0xC4 and writes the skin matrix at +0x80. The mesh
        // upload copies +0x80. These rows say which of those inputs is identity.
        void updateJointHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t joint = ctx ? GPR_U32(ctx, 4) : 0u;
            if (g_updateJoint)
                g_updateJoint(rdram, ctx, runtime);
            static int logs = 0;
            if (logs >= 8 || !rdram || joint == 0u)
                return;
            float posed[4] = {};
            float skin[4] = {};
            float bind[4] = {};
            readQword(rdram, joint + 0x70u, posed);
            readQword(rdram, joint + 0xB0u, skin);
            uint32_t record = 0;
            if (Ps2FastRangeIsContiguous((joint + 0xC4u) & PS2_RAM_MASK, 4u))
                std::memcpy(&record, rdram + ((joint + 0xC4u) & PS2_RAM_MASK), 4u);
            if (record != 0u)
                readQword(rdram, record + 0x60u, bind);
            std::cout << "[kri] joint " << std::hex << joint << std::dec
                      << " posed " << posed[0] << " " << posed[1] << " " << posed[2]
                      << " skin " << skin[0] << " " << skin[1] << " " << skin[2]
                      << " bind " << bind[0] << " " << bind[1] << " " << bind[2]
                      << std::endl;
            ++logs;
        }

        void preDrawHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t hier = ctx ? GPR_U32(ctx, 4) : 0u;
            const uint32_t ra = ctx ? GPR_U32(ctx, 31) : 0u;
            if (g_preDraw)
                g_preDraw(rdram, ctx, runtime);
            static int scans = 0;
            if (scans >= 2 || !rdram || !ctx || hier == 0u || ctx->pc != ra)
                return;
            auto load32 = [&](uint32_t addr, uint32_t *out) {
                if (!Ps2FastRangeIsContiguous(addr & PS2_RAM_MASK, 4u))
                    return false;
                std::memcpy(out, rdram + (addr & PS2_RAM_MASK), 4u);
                return true;
            };
            uint32_t joints = 0;
            uint32_t groups = 0;
            if (!load32(hier + 0x164u, &joints) || joints == 0u)
                return;
            if (!load32(hier + 0x20Cu, &groups) || groups == 0u)
                return;
            uint32_t groupCount = 0;
            if (!load32(groups, &groupCount) || groupCount == 0u || groupCount > 8u)
                return;
            auto finite = [](float v) { return v > -20.f && v < 20.f; };
            int printed = 0;
            for (uint32_t g = 0; g < groupCount && printed < 12; ++g)
            {
                for (int slot = 0; slot < 32 && printed < 12; ++slot)
                {
                    uint8_t index = 0;
                    const uint32_t indexAddr = groups + (g << 5) + 4u + static_cast<uint32_t>(slot);
                    if (!Ps2FastRangeIsContiguous(indexAddr & PS2_RAM_MASK, 1u))
                        continue;
                    index = rdram[indexAddr & PS2_RAM_MASK];
                    if (index == 255u)
                        continue;
                    const uint32_t joint = joints + static_cast<uint32_t>(index) * 0xD0u;
                    uint32_t record = 0;
                    if (!load32(joint + 0xC4u, &record) || record == 0u)
                        continue;
                    float local[4] = {};
                    float bind[4] = {};
                    float posed[4] = {};
                    float skin[4] = {};
                    readQword(rdram, record, local);
                    readQword(rdram, record + 0x60u, bind);
                    readQword(rdram, joint + 0x70u, posed);
                    readQword(rdram, joint + 0xB0u, skin);
                    if (!finite(local[0]) || !finite(bind[0]) || !finite(skin[0]) || !finite(posed[1]))
                        continue;
                    std::cout << "[kri] bone g " << g << " slot " << slot << " j " << static_cast<int>(index)
                              << " local " << local[0] << " " << local[1] << " " << local[2]
                              << " posed " << posed[0] << " " << posed[1] << " " << posed[2]
                              << " skin " << skin[0] << " " << skin[1] << " " << skin[2]
                              << std::endl;
                    ++printed;
                }
            }
            if (printed < 4)
                return;
            ++scans;
        }

        constexpr uint32_t kDrawStrip = 0x32ef48u;
        PS2Runtime::RecompiledFunction g_drawStrip = nullptr;
        uint32_t g_directStrips = 0;
        uint32_t g_directFallback = 0;

        bool guestFloats(const uint8_t *rdram, uint32_t addr, float *xyz)
        {
            if (!Ps2FastRangeIsContiguous(addr & PS2_RAM_MASK, 12u))
                return false;
            std::memcpy(xyz, rdram + (addr & PS2_RAM_MASK), 12u);
            for (int i = 0; i < 3; ++i)
            {
                if (!std::isfinite(xyz[i]) || std::fabs(xyz[i]) > 1.0e6f)
                    return false;
            }
            return true;
        }

        bool rotTransPers(const float m[4][4], const float p[4], float out[4]);

        // DrawStrip queues one world strip. GenerateTransformPackets copies the
        // clip matrix from model+0x3770 into the VU packet, four quadwords,
        // same layout matrixRotTransPers multiplies. Project with that matrix
        // and submit the strip only when every vertex lands in the GS range.
        // Otherwise the original still queues it.
        void directDrawStrip(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t model = GPR_U32(ctx, 4);
            const uint32_t strip = GPR_U32(ctx, 5);
            auto original = [&]() {
                ++g_directFallback;
                if (g_directFallback == 1u || (g_directFallback % 5000u) == 0u)
                {
                    std::cout << "[kri] direct strips " << g_directStrips
                              << " fallback " << g_directFallback << std::endl;
                }
                if (g_drawStrip)
                    g_drawStrip(rdram, ctx, runtime);
            };
            if (!rdram || !ctx || !runtime || !Ps2FastRangeIsContiguous(strip & PS2_RAM_MASK, 8u))
            {
                original();
                return;
            }

            const uint8_t *header = rdram + (strip & PS2_RAM_MASK);
            const uint8_t flags = header[5];
            const uint32_t count = header[6];
            if (count < 3u || count > 96u)
            {
                original();
                return;
            }

            const uint32_t matrixAddr = model + 0x3770u;
            if (!Ps2FastRangeIsContiguous(matrixAddr & PS2_RAM_MASK, 64u))
            {
                original();
                return;
            }
            float matrix[4][4];
            std::memcpy(matrix, rdram + (matrixAddr & PS2_RAM_MASK), sizeof(matrix));

            uint32_t base = strip + ((flags & 1u) ? 0x4Cu : 0x3Cu);
            if ((flags & 0x20u) != 0u)
                base += 0x10u;

            float screen[96][4];
            for (uint32_t i = 0; i < count; ++i)
            {
                float xyz[3];
                if (!guestFloats(rdram, base + i * 12u, xyz))
                {
                    original();
                    return;
                }
                const float point[4] = {xyz[0], xyz[1], xyz[2], 1.0f};
                if (!rotTransPers(matrix, point, screen[i]))
                {
                    original();
                    return;
                }
            }

            GS &gs = runtime->gs();
            gs.writeRegister(GS_REG_PRIM, GS_PRIM_TRISTRIP);
            uint32_t qBits = 0;
            const float qOne = 1.0f;
            std::memcpy(&qBits, &qOne, sizeof(qBits));
            const uint64_t color = 180u | (160u << 8) | (140u << 16) | (128u << 24) |
                                   (static_cast<uint64_t>(qBits) << 32);
            for (uint32_t i = 0; i < count; ++i)
            {
                const uint32_t x = static_cast<uint32_t>(screen[i][0]) & 0xFFFFu;
                const uint32_t y = static_cast<uint32_t>(screen[i][1]) & 0xFFFFu;
                const float depth = std::clamp(screen[i][2], 0.0f, 16777215.0f);
                const uint32_t z = static_cast<uint32_t>(depth) & 0xFFFFFFu;
                gs.writeRegister(GS_REG_RGBAQ, color);
                gs.writeRegister(GS_REG_XYZ2, static_cast<uint64_t>(x) | (static_cast<uint64_t>(y) << 16) | (static_cast<uint64_t>(z) << 32));
            }
            ctx->pc = GPR_U32(ctx, 31);
            ++g_directStrips;
            if (g_directStrips == 1u || (g_directStrips % 5000u) == 0u)
            {
                std::cout << "[kri] direct strips " << g_directStrips
                          << " fallback " << g_directFallback << std::endl;
            }
        }

        constexpr uint32_t kPrimDrawTri = 0x342710u;
        constexpr uint32_t kRenderEnvGpOffset = 0xFFFFDFD8u; // -0x2028($gp)
        PS2Runtime::RecompiledFunction g_primDrawTri = nullptr;
        uint32_t g_directTris = 0;
        uint32_t g_directTriFallback = 0;

        bool guestU32(const uint8_t *rdram, uint32_t addr, uint32_t *out)
        {
            if (!Ps2FastRangeIsContiguous(addr & PS2_RAM_MASK, 4u))
                return false;
            std::memcpy(out, rdram + (addr & PS2_RAM_MASK), 4u);
            return true;
        }

        // Same multiply as matrixRotTransPers with a zero mode: clip = M*p,
        // then (x/w, y/w, z/w, w) * 16, rounded to an integer. The matrix is
        // four quadwords, each multiplied by x, y, z, w.
        bool rotTransPers(const float m[4][4], const float p[4], float out[4])
        {
            float clip[4];
            for (int k = 0; k < 4; ++k)
                clip[k] = m[0][k] * p[0] + m[1][k] * p[1] + m[2][k] * p[2] + m[3][k] * p[3];
            if (!(clip[3] > 1.0e-4f) || !std::isfinite(clip[0]) || !std::isfinite(clip[1]) || !std::isfinite(clip[2]))
                return false;
            const float inv = 16.0f / clip[3];
            out[0] = std::nearbyint(clip[0] * inv);
            out[1] = std::nearbyint(clip[1] * inv);
            out[2] = std::nearbyint(clip[2] * inv);
            out[3] = std::nearbyint(clip[3] * 16.0f);
            for (int k = 0; k < 4; ++k)
            {
                if (!std::isfinite(out[k]))
                    return false;
            }
            return out[0] >= 0.0f && out[0] <= 65535.0f && out[1] >= 0.0f && out[1] <= 65535.0f;
        }

        // primDrawTri is what DrawNormalStrip calls for each triangle. The three
        // points are already in a0/a1/a2 and the clip matrix is the one this
        // function loads. A triangle that projects into the GS coordinate range
        // is submitted here and the VU packet is skipped. Anything else, including
        // a vertex outside that range, still runs the original.
        void directPrimDrawTri(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            auto original = [&]() {
                ++g_directTriFallback;
                if (g_primDrawTri)
                    g_primDrawTri(rdram, ctx, runtime);
            };
            if (!rdram || !ctx || !runtime)
            {
                original();
                return;
            }

            uint32_t renderEnv = 0;
            uint32_t camera = 0;
            if (!guestU32(rdram, GPR_U32(ctx, 28) + kRenderEnvGpOffset, &renderEnv) ||
                !guestU32(rdram, renderEnv + 0x14u, &camera))
            {
                original();
                return;
            }
            const uint32_t matrixAddr = camera + 0x190u;
            if (!Ps2FastRangeIsContiguous(matrixAddr & PS2_RAM_MASK, 64u))
            {
                original();
                return;
            }

            float matrix[4][4];
            std::memcpy(matrix, rdram + (matrixAddr & PS2_RAM_MASK), sizeof(matrix));
            const uint32_t pointAddr[3] = {GPR_U32(ctx, 4), GPR_U32(ctx, 5), GPR_U32(ctx, 6)};
            float screen[3][4];
            for (int v = 0; v < 3; ++v)
            {
                if (!Ps2FastRangeIsContiguous(pointAddr[v] & PS2_RAM_MASK, 16u))
                {
                    original();
                    return;
                }
                float point[4];
                std::memcpy(point, rdram + (pointAddr[v] & PS2_RAM_MASK), sizeof(point));
                if (!rotTransPers(matrix, point, screen[v]))
                {
                    original();
                    return;
                }
            }

            const uint8_t red = static_cast<uint8_t>(GPR_U32(ctx, 7) & 0xFFu);
            const uint8_t green = static_cast<uint8_t>(GPR_U32(ctx, 8) & 0xFFu);
            const uint8_t blue = static_cast<uint8_t>(GPR_U32(ctx, 9) & 0xFFu);
            uint32_t qBits = 0;
            const float qOne = 1.0f;
            std::memcpy(&qBits, &qOne, sizeof(qBits));
            const uint64_t color = red | (static_cast<uint32_t>(green) << 8) | (static_cast<uint32_t>(blue) << 16) |
                                   (0x80u << 24) | (static_cast<uint64_t>(qBits) << 32);

            GS &gs = runtime->gs();
            gs.writeRegister(GS_REG_PRIM, GS_PRIM_TRIANGLE);
            for (int v = 0; v < 3; ++v)
            {
                const uint32_t x = static_cast<uint32_t>(screen[v][0]) & 0xFFFFu;
                const uint32_t y = static_cast<uint32_t>(screen[v][1]) & 0xFFFFu;
                const float depth = std::clamp(screen[v][2], 0.0f, 16777215.0f);
                const uint32_t z = static_cast<uint32_t>(depth) & 0xFFFFFFu;
                gs.writeRegister(GS_REG_RGBAQ, color);
                gs.writeRegister(GS_REG_XYZ2, static_cast<uint64_t>(x) | (static_cast<uint64_t>(y) << 16) | (static_cast<uint64_t>(z) << 32));
            }
            ctx->pc = GPR_U32(ctx, 31);
            ++g_directTris;
            if (g_directTris == 1u || (g_directTris % 5000u) == 0u)
            {
                std::cout << "[kri] direct tris " << g_directTris
                          << " fallback " << g_directTriFallback << std::endl;
            }
        }

        constexpr uint32_t kAddNormalStrips = 0x32e988u;
        PS2Runtime::RecompiledFunction g_addNormalStrips = nullptr;
        uint32_t g_directNormal = 0;
        uint32_t g_directNormalFallback = 0;

        // AddNormalStrips is the call inside Draw's cell loop. The strip pointer
        // is at polyset+0x10 and uses the same header as GetVertices. The clip
        // matrix is the one GetSharedMatrixPacket uploads from the render object
        // at +0x190. Draw the strip only when that projection stays in range,
        // and then do not queue it for VU.
        void directAddNormalStrips(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            auto original = [&]() {
                ++g_directNormalFallback;
                if (g_directNormalFallback == 1u || (g_directNormalFallback % 5000u) == 0u)
                {
                    std::cout << "[kri] direct normal " << g_directNormal
                              << " fallback " << g_directNormalFallback << std::endl;
                }
                if (g_addNormalStrips)
                    g_addNormalStrips(rdram, ctx, runtime);
            };
            const uint32_t info = GPR_U32(ctx, 6);
            uint32_t strip = 0;
            uint32_t renderEnv = 0;
            uint32_t camera = 0;
            if (!rdram || !ctx || !runtime ||
                !guestU32(rdram, info + 0x10u, &strip) ||
                !guestU32(rdram, GPR_U32(ctx, 28) + kRenderEnvGpOffset, &renderEnv) ||
                !guestU32(rdram, renderEnv + 0x14u, &camera) ||
                !Ps2FastRangeIsContiguous(strip & PS2_RAM_MASK, 8u))
            {
                original();
                return;
            }

            const uint8_t *header = rdram + (strip & PS2_RAM_MASK);
            const uint8_t flags = header[5];
            const uint32_t count = header[6];
            if ((flags & 4u) == 0u || count < 3u || count > 96u)
            {
                original();
                return;
            }

            const uint32_t matrixAddr = camera + 0x190u;
            if (!Ps2FastRangeIsContiguous(matrixAddr & PS2_RAM_MASK, 64u))
            {
                original();
                return;
            }
            float matrix[4][4];
            std::memcpy(matrix, rdram + (matrixAddr & PS2_RAM_MASK), sizeof(matrix));

            uint32_t base = strip + ((flags & 1u) ? 0x4Cu : 0x3Cu);
            if ((flags & 0x20u) != 0u)
                base += 0x10u;

            float screen[96][4];
            for (uint32_t i = 0; i < count; ++i)
            {
                float xyz[3];
                if (!guestFloats(rdram, base + i * 12u, xyz))
                {
                    original();
                    return;
                }
                const float point[4] = {xyz[0], xyz[1], xyz[2], 1.0f};
                if (!rotTransPers(matrix, point, screen[i]))
                {
                    original();
                    return;
                }
            }

            GS &gs = runtime->gs();
            gs.writeRegister(GS_REG_PRIM, GS_PRIM_TRISTRIP);
            uint32_t qBits = 0;
            const float qOne = 1.0f;
            std::memcpy(&qBits, &qOne, sizeof(qBits));
            const uint64_t color = 180u | (160u << 8) | (140u << 16) | (128u << 24) |
                                   (static_cast<uint64_t>(qBits) << 32);
            for (uint32_t i = 0; i < count; ++i)
            {
                const uint32_t x = static_cast<uint32_t>(screen[i][0]) & 0xFFFFu;
                const uint32_t y = static_cast<uint32_t>(screen[i][1]) & 0xFFFFu;
                const float depth = std::clamp(screen[i][2], 0.0f, 16777215.0f);
                const uint32_t z = static_cast<uint32_t>(depth) & 0xFFFFFFu;
                gs.writeRegister(GS_REG_RGBAQ, color);
                gs.writeRegister(GS_REG_XYZ2, static_cast<uint64_t>(x) | (static_cast<uint64_t>(y) << 16) | (static_cast<uint64_t>(z) << 32));
            }
            ctx->pc = GPR_U32(ctx, 31);
            ++g_directNormal;
            if (g_directNormal == 1u || (g_directNormal % 5000u) == 0u)
            {
                std::cout << "[kri] direct normal " << g_directNormal
                          << " fallback " << g_directNormalFallback << std::endl;
            }
        }

        constexpr uint32_t kDrawModel = 0x326368u;
        constexpr uint32_t kEnableDmac = 0x38b9d0u;
        constexpr uint32_t kWorldKickReturn = 0x3274f8u;
        constexpr uint32_t kDrawSkin = 0x2fa3d8u;
        constexpr uint32_t kDrawSkinQuick = 0x2fa170u;
        constexpr uint32_t kDrawObject2 = 0x2ec588u;
        PS2Runtime::RecompiledFunction g_drawModel = nullptr;
        PS2Runtime::RecompiledFunction g_enableDmac = nullptr;
        PS2Runtime::RecompiledFunction g_drawSkin = nullptr;
        PS2Runtime::RecompiledFunction g_drawSkinQuick = nullptr;
        PS2Runtime::RecompiledFunction g_drawObject2 = nullptr;
        bool g_skipWorldKick = false;
        bool g_worldDrawn = false;
        uint32_t g_worldModel = 0;
        uint32_t g_directWorldStrips = 0;
        uint32_t g_directWorldFallback = 0;
        uint32_t g_skippedWorldKicks = 0;

        struct WorldVert
        {
            float c[4];
            float s;
            float t;
            float rgba[4];
        };

        uint32_t stripPosBase(uint32_t strip, uint8_t flags)
        {
            uint32_t base = strip + ((flags & 1u) ? 0x4Cu : 0x3Cu);
            if ((flags & 0x20u) != 0u)
                base += 0x10u;
            return base;
        }

        uint32_t align16up(uint32_t addr)
        {
            const uint32_t rem = addr & 15u;
            return rem == 0u ? addr : addr + (16u - rem);
        }

        struct ClipWindow
        {
            float minX = 0.0f;
            float minY = 0.0f;
            float maxX = 65535.0f / 16.0f;
            float maxY = 65535.0f / 16.0f;
            float maxZ = 16777215.0f / 16.0f;
            bool known = false;
        };

        constexpr int kClipPlanes = 6;

        float planeDist(const WorldVert &v, int plane, const ClipWindow &window)
        {
            switch (plane)
            {
            case 0: return v.c[3] - 1.0e-3f;
            case 1: return v.c[0] - window.minX * v.c[3];
            case 2: return v.c[1] - window.minY * v.c[3];
            case 3: return window.maxX * v.c[3] - v.c[0];
            case 4: return window.maxY * v.c[3] - v.c[1];
            default: return window.maxZ * v.c[3] - v.c[2];
            }
        }

        WorldVert lerpVert(const WorldVert &a, const WorldVert &b, float t)
        {
            WorldVert o;
            for (int i = 0; i < 4; ++i)
            {
                o.c[i] = a.c[i] + (b.c[i] - a.c[i]) * t;
                o.rgba[i] = a.rgba[i] + (b.rgba[i] - a.rgba[i]) * t;
            }
            o.s = a.s + (b.s - a.s) * t;
            o.t = a.t + (b.t - a.t) * t;
            return o;
        }

        int clipPolygon(const WorldVert *in, int count, WorldVert *out, const ClipWindow &window)
        {
            WorldVert buf[2][12];
            int n = count;
            if (n > 12)
                n = 12;
            for (int i = 0; i < n; ++i)
                buf[0][i] = in[i];
            int src = 0;
            for (int plane = 0; plane < kClipPlanes; ++plane)
            {
                const int dst = src ^ 1;
                int written = 0;
                for (int i = 0; i < n; ++i)
                {
                    const WorldVert &cur = buf[src][i];
                    const WorldVert &prev = buf[src][(i + n - 1) % n];
                    const float dc = planeDist(cur, plane, window);
                    const float dp = planeDist(prev, plane, window);
                    const bool ic = dc >= 0.0f;
                    const bool ip = dp >= 0.0f;
                    if (ic != ip && written < 12)
                    {
                        const float denom = dp - dc;
                        const float t = std::fabs(denom) > 1.0e-12f ? dp / denom : 0.0f;
                        buf[dst][written++] = lerpVert(prev, cur, std::clamp(t, 0.0f, 1.0f));
                    }
                    if (ic && written < 12)
                        buf[dst][written++] = cur;
                }
                n = written;
                src = dst;
                if (n < 3)
                    return 0;
            }
            for (int i = 0; i < n; ++i)
                out[i] = buf[src][i];
            return n;
        }

        bool plausibleTex0(uint64_t value)
        {
            const uint32_t tbw = static_cast<uint32_t>((value >> 14) & 0x3Fu);
            const uint32_t psm = static_cast<uint32_t>((value >> 20) & 0x3Fu);
            const uint32_t tw = static_cast<uint32_t>((value >> 26) & 0xFu);
            const uint32_t th = static_cast<uint32_t>((value >> 32) & 0xFu);
            if (tbw == 0u || tbw > 32u || tw > 10u || th > 10u)
                return false;
            switch (psm)
            {
            case 0u: case 1u: case 2u: case 10u: case 19u: case 20u: case 27u: case 36u: case 44u:
                return true;
            default:
                return false;
            }
        }

        bool readU64(const uint8_t *rdram, uint32_t addr, uint64_t *out)
        {
            if (!Ps2FastRangeIsContiguous(addr & PS2_RAM_MASK, 8u))
                return false;
            std::memcpy(out, rdram + (addr & PS2_RAM_MASK), 8u);
            return true;
        }

        bool tex0FromPacket(const uint8_t *rdram, uint32_t packet, uint64_t *tex0)
        {
            uint64_t data = 0;
            uint64_t reg = 0;
            if (packet == 0u || !readU64(rdram, packet + 0x10u, &data) || !readU64(rdram, packet + 0x18u, &reg))
                return false;
            if ((reg & 0xFFu) != GS_REG_TEX0_1 || !plausibleTex0(data))
                return false;
            *tex0 = data;
            return true;
        }

        // ResolveTextureReferences stores the material DMA packet at strip+0xC
        // when flag bit 0 is set. TEX0 sits at packet+0x10, and packet+0x18 is
        // the GIF register id 0x06.
        bool findStripTex0(const uint8_t *rdram, uint32_t model, uint32_t strip, uint8_t flags, uint64_t *tex0)
        {
            uint32_t packet = 0;
            if ((flags & 1u) != 0u && guestU32(rdram, strip + 0xCu, &packet) && tex0FromPacket(rdram, packet, tex0))
                return true;
            if (!Ps2FastRangeIsContiguous(strip & PS2_RAM_MASK, 2u))
                return false;
            const uint16_t index = *reinterpret_cast<const uint16_t *>(rdram + (strip & PS2_RAM_MASK));
            if (index & 0x8000u)
                return false;
            uint32_t count = 0;
            uint32_t table = 0;
            uint32_t material = 0;
            if (!guestU32(rdram, model + 0x74u, &count) || !guestU32(rdram, model + 0x7Cu, &table) ||
                index >= count || count > 4096u || !guestU32(rdram, table + static_cast<uint32_t>(index) * 4u, &material))
                return false;
            if (tex0FromPacket(rdram, material + 0x20u, tex0))
                return true;
            // Unresolved materials keep a list of TEX0 blocks. The first 8-bit
            // page is the color texture; the CT24 entries are the other layer.
            for (uint32_t off = 0; off + 16u <= 0x180u; off += 8u)
            {
                uint64_t data = 0;
                uint64_t reg = 0;
                if (!readU64(rdram, material + off, &data) || !readU64(rdram, material + off + 8u, &reg))
                    return false;
                if ((reg & 0xFFu) != GS_REG_TEX0_1 || !plausibleTex0(data))
                    continue;
                const uint32_t psm = static_cast<uint32_t>((data >> 20) & 0x3Fu);
                if (psm != 1u && psm != 19u && psm != 27u && psm != 36u && psm != 44u)
                    continue;
                *tex0 = data;
                return true;
            }
            return false;
        }

        bool worldScreen(const WorldVert &v, float screen[4])
        {
            if (!(v.c[3] > 1.0e-3f) || !std::isfinite(v.c[0]) || !std::isfinite(v.c[1]) || !std::isfinite(v.c[2]))
                return false;
            const float inv = 16.0f / v.c[3];
            screen[0] = std::nearbyint(v.c[0] * inv);
            screen[1] = std::nearbyint(v.c[1] * inv);
            screen[2] = std::nearbyint(v.c[2] * inv);
            screen[3] = v.c[3];
            return std::isfinite(screen[0]) && std::isfinite(screen[1]) && std::isfinite(screen[2]) &&
                   screen[0] >= 0.0f && screen[0] <= 65535.0f && screen[1] >= 0.0f && screen[1] <= 65535.0f;
        }

        void writeWorldVert(GS &gs, const WorldVert &v, float x, float y, float z, bool textured)
        {
            const uint32_t r = static_cast<uint32_t>(std::clamp(v.rgba[0], 0.0f, 255.0f));
            const uint32_t gch = static_cast<uint32_t>(std::clamp(v.rgba[1], 0.0f, 255.0f));
            const uint32_t b = static_cast<uint32_t>(std::clamp(v.rgba[2], 0.0f, 255.0f));
            const uint32_t a = static_cast<uint32_t>(std::clamp(v.rgba[3], 0.0f, 255.0f));
            float q = 1.0f;
            float sOut = v.s;
            float tOut = v.t;
            if (textured && v.c[3] > 1.0e-3f)
            {
                q = 1.0f / v.c[3];
                sOut *= q;
                tOut *= q;
            }
            uint32_t qBits = 0;
            std::memcpy(&qBits, &q, sizeof(qBits));
            gs.writeRegister(GS_REG_RGBAQ, r | (gch << 8) | (b << 16) | (a << 24) |
                                               (static_cast<uint64_t>(qBits) << 32));
            if (textured)
            {
                uint32_t sBits = 0;
                uint32_t tBits = 0;
                std::memcpy(&sBits, &sOut, sizeof(sBits));
                std::memcpy(&tBits, &tOut, sizeof(tBits));
                gs.writeRegister(GS_REG_ST, static_cast<uint64_t>(sBits) | (static_cast<uint64_t>(tBits) << 32));
            }
            // z is FTOI4(clipZ/w). The skin microcode does the same multiply, then
            // the GIF packet is XYZF2, and packed XYZF keeps Z>>4. XYZ2 keeps
            // the full integer, so writing z here put the room 16x nearer than
            // the character and the floor hid him.
            const uint32_t iz = (static_cast<uint32_t>(std::clamp(z, 0.0f, 16777215.0f)) >> 4) & 0xFFFFFFu;
            gs.writeRegister(GS_REG_XYZ2, static_cast<uint64_t>(static_cast<uint32_t>(x) & 0xFFFFu) |
                                              (static_cast<uint64_t>(static_cast<uint32_t>(y) & 0xFFFFu) << 16) |
                                              (static_cast<uint64_t>(iz) << 32));
        }

        bool loadClipMatrix(const uint8_t *rdram, R5900Context *ctx, float matrix[4][4])
        {
            uint32_t renderEnv = 0;
            uint32_t camera = 0;
            if (!guestU32(rdram, GPR_U32(ctx, 28) + kRenderEnvGpOffset, &renderEnv) ||
                !guestU32(rdram, renderEnv + 0x14u, &camera))
                return false;
            const uint32_t matrixAddr = camera + 0x190u;
            if (!Ps2FastRangeIsContiguous(matrixAddr & PS2_RAM_MASK, 64u))
                return false;
            std::memcpy(matrix, rdram + (matrixAddr & PS2_RAM_MASK), sizeof(float) * 16u);
            return true;
        }

        // Cells live at model+4, eight bytes each, count at model+8. A cell's
        // uint16 count selects strip records of 0x20 bytes at cell+4. The strip
        // header pointer is at record+0x10. Flag bit 2 is the one AddNormalStrips
        // treats as a render strip. Draw only when every such strip projects, so
        // a miss keeps the original VU kick.
        bool projectWorldStrips(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t model, bool draw)
        {
            uint32_t cellBase = 0;
            uint32_t cellCount = 0;
            uint32_t strips = 0;
            uint32_t culled = 0;
            auto note = [&](const char *why) {
                if (draw)
                    return;
                static int notes = 0;
                if (notes >= 4)
                    return;
                ++notes;
                std::cout << "[kri] world walk " << why
                          << " cells " << cellCount
                          << " strips " << strips << std::endl;
            };
            if (!guestU32(rdram, model + 4u, &cellBase) || !guestU32(rdram, model + 8u, &cellCount))
            {
                note("model header");
                return false;
            }
            if (cellCount == 0u || cellCount > 2048u)
            {
                note("cell count");
                return false;
            }
            float matrix[4][4];
            if (!loadClipMatrix(rdram, ctx, matrix))
            {
                note("clip matrix");
                return false;
            }
            struct DirectDrawScope
            {
                DirectDrawScope() { ++::g_gsDirectDraw; }
                ~DirectDrawScope() { --::g_gsDirectDraw; }
            };
            DirectDrawScope directDrawScope;
            GS *gs = draw ? &runtime->gs() : nullptr;
            struct ViewLock
            {
                float minX = 0.0f;
                float maxX = 65535.0f;
                float minY = 0.0f;
                float maxY = 65535.0f;
                float maxZ = 16777215.0f;
                bool known = false;
            };
            static ViewLock view;
            static int viewDumps = 0;
            const bool dumpView = draw && viewDumps == 0;
            if (draw && gs && !view.known)
            {
                const GSDebugSnapshot snap = gs->getDebugSnapshot();
                const GSContext &gctx = snap.ctx[snap.prim.ctxt ? 1 : 0];
                const uint32_t scissorW = gctx.scissor.x1 > gctx.scissor.x0
                                              ? static_cast<uint32_t>(gctx.scissor.x1 - gctx.scissor.x0)
                                              : 0u;
                const uint32_t scissorH = gctx.scissor.y1 > gctx.scissor.y0
                                              ? static_cast<uint32_t>(gctx.scissor.y1 - gctx.scissor.y0)
                                              : 0u;
                if (gctx.frame.fbw == 8u && scissorW >= 400u && scissorH >= 400u)
                {
                    view.minX = static_cast<float>(gctx.xyoffset.ofx) + static_cast<float>(gctx.scissor.x0) * 16.0f;
                    view.maxX = static_cast<float>(gctx.xyoffset.ofx) + static_cast<float>(gctx.scissor.x1) * 16.0f;
                    view.minY = static_cast<float>(gctx.xyoffset.ofy) + static_cast<float>(gctx.scissor.y0) * 16.0f;
                    view.maxY = static_cast<float>(gctx.xyoffset.ofy) + static_cast<float>(gctx.scissor.y1) * 16.0f;
                    const uint32_t zpsm = static_cast<uint32_t>(gctx.zbuf.psm) | 0x30u;
                    view.maxZ = (zpsm == GS_PSM_Z16 || zpsm == GS_PSM_Z16S) ? 65535.0f
                                : zpsm == GS_PSM_Z24                         ? 16777215.0f
                                                                             : 16777215.0f;
                    view.known = true;
                }
                if (dumpView)
                {
                    ++viewDumps;
                    std::cout << "[kri] layer 2: lower pages 6144 and 4832" << std::endl;
                    std::cout << "[kri] view scissor " << gctx.scissor.x0 << "," << gctx.scissor.y0
                              << " " << gctx.scissor.x1 << "," << gctx.scissor.y1
                              << " ofx " << gctx.xyoffset.ofx << " ofy " << gctx.xyoffset.ofy
                              << " fbw " << gctx.frame.fbw
                              << " fbp " << gctx.frame.fbp
                              << " zpsm " << static_cast<unsigned>(gctx.zbuf.psm)
                              << " maxZ " << view.maxZ << std::endl;
                }
            }
            if (draw && gs && view.known)
            {
                // Scene draws from the game are skipped, including the full-screen
                // clear. Without this, the previous view stays in color and depth,
                // and rotating the camera smears the new frame over it.
                static int clearLogs = 0;
                if (clearLogs < 1)
                {
                    ++clearLogs;
                    std::cout << "[kri] scene clear" << std::endl;
                }
                gs->clearActiveFramebuffer(0u);
            }
            ClipWindow window;
            // screen Z is FTOI4(clipZ/w). XYZF keeps that value >> 4, and the
            // Z16 buffer holds the result up to 65535. Clipping at maxZ/16
            // dropped everything nearer than clipZ/w = 4096, including the
            // floor at the character.
            window.maxZ = view.maxZ;
            if (view.known)
            {
                window.minX = view.minX / 16.0f;
                window.maxX = view.maxX / 16.0f;
                window.minY = view.minY / 16.0f;
                window.maxY = view.maxY / 16.0f;
            }
            auto wayOutside = [&](const WorldVert &v) {
                if (!view.known)
                    return false;
                if (!(v.c[3] > 1.0e-3f) || !std::isfinite(v.c[0]) || !std::isfinite(v.c[1]))
                    return true;
                const float x = v.c[0] / v.c[3] * 16.0f;
                const float y = v.c[1] / v.c[3] * 16.0f;
                constexpr float kFar = 768.0f * 16.0f;
                return x < view.minX - kFar || x > view.maxX + kFar || y < view.minY - kFar || y > view.maxY + kFar;
            };
            int bareLogs = 0;
            float tallSpan = 0.0f;
            uint8_t tallFlags = 0;
            uint32_t tallCount = 0;
            float tallBox[4] = {};
            uint64_t seenTex[256] = {};
            int seenTexCount = 0;
            uint32_t texturedStrips = 0;
            uint64_t activeTex = ~0ull;
            uint32_t texWrites = 0;
            struct HoodAcc
            {
                uint32_t tbp;
                uint32_t n;
                uint32_t strips;
                float r, g, b;
                float min[3], max[3];
                uint8_t pillar, psm;
            };
            static HoodAcc hood[160];
            static int hoodN = 0;
            static bool hoodDone = false;
            for (uint32_t cell = 0; cell < cellCount; ++cell)
            {
                const uint32_t cellAddr = cellBase + cell * 8u;
                uint32_t stripCount = 0;
                uint32_t stripBase = 0;
                if (!Ps2FastRangeIsContiguous(cellAddr & PS2_RAM_MASK, 8u))
                {
                    note("cell unmapped");
                    return false;
                }
                stripCount = *reinterpret_cast<const uint16_t *>(rdram + (cellAddr & PS2_RAM_MASK));
                if (!guestU32(rdram, cellAddr + 4u, &stripBase))
                {
                    note("strip base");
                    return false;
                }
                if (stripCount > 512u)
                {
                    note("strip count");
                    return false;
                }
                for (uint32_t s = 0; s < stripCount; ++s)
                {
                    uint32_t strip = 0;
                    if (!guestU32(rdram, stripBase + s * 0x20u + 0x10u, &strip) ||
                        !Ps2FastRangeIsContiguous(strip & PS2_RAM_MASK, 8u))
                    {
                        note("strip pointer");
                        return false;
                    }
                    const uint8_t *header = rdram + (strip & PS2_RAM_MASK);
                    const uint8_t flags = header[5];
                    const uint32_t count = header[6];
                    if ((flags & 4u) == 0u)
                        continue;
                    if (count < 3u || count > 64u)
                    {
                        note("vert count");
                        return false;
                    }
                    const uint32_t base = stripPosBase(strip, flags);
                    const uint32_t afterPos = align16up(base + count * 12u);
                    const uint32_t rgbaAddr = afterPos + 4u;
                    const uint32_t stAddr = afterPos + count * 4u + 8u;
                    WorldVert verts[64];
                    uint32_t xBit[64] = {};
                    float placeX = 0.0f, placeY = 0.0f, placeZ = 0.0f;
                    float placeMin[3] = {1.0e9f, 1.0e9f, 1.0e9f};
                    float placeMax[3] = {-1.0e9f, -1.0e9f, -1.0e9f};
                    float stMin[2] = {1.0e9f, 1.0e9f};
                    float stMax[2] = {-1.0e9f, -1.0e9f};
                    for (uint32_t i = 0; i < count; ++i)
                    {
                        float xyz[3];
                        if (!guestFloats(rdram, base + i * 12u, xyz))
                        {
                            note("vert read");
                            return false;
                        }
                        placeX += xyz[0];
                        placeY += xyz[1];
                        placeZ += xyz[2];
                        placeMin[0] = std::min(placeMin[0], xyz[0]);
                        placeMin[1] = std::min(placeMin[1], xyz[1]);
                        placeMin[2] = std::min(placeMin[2], xyz[2]);
                        placeMax[0] = std::max(placeMax[0], xyz[0]);
                        placeMax[1] = std::max(placeMax[1], xyz[1]);
                        placeMax[2] = std::max(placeMax[2], xyz[2]);
                        if (Ps2FastRangeIsContiguous((base + i * 12u) & PS2_RAM_MASK, 4u))
                            std::memcpy(&xBit[i], rdram + ((base + i * 12u) & PS2_RAM_MASK), 4u);
                        for (int k = 0; k < 4; ++k)
                            verts[i].c[k] = matrix[0][k] * xyz[0] + matrix[1][k] * xyz[1] + matrix[2][k] * xyz[2] + matrix[3][k];
                        if (!std::isfinite(verts[i].c[0]) || !std::isfinite(verts[i].c[1]) ||
                            !std::isfinite(verts[i].c[2]) || !std::isfinite(verts[i].c[3]))
                        {
                            note("vert project");
                            return false;
                        }
                        verts[i].rgba[0] = 255.0f;
                        verts[i].rgba[1] = 255.0f;
                        verts[i].rgba[2] = 255.0f;
                        verts[i].rgba[3] = 128.0f;
                        if (Ps2FastRangeIsContiguous(rgbaAddr + i * 4u & PS2_RAM_MASK, 4u))
                        {
                            const uint8_t *rgba = rdram + ((rgbaAddr + i * 4u) & PS2_RAM_MASK);
                            verts[i].rgba[0] = rgba[0];
                            verts[i].rgba[1] = rgba[1];
                            verts[i].rgba[2] = rgba[2];
                            verts[i].rgba[3] = rgba[3];
                        }
                        if ((static_cast<int>(verts[i].rgba[0]) | static_cast<int>(verts[i].rgba[1]) |
                             static_cast<int>(verts[i].rgba[2])) == 0)
                        {
                            // Modulate is (texel * color) >> 7, so 128 keeps the texture.
                            // 255 clamps every texel at or above 128 to white.
                            verts[i].rgba[0] = 128.0f;
                            verts[i].rgba[1] = 128.0f;
                            verts[i].rgba[2] = 128.0f;
                        }
                        verts[i].s = 0.0f;
                        verts[i].t = 0.0f;
                        float st[2] = {};
                        if (Ps2FastRangeIsContiguous((stAddr + i * 8u) & PS2_RAM_MASK, 8u))
                        {
                            std::memcpy(st, rdram + ((stAddr + i * 8u) & PS2_RAM_MASK), sizeof(st));
                            if (std::isfinite(st[0]) && std::isfinite(st[1]) &&
                                std::fabs(st[0]) < 1.0e4f && std::fabs(st[1]) < 1.0e4f)
                            {
                                verts[i].s = st[0];
                                verts[i].t = st[1];
                                stMin[0] = std::min(stMin[0], st[0]);
                                stMin[1] = std::min(stMin[1], st[1]);
                                stMax[0] = std::max(stMax[0], st[0]);
                                stMax[1] = std::max(stMax[1], st[1]);
                            }
                        }
                    }
                    if (!draw)
                    {
                        ++strips;
                        continue;
                    }
                    uint64_t tex0 = 0;
                    bool textured = findStripTex0(rdram, model, strip, flags, &tex0);
                    const uint64_t texKey = tex0 & ~(7ull << 61);
                    bool bound = false;
                    auto bindTexture = [&]() {
                        if (bound)
                            return textured;
                        bound = true;
                        if (!textured)
                            return false;
                        bool known = false;
                        for (int n = 0; n < seenTexCount; ++n)
                            known = known || seenTex[n] == texKey;
                        if (!known)
                        {
                            if (seenTexCount >= 256)
                            {
                                textured = false;
                                return false;
                            }
                            seenTex[seenTexCount++] = texKey;
                        }
                        if (texKey != activeTex)
                        {
                            gs->writeRegister(GS_REG_TEX0_1, tex0);
                            uint32_t packet = 0;
                            if ((flags & 1u) != 0u && guestU32(rdram, strip + 0xCu, &packet))
                            {
                                for (uint32_t n = 1; n < 5u; ++n)
                                {
                                    uint64_t data = 0;
                                    uint64_t reg = 0;
                                    if (!readU64(rdram, packet + 0x10u + n * 0x10u, &data) ||
                                        !readU64(rdram, packet + 0x18u + n * 0x10u, &reg))
                                        break;
                                    const uint32_t id = static_cast<uint32_t>(reg & 0xFFu);
                                    if (id == GS_REG_TEX1_1 || id == GS_REG_CLAMP_1)
                                        gs->writeRegister(id, data);
                                }
                            }
                            activeTex = texKey;
                            ++texWrites;
                        }
                        ++texturedStrips;
                        return true;
                    };
                    float screen[64][4];
                    bool allInside = true;
                    float minX = 1.0e9f, maxX = -1.0e9f, minY = 1.0e9f, maxY = -1.0e9f;
                    int onScreen = 0;
                    bool blankWhite = !textured;
                    for (uint32_t i = 0; i < count; ++i)
                    {
                        if (verts[i].rgba[0] < 250.0f || verts[i].rgba[1] < 250.0f || verts[i].rgba[2] < 250.0f)
                            blankWhite = false;
                    }
                    if (blankWhite)
                    {
                        ++culled;
                        continue;
                    }
                    for (uint32_t i = 0; i < count; ++i)
                    {
                        if (!worldScreen(verts[i], screen[i]) || wayOutside(verts[i]) || screen[i][2] > view.maxZ * 16.0f)
                        {
                            allInside = false;
                            continue;
                        }
                        if (screen[i][0] < view.minX || screen[i][0] > view.maxX ||
                            screen[i][1] < view.minY || screen[i][1] > view.maxY)
                        {
                            allInside = false;
                            continue;
                        }
                        ++onScreen;
                        minX = std::min(minX, screen[i][0]);
                        maxX = std::max(maxX, screen[i][0]);
                        minY = std::min(minY, screen[i][1]);
                        maxY = std::max(maxY, screen[i][1]);
                        static float worldZMin[8];
                        static float worldZMax[8];
                        static int worldZN[8] = {};
                        static bool worldZReady = false;
                        if (!worldZReady)
                        {
                            const int band = std::clamp(static_cast<int>(((screen[i][1] - view.minY) / 16.0f) / 56.0f), 0, 7);
                            if (worldZN[band] == 0)
                            {
                                worldZMin[band] = screen[i][2];
                                worldZMax[band] = screen[i][2];
                            }
                            else
                            {
                                worldZMin[band] = std::min(worldZMin[band], screen[i][2]);
                                worldZMax[band] = std::max(worldZMax[band], screen[i][2]);
                            }
                            ++worldZN[band];
                            int seen = 0;
                            for (int b = 0; b < 8; ++b)
                                seen += worldZN[b];
                            if (seen == 4000)
                            {
                                worldZReady = true;
                                std::cout << "[kri] world z bands";
                                for (int b = 0; b < 8; ++b)
                                    std::cout << " " << b << ":" << worldZN[b] << ":" << worldZMin[b] << ".." << worldZMax[b];
                                std::cout << std::endl;
                            }
                        }
                    }
                    if (dumpView && onScreen >= 2 && (maxY - minY) > tallSpan)
                    {
                        tallSpan = maxY - minY;
                        tallFlags = flags;
                        tallCount = count;
                        tallBox[0] = minX;
                        tallBox[1] = maxX;
                        tallBox[2] = minY;
                        tallBox[3] = maxY;
                    }
                    if (dumpView && !textured && bareLogs < 8)
                    {
                        ++bareLogs;
                        uint16_t index = 0;
                        if (Ps2FastRangeIsContiguous(strip & PS2_RAM_MASK, 2u))
                            index = *reinterpret_cast<const uint16_t *>(rdram + (strip & PS2_RAM_MASK));
                        std::cout << "[kri] bare strip flags " << static_cast<unsigned>(flags)
                                  << " kind " << static_cast<unsigned>(header[7])
                                  << " count " << count
                                  << " index " << index
                                  << " rgba " << verts[0].rgba[0] << "," << verts[0].rgba[1] << "," << verts[0].rgba[2]
                                  << " st " << verts[0].s << "," << verts[0].t
                                  << " span " << (onScreen >= 2 ? (maxX - minX) : 0.0f) << "x"
                                  << (onScreen >= 2 ? (maxY - minY) : 0.0f)
                                  << std::endl;
                    }
                    auto faceWhite = [](const WorldVert &a, const WorldVert &b, const WorldVert &c) {
                        auto white = [](const WorldVert &v) {
                            return v.rgba[0] >= 250.0f && v.rgba[1] >= 250.0f && v.rgba[2] >= 250.0f;
                        };
                        return white(a) && white(b) && white(c);
                    };
                    // The low bit of a vertex's X is a strip seam. DrawNormalStrip
                    // skips the triangle that would join that vertex to the two
                    // before it, which is how a strip restarts without a bridge.
                    auto faceSeam = [&](uint32_t i) {
                        return (xBit[i + 2u] & 1u) != 0u;
                    };
                    const uint32_t tbp = static_cast<uint32_t>(tex0 & 0x3FFFu);
                    if (draw && textured)
                    {
                        // PS2X_KRI_STRIPDUMP=1 prints the raw words of a few strips
                        // per texture page, to read the VIF layout from.
                        static const bool stripDump = []
                        {
                            const char *value = std::getenv("PS2X_KRI_STRIPDUMP");
                            return value && value[0] == '1';
                        }();
                        static uint32_t dumpedTbp[8] = {};
                        static int dumpedCount[8] = {};
                        static int dumpedN = 0;
                        const bool wanted = tbp == 5184u || tbp == 4800u || tbp == 2528u || tbp == 11572u || tbp == 1600u;
                        if (stripDump && wanted)
                        {
                            int slot = -1;
                            for (int n = 0; n < dumpedN; ++n)
                            {
                                if (dumpedTbp[n] == tbp)
                                    slot = n;
                            }
                            if (slot < 0 && dumpedN < 8)
                            {
                                slot = dumpedN++;
                                dumpedTbp[slot] = tbp;
                            }
                            if (slot >= 0 && dumpedCount[slot] < 2)
                            {
                                ++dumpedCount[slot];
                                const uint32_t words = (stAddr + count * 8u + 48u - strip) / 4u;
                                std::cout << "[kri] strip tbp " << tbp << " at " << std::hex << strip << " flags "
                                          << static_cast<unsigned>(flags) << std::dec << " count " << count << " kind "
                                          << static_cast<unsigned>(header[7]) << " pos +" << (base - strip) << " rgba +"
                                          << (rgbaAddr - strip) << " st +" << (stAddr - strip) << std::hex;
                                for (uint32_t w = 0; w < words && w < 400u; ++w)
                                {
                                    uint32_t value = 0;
                                    if (!guestU32(rdram, strip + w * 4u, &value))
                                        break;
                                    if ((w % 8u) == 0u)
                                        std::cout << "\n[kri]   +" << (w * 4u) << ":";
                                    std::cout << " " << value;
                                }
                                std::cout << std::dec << std::endl;
                            }
                        }
                    }
                    const bool pillarTex = textured && (tbp == 1056u || tbp == 1120u || tbp == 1184u || tbp == 1248u ||
                                                         tbp == 1600u || tbp == 3648u || tbp == 3680u || tbp == 3744u ||
                                                         tbp == 3808u || tbp == 4512u || tbp == 11204u || tbp == 11220u ||
                                                         tbp == 11236u || tbp == 11252u || tbp == 11316u || tbp == 11340u ||
                                                         tbp == 11356u || tbp == 11436u || tbp == 5024u || tbp == 5056u ||
                                                         tbp == 5184u || tbp == 5248u || tbp == 5568u || tbp == 5824u ||
                                                         tbp == 6080u || tbp == 11540u || tbp == 11572u || tbp == 64u ||
                                                         tbp == 1312u || tbp == 1376u || tbp == 11588u || tbp == 384u ||
                                                         tbp == 896u || tbp == 1664u || tbp == 11044u || tbp == 11076u ||
                                                         tbp == 11556u || tbp == 1536u || tbp == 1632u || tbp == 1888u ||
                                                         tbp == 1952u || tbp == 1792u || tbp == 2592u || tbp == 2336u ||
                                                         tbp == 2400u || tbp == 2944u || tbp == 2880u || tbp == 4960u ||
                                                         tbp == 5504u || tbp == 2272u || tbp == 2144u || tbp == 3200u ||
                                                         tbp == 448u || tbp == 11652u || tbp == 11708u || tbp == 256u ||
                                                         tbp == 128u || tbp == 192u || tbp == 2528u || tbp == 2016u ||
                                                         tbp == 1440u || tbp == 2464u || tbp == 832u || tbp == 5760u ||
                                                         tbp == 0u || tbp == 320u || tbp == 2848u || tbp == 512u ||
                                                         tbp == 4992u || tbp == 4928u || tbp == 5120u || tbp == 5088u ||
                                                         tbp == 11156u || tbp == 11188u || tbp == 576u || tbp == 11796u ||
                                                         tbp == 6016u || tbp == 2656u || tbp == 11836u || tbp == 4672u ||
                                                         tbp == 5440u || tbp == 5696u || tbp == 11172u || tbp == 11788u ||
                                                         tbp == 4608u || tbp == 3072u || tbp == 4864u ||
                                                         tbp == 11620u || tbp == 11460u || tbp == 4768u || tbp == 4480u ||
                                                         tbp == 2976u || tbp == 2080u || tbp == 5952u || tbp == 768u ||
                                                         tbp == 3008u || tbp == 5888u ||
                                                         tbp == 5632u || tbp == 11700u || tbp == 4544u || tbp == 5312u ||
                                                         tbp == 6752u || tbp == 928u || tbp == 11668u || tbp == 6720u ||
                                                         tbp == 640u ||
                                                         tbp == 11108u || tbp == 1856u || tbp == 7104u || tbp == 1696u ||
                                                         tbp == 6912u || tbp == 1760u || tbp == 11124u || tbp == 11812u ||
                                                         tbp == 11140u || tbp == 11148u || tbp == 992u ||
                                                         tbp == 6144u || tbp == 4832u ||
                                                         tbp == 3136u || tbp == 3264u || tbp == 3328u || tbp == 3360u ||
                                                         tbp == 3424u || tbp == 3520u || tbp == 3584u ||
                                                         tbp == 4800u || tbp == 1504u);
                    if (draw)
                    {
                        const float ax = placeX / static_cast<float>(count);
                        const float ay = placeY / static_cast<float>(count);
                        const float az = placeZ / static_cast<float>(count);
                        const bool onHood = ax > -22.0f && ax < 0.0f && ay > 9.0f && ay < 20.0f && az > -5.0f && az < 6.0f;
                        if (!hoodDone && onHood)
                        {
                            float r = 0.0f, gch = 0.0f, b = 0.0f;
                            for (uint32_t i = 0; i < count; ++i)
                            {
                                r += verts[i].rgba[0];
                                gch += verts[i].rgba[1];
                                b += verts[i].rgba[2];
                            }
                            HoodAcc *rec = nullptr;
                            for (int n = 0; n < hoodN; ++n)
                            {
                                if (hood[n].tbp == tbp)
                                    rec = &hood[n];
                            }
                            if (!rec && hoodN < 160)
                            {
                                rec = &hood[hoodN++];
                                rec->tbp = tbp;
                                rec->n = 0;
                                rec->strips = 0;
                                rec->r = rec->g = rec->b = 0.0f;
                                rec->min[0] = rec->min[1] = rec->min[2] = 1.0e9f;
                                rec->max[0] = rec->max[1] = rec->max[2] = -1.0e9f;
                                rec->pillar = pillarTex ? 1u : 0u;
                                rec->psm = static_cast<uint8_t>((tex0 >> 20) & 0x3Fu);
                            }
                            if (rec)
                            {
                                rec->n += count;
                                rec->strips += 1u;
                                rec->r += r;
                                rec->g += gch;
                                rec->b += b;
                                for (int k = 0; k < 3; ++k)
                                {
                                    rec->min[k] = std::min(rec->min[k], placeMin[k]);
                                    rec->max[k] = std::max(rec->max[k], placeMax[k]);
                                }
                            }
                        }
                    }
                    // A strip whose vertices are all 255 was skipped, so its
                    // texture never showed. 128 is full brightness in modulate.
                    // Large sheets stay skipped; those covered the stone wall.
                    // The hood page is already textured, but its vertices sit
                    // near 200 or 255, and modulate (texel * color) >> 7 blows
                    // that out to a flat white. 128 keeps the plaster.
                    // 5184 is the hood face. 4800 is the same shape, one step
                    // back, stored fully white so the white-face skip dropped it.
                    const bool hoodSheet = tbp == 5184u || tbp == 4800u;
                    if (pillarTex && onScreen >= 2 &&
                        (hoodSheet || ((maxX - minX) < 1400.0f && (maxY - minY) < 1400.0f)))
                    {
                        for (uint32_t i = 0; i < count; ++i)
                        {
                            const bool white = verts[i].rgba[0] >= 250.0f && verts[i].rgba[1] >= 250.0f && verts[i].rgba[2] >= 250.0f;
                            const bool hot = verts[i].rgba[0] >= 160.0f && verts[i].rgba[1] >= 160.0f && verts[i].rgba[2] >= 160.0f;
                            if (!white && !(hoodSheet && hot))
                                continue;
                            verts[i].rgba[0] = 128.0f;
                            verts[i].rgba[1] = 128.0f;
                            verts[i].rgba[2] = 128.0f;
                        }
                    }
                    bool emitted = false;
                    if (allInside)
                    {
                        bool split = hoodSheet;
                        for (uint32_t i = 0; i + 2u < count; ++i)
                            split = split || faceWhite(verts[i], verts[i + 1u], verts[i + 2u]) || faceSeam(i);
                        const bool useTex = pillarTex && bindTexture();
                        const uint64_t primBits = (1ull << 3) | (useTex ? (1ull << 4) : 0ull);
                        if (!split)
                        {
                            gs->writeRegister(GS_REG_PRIM, GS_PRIM_TRISTRIP | primBits);
                            for (uint32_t i = 0; i < count; ++i)
                                writeWorldVert(*gs, verts[i], screen[i][0], screen[i][1], screen[i][2], useTex);
                            emitted = true;
                        }
                        else
                        {
                            for (uint32_t i = 0; i + 2u < count; ++i)
                            {
                                if (faceSeam(i) || faceWhite(verts[i], verts[i + 1u], verts[i + 2u]))
                                    continue;
                                if (hoodSheet)
                                {
                                    static int hoodTris = 0;
                                    if (hoodTris < 24)
                                    {
                                        ++hoodTris;
                                        const float minx = std::min(screen[i][0], std::min(screen[i + 1u][0], screen[i + 2u][0]));
                                        const float maxx = std::max(screen[i][0], std::max(screen[i + 1u][0], screen[i + 2u][0]));
                                        const float miny = std::min(screen[i][1], std::min(screen[i + 1u][1], screen[i + 2u][1]));
                                        const float maxy = std::max(screen[i][1], std::max(screen[i + 1u][1], screen[i + 2u][1]));
                                        std::cout << "[kri] htri " << ((maxx - minx) / 16.0f) << "x" << ((maxy - miny) / 16.0f)
                                                  << " z " << (screen[i][2] / 16.0f) << ","
                                                  << (screen[i + 1u][2] / 16.0f) << ","
                                                  << (screen[i + 2u][2] / 16.0f) << std::endl;
                                    }
                                }
                                gs->writeRegister(GS_REG_PRIM, GS_PRIM_TRIANGLE | primBits);
                                for (uint32_t v = 0; v < 3u; ++v)
                                    writeWorldVert(*gs, verts[i + v], screen[i + v][0], screen[i + v][1], screen[i + v][2], useTex);
                                emitted = true;
                            }
                        }
                    }
                    else
                    {
                        for (uint32_t i = 0; i + 2u < count; ++i)
                        {
                            if (faceSeam(i))
                                continue;
                            WorldVert tri[3] = {verts[i], verts[i + 1u], verts[i + 2u]};
                            if (faceWhite(tri[0], tri[1], tri[2]))
                                continue;
                            if (wayOutside(tri[0]) || wayOutside(tri[1]) || wayOutside(tri[2]))
                                continue;
                            WorldVert clipped[12];
                            const int n = clipPolygon(tri, 3, clipped, window);
                            if (n < 3)
                                continue;
                            for (int fan = 1; fan + 1 < n; ++fan)
                            {
                                float faceScreen[3][4];
                                const WorldVert face[3] = {clipped[0], clipped[fan], clipped[fan + 1]};
                                if (faceWhite(face[0], face[1], face[2]))
                                    continue;
                                bool ok = true;
                                for (int v = 0; v < 3; ++v)
                                    ok = worldScreen(face[v], faceScreen[v]) && ok;
                                if (ok && view.known)
                                {
                                    for (int v = 0; v < 3; ++v)
                                    {
                                        if (faceScreen[v][0] < view.minX - 64.0f || faceScreen[v][0] > view.maxX + 64.0f ||
                                            faceScreen[v][1] < view.minY - 64.0f || faceScreen[v][1] > view.maxY + 64.0f)
                                            ok = false;
                                    }
                                }
                                if (!ok)
                                    continue;
                                const bool useTex = pillarTex && bindTexture();
                                const uint64_t primBits = (1ull << 3) | (useTex ? (1ull << 4) : 0ull);
                                gs->writeRegister(GS_REG_PRIM, GS_PRIM_TRIANGLE | primBits);
                                for (int v = 0; v < 3; ++v)
                                    writeWorldVert(*gs, face[v], faceScreen[v][0], faceScreen[v][1], faceScreen[v][2], useTex);
                                emitted = true;
                            }
                        }
                    }
                    if (!emitted)
                    {
                        ++culled;
                        continue;
                    }
                    ++strips;
                }
            }
            if (dumpView)
            {
                std::cout << "[kri] tall strip flags " << static_cast<unsigned>(tallFlags)
                          << " count " << tallCount
                          << " x " << tallBox[0] << ".." << tallBox[1]
                          << " y " << tallBox[2] << ".." << tallBox[3]
                          << " span " << tallSpan << std::endl;
            }
            if (draw && !hoodDone && hoodN > 0)
            {
                hoodDone = true;
                for (int a = 0; a < hoodN; ++a)
                {
                    int best = a;
                    float bestVol = -1.0f;
                    for (int n = a; n < hoodN; ++n)
                    {
                        const float vol = (hood[n].max[0] - hood[n].min[0]) *
                                          (hood[n].max[1] - hood[n].min[1]) *
                                          (hood[n].max[2] - hood[n].min[2]);
                        if (vol > bestVol)
                        {
                            bestVol = vol;
                            best = n;
                        }
                    }
                    if (best != a)
                    {
                        const HoodAcc swap = hood[a];
                        hood[a] = hood[best];
                        hood[best] = swap;
                    }
                }
                const int show = std::min(hoodN, 24);
                for (int n = 0; n < show; ++n)
                {
                    const HoodAcc &rec = hood[n];
                    const float inv = rec.n ? 1.0f / static_cast<float>(rec.n) : 0.0f;
                    std::cout << "[kri] hood " << rec.tbp
                              << " pillar " << static_cast<unsigned>(rec.pillar)
                              << " psm " << static_cast<unsigned>(rec.psm)
                              << " strips " << rec.strips
                              << " n " << rec.n
                              << " rgba " << (rec.r * inv) << "," << (rec.g * inv) << "," << (rec.b * inv)
                              << " ext " << (rec.max[0] - rec.min[0]) << ","
                              << (rec.max[1] - rec.min[1]) << ","
                              << (rec.max[2] - rec.min[2])
                              << " at " << ((rec.min[0] + rec.max[0]) * 0.5f) << ","
                              << ((rec.min[1] + rec.max[1]) * 0.5f) << ","
                              << ((rec.min[2] + rec.max[2]) * 0.5f)
                              << std::endl;
                }
            }
            if (draw && strips != 0u)
            {
                const uint32_t previous = g_directWorldStrips;
                g_directWorldStrips += strips;
                if (previous == 0u || (previous / 20000u) != (g_directWorldStrips / 20000u))
                {
                    std::cout << "[kri] direct world strips " << g_directWorldStrips
                              << " culled " << culled
                              << " textured " << texturedStrips
                              << " materials " << seenTexCount
                              << " tex writes " << texWrites
                              << " kicks skipped " << g_skippedWorldKicks
                              << " fallback " << g_directWorldFallback << std::endl;
                }
            }
            if (strips == 0u)
                note("no flag4 strips");
            return strips != 0u;
        }

        void directEnableDmac(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // Replacing the kick with a return-without-start stalls the frame
            // waiting for DMA completion. An END tag with no payload still
            // completes, and it does not submit the VU mesh.
            if (ctx)
                ps2NoteVif1Origin(GPR_U32(ctx, 31));
            if (g_skipWorldKick && ctx && runtime && GPR_U32(ctx, 31) == kWorldKickReturn)
            {
                const uint32_t tadr = runtime->Load32(rdram, ctx, 0x10009030u);
                if (Ps2FastRangeIsContiguous(tadr & PS2_RAM_MASK, 16u))
                {
                    uint32_t *tag = reinterpret_cast<uint32_t *>(rdram + (tadr & PS2_RAM_MASK));
                    static int logs = 0;
                    if (logs < 2)
                    {
                        ++logs;
                        std::cout << "[kri] world kick tadr " << std::hex << tadr
                                  << " was " << tag[0] << std::dec << std::endl;
                    }
                    tag[0] = 0x70000000u;
                    tag[1] = 0u;
                    tag[2] = 0u;
                    tag[3] = 0u;
                    ++g_skippedWorldKicks;
                }
            }
            if (g_enableDmac)
                g_enableDmac(rdram, ctx, runtime);
        }

        // Project the model's render strips into the current framebuffer. When
        // strips land in range, the VIF1 kick at 0x3274f8 is turned into an
        // empty END so those triangles are not drawn twice.
        void directDrawModel(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_skipWorldKick = false;
            g_worldDrawn = false;
            g_worldModel = 0;
            const uint32_t model = ctx ? GPR_U32(ctx, 4) : 0u;
            // The probe only checks that the strips are readable. The inn model
            // does not change, so repeating it every frame reads the mesh twice.
            static uint32_t provenModel = 0;
            const bool proven = model != 0u && model == provenModel;
            if (rdram && ctx && runtime && model != 0u &&
                (proven || projectWorldStrips(rdram, ctx, runtime, model, false)) &&
                projectWorldStrips(rdram, ctx, runtime, model, true))
            {
                provenModel = model;
                g_skipWorldKick = true;
                g_worldModel = model;
            }
            else if (model != 0u)
            {
                ++g_directWorldFallback;
            }
            if (g_drawModel)
                g_drawModel(rdram, ctx, runtime);
        }

        void directDrawSkin(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            ++::g_gsDirectDraw;
            if (g_drawSkin)
                g_drawSkin(rdram, ctx, runtime);
            --::g_gsDirectDraw;
        }

        void directDrawSkinQuick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            ++::g_gsDirectDraw;
            if (g_drawSkinQuick)
                g_drawSkinQuick(rdram, ctx, runtime);
            --::g_gsDirectDraw;
        }

        void directDrawObject2(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            ++::g_gsDirectDraw;
            if (g_drawObject2)
                g_drawObject2(rdram, ctx, runtime);
            --::g_gsDirectDraw;
        }

        void installDebugHooks(PS2Runtime &runtime)
        {
            if (const char *value = std::getenv("PS2X_KRI_LEVEL"); value && value[0] != '\0')
                g_startLevel = std::atoi(value);
            if (const char *log2 = std::getenv("PS2X_KRI_LOG2"); !(log2 && log2[0] == '0'))
            {
                g_logf = runtime.lookupFunction(kLogf);
                if (g_logf)
                    runtime.registerFunction(kLogf, logfHook);
            }
            g_updateJoint = runtime.lookupFunction(kUpdateJoint);
            if (g_updateJoint)
                runtime.registerFunction(kUpdateJoint, updateJointHook);
            g_preDraw = runtime.lookupFunction(kPreDraw);
            if (g_preDraw)
                runtime.registerFunction(kPreDraw, preDrawHook);
            g_doLevel = runtime.lookupFunction(kDoLevel);
            if (g_doLevel)
                runtime.registerFunction(kDoLevel, doLevelHook);
            g_initInitialImage = runtime.lookupFunction(kInitInitialImage);
            if (g_initInitialImage)
                runtime.registerFunction(kInitInitialImage, initInitialImageHook);
            g_getLevelInfo = runtime.lookupFunction(kGetLevelInfo);
            if (g_getLevelInfo)
                runtime.registerFunction(kGetLevelInfo, getLevelInfoHook);

            if (const char *v = std::getenv("PS2X_KRI_VBLANK_WAIT"); !(v && v[0] == '0'))
            {
                g_endFrame2 = runtime.lookupFunction(kEndFrame2);
                if (g_endFrame2)
                    runtime.registerFunction(kEndFrame2, endFrame2Hook);
            }
            g_showConsole = runtime.lookupFunction(kShowConsole);
            if (g_showConsole)
                runtime.registerFunction(kShowConsole, showConsoleHook);
            {
                auto hook = [&](auto index)
                {
                    constexpr int I = decltype(index)::value;
                    g_fieldReadHooks[I].orig = runtime.lookupFunction(g_fieldReadHooks[I].addr);
                    if (g_fieldReadHooks[I].orig)
                        runtime.registerFunction(g_fieldReadHooks[I].addr, fieldReadHook<I>);
                };
                hook(std::integral_constant<int, 0>{});
                hook(std::integral_constant<int, 1>{});
            }

            // The game's collision overlay (envYModel+0x63AC), from the options menu.
            {
                g_envModelDraw = runtime.lookupFunction(0x326368u);
                if (g_envModelDraw)
                    runtime.registerFunction(0x326368u, envModelDrawColl);
            }
            // Widescreen (display aspect wider than 4:3, PS2X_ASPECT or the
            // options menu): the hooks follow the setting and do nothing at 4:3.
            g_splashKillSprites = runtime.lookupFunction(kSplashKillSprites);
            if (g_splashKillSprites)
                runtime.registerFunction(kSplashKillSprites, splashKillSpritesHook);
            g_cameraBuild = runtime.lookupFunction(kCameraBuild);
            g_spriteDraw = runtime.lookupFunction(kSpriteDraw);
            g_spriteDrawTextured = runtime.lookupFunction(kSpriteDrawTextured);
            if (g_cameraBuild && g_spriteDraw && g_spriteDrawTextured)
            {
                runtime.registerFunction(kCameraBuild, cameraBuildHook);
                for (uint32_t resume : kCameraBuildResume)
                    runtime.registerFunction(resume, cameraBuildHook);
                g_updateViewBox = runtime.lookupFunction(kUpdateViewBox);
                if (g_updateViewBox)
                    runtime.registerFunction(kUpdateViewBox, updateViewBoxHook);
                g_calcClipMatrices = runtime.lookupFunction(kCalcClipMatrices);
                if (g_calcClipMatrices)
                    runtime.registerFunction(kCalcClipMatrices, calcClipMatricesHook);
                runtime.registerFunction(kSpriteDraw, spriteDrawHook);
                runtime.registerFunction(kSpriteDrawTextured, spriteDrawTexturedHook);
            }

            // Frame rate cap (PS2X_KRI_FPS or the options menu) is the gameplay
            // vblank rate, set at every EndFrame; movies keep 60 Hz.
            g_movieInit = runtime.lookupFunction(kMovieInit);
            g_movieDestroy = runtime.lookupFunction(kMovieDestroy);
            if (g_movieInit && g_movieDestroy)
            {
                runtime.registerFunction(kMovieInit, movieInitHook);
                runtime.registerFunction(kMovieDestroy, movieDestroyHook);
            }
            {
                auto hook = [&](auto index)
                {
                    constexpr int I = decltype(index)::value;
                    g_loadIndicatorHooks[I].orig = runtime.lookupFunction(g_loadIndicatorHooks[I].addr);
                    if (g_loadIndicatorHooks[I].orig)
                        runtime.registerFunction(g_loadIndicatorHooks[I].addr, loadIndicatorHook<I>);
                };
                hook(std::integral_constant<int, 0>{});
                hook(std::integral_constant<int, 1>{});
                hook(std::integral_constant<int, 2>{});
                hook(std::integral_constant<int, 3>{});
            }
            // Game time follows the host clock unless PS2X_KRI_DT says otherwise
            // (=0: the original vblank count, =<hz>: a fixed slice).
            const char *dt = std::getenv("PS2X_KRI_DT");
            if (dt == nullptr || dt[0] == '\0')
                dt = "host";
            g_endFrame = runtime.lookupFunction(kEndFrame);
            if (g_endFrame)
            {
                runtime.registerFunction(kEndFrame, endFrameHook);
                runtime.registerFunction(kEndFrameResume1, endFrameHook);
                runtime.registerFunction(kEndFrameResume2, endFrameHook);
                g_replaceDt = dt[0] != '0';
                const double hz = std::atof(dt);
                g_fixedDt = hz > 0.0 ? 1.0 / hz : 0.0;
                if (!g_replaceDt)
                    std::cout << "[kri] PS2X_KRI_DT=0: frame slice from the vblank count" << std::endl;
                else if (g_fixedDt > 0.0)
                    std::cout << "[kri] PS2X_KRI_DT: fixed frame slice 1/" << hz << " s" << std::endl;
            }

            if (const char *trace = std::getenv("PS2X_KRI_SNDCD_TRACE"); trace && trace[0] == '1')
            {
                g_sndCdRead = runtime.lookupFunction(kSndCdRead);
                g_sndCdSync = runtime.lookupFunction(kSndCdSync);
                if (g_sndCdRead && g_sndCdSync)
                {
                    runtime.registerFunction(kSndCdRead, sndCdReadHook);
                    runtime.registerFunction(kSndCdSync, sndCdSyncHook);
                }
            }

            const char *skipMovies = std::getenv("PS2X_KRI_SKIP_MOVIES");
            g_skipMovies = skipMovies && skipMovies[0] == '1';
            g_skipBoot = g_startLevel >= 0 || g_skipMovies;
            g_bootSequence = runtime.lookupFunction(kShowBootSequence);
            if (g_bootSequence)
                runtime.registerFunction(kShowBootSequence, noBootSequence);
            hookIntroParts(runtime, std::make_index_sequence<kIntroParts.size()>{});
            g_preLevelMovie = runtime.lookupFunction(kGetPreLevelMovie);
            if (g_preLevelMovie)
                runtime.registerFunction(kGetPreLevelMovie, noPreLevelMovie);

            g_cameraCollide = runtime.lookupFunction(kCameraCollide);
            if (g_cameraCollide)
                runtime.registerFunction(kCameraCollide, cameraCollideHook);

            const char *direct = std::getenv("PS2X_KRI_DIRECT");
            if (direct && direct[0] == '1')
            {
                g_drawStrip = runtime.lookupFunction(kDrawStrip);
                if (g_drawStrip)
                {
                    runtime.registerFunction(kDrawStrip, directDrawStrip);
                    std::cout << "[kri] PS2X_KRI_DIRECT: DrawStrip uses the model matrix at +0x3770" << std::endl;
                }
                g_drawModel = runtime.lookupFunction(kDrawModel);
                if (g_drawModel)
                {
                    runtime.registerFunction(kDrawModel, directDrawModel);
                    std::cout << "[kri] PS2X_KRI_DIRECT: Draw projects cell strips and skips the world VIF kick" << std::endl;
                }
                g_enableDmac = runtime.lookupFunction(kEnableDmac);
                if (g_enableDmac)
                    runtime.registerFunction(kEnableDmac, directEnableDmac);
                g_addNormalStrips = runtime.lookupFunction(kAddNormalStrips);
                if (g_addNormalStrips)
                {
                    runtime.registerFunction(kAddNormalStrips, directAddNormalStrips);
                    std::cout << "[kri] PS2X_KRI_DIRECT: AddNormalStrips uses the clip matrix at +0x190" << std::endl;
                }
                g_primDrawTri = runtime.lookupFunction(kPrimDrawTri);
                if (g_primDrawTri)
                {
                    runtime.registerFunction(kPrimDrawTri, directPrimDrawTri);
                    std::cout << "[kri] PS2X_KRI_DIRECT: primDrawTri uses matrixRotTransPers on the GS" << std::endl;
                }
                g_drawSkin = runtime.lookupFunction(kDrawSkin);
                if (g_drawSkin)
                    runtime.registerFunction(kDrawSkin, directDrawSkin);
                g_drawSkinQuick = runtime.lookupFunction(kDrawSkinQuick);
                if (g_drawSkinQuick)
                    runtime.registerFunction(kDrawSkinQuick, directDrawSkinQuick);
                g_drawObject2 = runtime.lookupFunction(kDrawObject2);
                if (g_drawObject2)
                    runtime.registerFunction(kDrawObject2, directDrawObject2);
                std::cout << "[kri] layer 3: skin and object draws pass through" << std::endl;
            }
        }
    }

    std::filesystem::path getExecutablePath(int argc, char *argv[])
    {
        if (argc >= 2 && argv[1] && argv[1][0] != '\0')
        {
            std::cout << "Using argv boot path" << std::endl;
            return std::filesystem::path(argv[1]);
        }
#if defined(PS2X_DEFAULT_BOOT_ELF)
        std::cout << "Using default boot file" << std::endl;
        const std::filesystem::path configuredPath = std::filesystem::path(PS2X_DEFAULT_BOOT_ELF);
#if defined(PLATFORM_VITA)
        return configuredPath;
#endif
        if (configuredPath.is_absolute())
        {
            return configuredPath;
        }
        return (std::filesystem::current_path() / configuredPath).lexically_normal();
#else
        throw std::runtime_error("Unable to determine executable path. Pass the guest ELF as argv[1] or define PS2X_DEFAULT_BOOT_ELF.");
#endif
    }
}

#if defined(PS2X_X11)
extern "C" int XInitThreads(); // X11/Xlib.h has names raylib uses too
#endif

[[maybe_unused]] static void setEnvironment(const char *name, const char *value)
{
#if defined(_WIN32)
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

// PS2X_GS_REPLAY=<capture dir> replays a PS2X_GS_CAPTURE recording through a
// standalone GS instead of booting the game. PS2X_GS_GPU picks the raster
// (Vulkan by default, 0 for the CPU reference); presentation always uses the
// CPU display path, so two replays differ only in how they drew. Each vsync
// writes <dir>/replay_<gpu|cpu>_<n>.ppm. PS2X_GS_REPLAY_STOP=<n> stops after
// n input events and writes the frame as it stands (for bisecting a draw).
static int runGsReplay(const std::filesystem::path &dir)
{
#if defined(_WIN32) || defined(PS2X_X11)
    setEnvironment("PS2X_GS_GPU_PRESENT", "0");
    // The capture holds the raw GS stream; the Kri layer filter would drop
    // scene draws a second time.
    if (!std::getenv("PS2X_KRI_RAW"))
        setEnvironment("PS2X_KRI_RAW", "1");
#endif
    const char *gpuEnv = std::getenv("PS2X_GS_GPU");
    const std::string tag = (gpuEnv && gpuEnv[0] == '0') ? "cpu" : "gpu";
    uint64_t stopAfter = UINT64_MAX;
    if (const char *stop = std::getenv("PS2X_GS_REPLAY_STOP"); stop && stop[0] != '\0')
        stopAfter = std::strtoull(stop, nullptr, 10);

    std::ifstream vramFile(dir / "vram.bin", std::ios::binary);
    std::ifstream events(dir / "events.bin", std::ios::binary);
    if (!vramFile || !events)
    {
        std::cerr << "[gs:replay] missing vram.bin or events.bin in " << dir.string() << std::endl;
        return 1;
    }
    std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
    vramFile.read(reinterpret_cast<char *>(vram.data()), static_cast<std::streamsize>(vram.size()));

    GSRegisters regs{};
    GS gs;
    // Unthreaded, so every present sees all the draws before it.
    // PS2X_GS_REPLAY_THREADED=1 goes through the command queue like the game
    // does, and empties it before each present.
    std::unique_ptr<GSRasterBackend> backend = std::make_unique<GSCpuBackend>();
    const char *threadedEnv = std::getenv("PS2X_GS_REPLAY_THREADED");
    const bool threaded = threadedEnv && threadedEnv[0] == '1';
    if (threaded)
        backend = std::make_unique<GSThreadedBackend>(std::move(backend));
    GSRasterBackend *const backendRaw = backend.get();
    gs.setRasterBackend(std::move(backend));
    gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

    uint32_t frameIndex = 0u;
    const auto writeFrame = [&](const std::string &name)
    {
        gs.latchHostPresentationFrame();
        if (threaded)
        {
            // The first latch only queued this frame's present.
            backendRaw->WaitIdle();
            gs.latchHostPresentationFrame();
        }
        std::vector<uint8_t> pixels;
        uint32_t width = 0u;
        uint32_t height = 0u;
        if (!gs.copyLatchedHostPresentationFrame(pixels, width, height) || width == 0u || height == 0u)
        {
            std::cerr << "[gs:replay] no frame for " << name << std::endl;
            return;
        }
        const size_t stride = pixels.size() / height;
        std::ofstream out(dir / (name + ".ppm"), std::ios::binary);
        out << "P6\n" << width << " " << height << "\n255\n";
        std::vector<char> rgb(static_cast<size_t>(width) * height * 3u);
        for (size_t y = 0; y < height; ++y)
            for (size_t x = 0; x < width; ++x)
                for (size_t c = 0; c < 3u; ++c)
                    rgb[(y * width + x) * 3u + c] = static_cast<char>(pixels[y * stride + x * 4u + c]);
        out.write(rgb.data(), static_cast<std::streamsize>(rgb.size()));
        std::cerr << "[gs:replay] wrote " << name << ".ppm " << width << "x" << height << std::endl;
    };

    const auto readBytes = [&](void *dst, size_t size)
    {
        events.read(static_cast<char *>(dst), static_cast<std::streamsize>(size));
        return static_cast<size_t>(events.gcount()) == size;
    };
    std::vector<uint8_t> payload;
    const auto readPayload = [&]()
    {
        uint32_t size = 0u;
        if (!readBytes(&size, sizeof(size)))
            return false;
        payload.resize(size);
        return size == 0u || readBytes(payload.data(), size);
    };

    uint64_t count = 0u;
    bool haveFrame = false;
    for (;;)
    {
        uint8_t kind = 0u;
        if (!readBytes(&kind, 1u))
            break;
        if (kind == 5u)
        {
            uint64_t fields[8] = {};
            if (!readBytes(fields, sizeof(fields)))
                break;
            if (haveFrame)
                writeFrame("replay_" + tag + "_" + std::to_string(frameIndex++));
            regs.vsyncTick.store(fields[0], std::memory_order_release);
            regs.pmode = fields[1];
            regs.smode2 = fields[2];
            regs.dispfb1 = fields[3];
            regs.display1 = fields[4];
            regs.dispfb2 = fields[5];
            regs.display2 = fields[6];
            regs.bgcolor = fields[7];
            haveFrame = true;
            continue;
        }
        if (count >= stopAfter)
            break;
        switch (kind)
        {
        case 1u:
            if (!readPayload())
                return 1;
            gs.processGIFPacket(payload.data(), static_cast<uint32_t>(payload.size()));
            break;
        case 2u:
            if (!readPayload())
                return 1;
            gs.processNativePackedGIFPacket(payload.data(), static_cast<uint32_t>(payload.size()));
            break;
        case 3u:
        {
            uint64_t head[4] = {};
            if (!readBytes(head, sizeof(head)) || !readPayload())
                return 1;
            gs.uploadImageNative(head[0], head[1], head[2], head[3], payload.data(), static_cast<uint32_t>(payload.size()));
            break;
        }
        case 4u:
        {
            uint8_t head[9] = {};
            if (!readBytes(head, sizeof(head)))
                return 1;
            uint64_t value = 0u;
            std::memcpy(&value, head + 1, sizeof(value));
            gs.writeRegister(head[0], value);
            break;
        }
        case 6u:
        {
            uint32_t rgba = 0u;
            if (!readBytes(&rgba, sizeof(rgba)))
                return 1;
            gs.clearActiveFramebuffer(rgba);
            break;
        }
        default:
            std::cerr << "[gs:replay] bad event kind " << static_cast<int>(kind) << " after " << count << std::endl;
            return 1;
        }
        ++count;
    }
    if (count >= stopAfter)
    {
        const std::string name = "replay_" + tag + "_stop" + std::to_string(stopAfter);
        writeFrame(name);
        // Local memory with GPU targets synced, and where each context draws,
        // to find the first event whose result differs between rasters.
        std::vector<uint8_t> snapshot;
        backendRaw->SnapshotVram(snapshot);
        std::ofstream(dir / (name + ".vram"), std::ios::binary)
            .write(reinterpret_cast<const char *>(snapshot.data()), static_cast<std::streamsize>(snapshot.size()));
        // PS2X_GS_REPLAY_PROBE=x,y;x,y...: colour and Z (Z16S at ZBP 224, the
        // Kri scene buffer) of each pixel in context 0's frame.
        if (const char *probe = std::getenv("PS2X_GS_REPLAY_PROBE"); probe && probe[0] != '\0')
        {
            const GSFrameReg &frame = gs.getContextFrame(0);
            const uint32_t fbw = std::max<uint32_t>(frame.fbw, 1u);
            for (const char *cursor = probe; *cursor != '\0';)
            {
                char *end = nullptr;
                const uint32_t x = static_cast<uint32_t>(std::strtoul(cursor, &end, 10));
                if (!end || *end != ',')
                    break;
                const uint32_t y = static_cast<uint32_t>(std::strtoul(end + 1, &end, 10));
                const uint32_t color = gs.ReadVram(frame.psm, frame.fbp * 32u, fbw, x, y);
                const uint32_t z = gs.ReadVram(0x3Au, 224u * 32u, fbw, x, y);
                std::cerr << "[gs:replay] probe " << x << "," << y << " fbp " << frame.fbp << " color 0x" << std::hex << color
                          << " z 0x" << z << std::dec << std::endl;
                cursor = (end && *end == ';') ? end + 1 : (end ? end : cursor + 1);
                if (end && *end == '\0')
                    break;
            }
        }
        std::ofstream info(dir / (name + ".txt"));
        for (int i = 0; i < 2; ++i)
        {
            const GSFrameReg &frame = gs.getContextFrame(i);
            info << "ctx" << i << " fbp " << frame.fbp << " fbw " << frame.fbw << " psm " << static_cast<uint32_t>(frame.psm) << "\n";
        }
    }
    std::cerr << "[gs:replay] " << count << " events, " << frameIndex << " frames" << std::endl;
    return 0;
}

int main(int argc, char *argv[])
{
    if (const char *replay = std::getenv("PS2X_GS_REPLAY"); replay && replay[0] != '\0')
        return runGsReplay(replay);
#if defined(__ANDROID__)
    redirectStdioToLogcat();
#endif
    setupTerminateLogger();
#if defined(PS2X_X11)
    XInitThreads();
#endif

    try
    {
#if defined(_WIN32) || defined(PS2X_X11)
        const ps2x::launch::Options options = ps2x::launch::parse(argc, argv);
        ps2x::launch::Game game;
        if (options.help || !options.error.empty())
        {
            ps2x::host::showMessage((options.error.empty() ? "" : options.error + "\n\n") +
                                    "kuzo [--iso <disc image or folder>] [--play] [--data <folder>]\n\n"
                                    "--iso (or --game)\tstarts that copy of the game right away\n"
                                    "--play\tstarts the copy used last, without the launcher\n"
                                    "--prepare\tonly makes the game from your disc, without a window\n"
                                    "--data\twhere saves, settings and logs go");
            std::_Exit(options.error.empty() ? 0 : 2);
        }
        if (options.elf.empty())
        {
            if (!ps2x::launch::enterData(options.data, !options.prepare))
            {
                ps2x::host::showMessage("Kuzo can't write to " + options.data.string());
                std::_Exit(1);
            }
            game = ps2x::launch::check(options.game.empty() ? ps2x::launch::lastGame() : options.game);
            if (options.prepare)
                std::_Exit(ps2x::launch::prepare(game));
            const char *launched = std::getenv("RECOMPLAUNCHER");
            const bool direct = options.play || (launched && launched[0] == '1');
            if (direct && !game.ok)
            {
                std::cerr << game.message << std::endl;
                if (launched)
                    std::_Exit(ps2x::launch::kExitNoGame);
            }
            // The window also shows the game being made from the disc, which happens once.
            const bool built = !ps2x::build::needed() || (game.ok && ps2x::build::ready(game.elf));
            if (!(direct && game.ok && built) && !ps2x::launch::showWindow(game, direct && game.ok))
                std::_Exit(0);
            if (!options.game.empty() && game.ok && !launched)
                ps2x::launch::rememberGame(options.game);
            if (const char *mode = std::getenv("RECOMPLAUNCHER_MODE"); mode && std::strcmp(mode, "bigpicture") == 0)
            {
                setEnvironment("PS2X_FULLSCREEN", "1");
            }
        }
        std::filesystem::path pathObj = options.elf.empty() ? game.elf : getExecutablePath(argc, argv);
#else
        std::filesystem::path pathObj = getExecutablePath(argc, argv);
#endif

        std::string filePathStr = pathObj.string();
        std::string elfName = pathObj.filename().string();
        std::string normalizedId = normalizeGameId(elfName);

        std::string windowTitle = "Kuzo | ";
        const char *gameName = getGameName(normalizedId);

#if !defined(PLATFORM_VITA)
        if (gameName)
        {
            windowTitle += std::string(gameName) + " | " + elfName;
        }
        else
#endif
        {
            windowTitle += elfName;
        }

#if defined(_WIN32) || defined(PS2X_X11)
        // What Kri runs best with; the environment still wins.
        if (normalizedId == "SCUS-97140")
        {
            for (const char *name : {"PS2X_GS_PIPELINE", "PS2X_ASYNC_XFER", "PS2X_KRI_RAW"})
            {
                if (!std::getenv(name))
                    setEnvironment(name, "1");
            }
        }
#endif

        PS2Runtime runtime;
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
        // This hook is to prevent leak rlimgui deps to recompiler etc
        struct HostUi
        {
            PS2DebugPanel debugPanel; // F1
            PS2OptionsMenu options;   // F2
        } hostUi;
        hostUi.debugPanel.setVisible(false);
        runtime.setDebugUiCallbacks(
            [](PS2Runtime &rt, void *userData)
            {
                (void)rt;
                static_cast<HostUi *>(userData)->debugPanel.initialize();
            },
            [](PS2Runtime &rt, void *userData)
            {
                if (static_cast<HostUi *>(userData)->options.draw())
                    rt.requestStop();
                static_cast<HostUi *>(userData)->debugPanel.draw(rt);
            },
            [](PS2Runtime &rt, void *userData)
            {
                (void)rt;
                static_cast<HostUi *>(userData)->debugPanel.shutdown();
            },
            &hostUi);
#endif
#if defined(_WIN32) || defined(PS2X_X11)
        if (std::string error; ps2x::build::needed() && !ps2x::build::load(error))
        {
            std::cerr << error << std::endl;
            ps2x::host::showMessage(error);
            std::_Exit(1);
        }
#endif
        if (!runtime.initialize(windowTitle.c_str()))
        {
            std::cerr << "Failed to initialize PS2 runtime" << std::endl;
            return 1;
        }

        if (!runtime.loadELF(filePathStr))
        {
            std::cerr << "Failed to load ELF file: " << filePathStr << std::endl;
            return 1;
        }

#if defined(_WIN32) || defined(PS2X_X11)
        if (!game.image.empty())
        {
            PS2Runtime::IoPaths paths = PS2Runtime::getIoPaths();
            paths.cdImage = game.image;
            paths.mcRoot = options.data / "saves" / "mc0";
            PS2Runtime::setIoPaths(paths);
        }
#endif

        if (normalizedId == "SCUS-97140")
            kri::installDebugHooks(runtime);

        runtime.run();

#ifdef _DEBUG
        ps2_log::print_saved_location();
#endif
        std::cout.flush();
        std::cerr.flush();
        ps2x::remix::closing();
        std::_Exit(0);
    }
    catch (const std::exception &e)
    {
        std::cerr << "[main] fatal exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[main] fatal exception: unknown" << std::endl;
    }

    std::cout.flush();
    std::cerr.flush();
    std::_Exit(1);
}
