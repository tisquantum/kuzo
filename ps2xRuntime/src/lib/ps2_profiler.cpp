#include "ps2_profiler.h"

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#include <timeapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <array>
#include <map>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "winmm.lib")

extern uintptr_t g_vuJitArenaBegin;
extern uintptr_t g_vuJitArenaEnd;

namespace
{
    constexpr int kMaxFrames = 24;

    struct ThreadStats
    {
        std::wstring name;
        uint64_t samples = 0;
        std::unordered_map<uint64_t, uint64_t> self;
        std::unordered_map<uint64_t, uint64_t> total;
        // Two callers up from the sampled function: { leaf, caller, caller 2 }.
        std::map<std::array<uint64_t, 3>, uint64_t> callers;
    };

    std::atomic<bool> g_running{false};
    std::thread g_sampler;
    std::string g_outputPath;
    uint64_t (*g_frameSignature)(void *) = nullptr;
    void *g_frameUserData = nullptr;

    struct FrameStats
    {
        uint64_t total = 0;
        uint64_t windowFrames = 0;
        double windowSeconds = 0.0;
    };

    std::wstring threadName(HANDLE thread)
    {
        using GetThreadDescriptionFn = HRESULT(WINAPI *)(HANDLE, PWSTR *);
        static const auto getDescription = reinterpret_cast<GetThreadDescriptionFn>(
            GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription"));
        std::wstring result;
        PWSTR description = nullptr;
        if (getDescription && SUCCEEDED(getDescription(thread, &description)) && description)
        {
            result = description;
            LocalFree(description);
        }
        return result;
    }

    // Maps a code address to the start of its function so samples aggregate per function.
    // Native VU code has no unwind data; count all of it as one function.
    constexpr uint64_t kVuJitKey = 1u;

    uint64_t functionKey(uint64_t pc)
    {
        if (pc >= g_vuJitArenaBegin && pc < g_vuJitArenaEnd)
            return kVuJitKey;
        DWORD64 imageBase = 0;
        if (PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(pc, &imageBase, nullptr))
            return imageBase + fn->BeginAddress;
        return pc;
    }

    // Runs while the target thread is suspended: must not allocate or take locks.
    int walkStack(CONTEXT &ctx, uint64_t *frames)
    {
        int depth = 0;
        __try
        {
            frames[depth++] = ctx.Rip;
            while (depth < kMaxFrames)
            {
                DWORD64 imageBase = 0;
                PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &imageBase, nullptr);
                if (!fn)
                {
                    ctx.Rip = *reinterpret_cast<DWORD64 *>(ctx.Rsp);
                    ctx.Rsp += 8;
                }
                else
                {
                    void *handlerData = nullptr;
                    DWORD64 establisher = 0;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, fn, &ctx, &handlerData, &establisher,
                                     nullptr);
                }
                if (ctx.Rip == 0)
                    break;
                frames[depth++] = ctx.Rip;
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
        return depth;
    }

    std::string symbolName(uint64_t address)
    {
        alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 512];
        auto *symbol = reinterpret_cast<SYMBOL_INFO *>(buffer);
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = 511;
        DWORD64 displacement = 0;
        if (SymFromAddr(GetCurrentProcess(), address, &displacement, symbol))
            return std::string(symbol->Name, symbol->NameLen);
        HMODULE module = nullptr;
        char moduleName[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(address), &module))
            GetModuleFileNameA(module, moduleName, MAX_PATH);
        const char *base = std::strrchr(moduleName, '\\');
        char text[MAX_PATH + 32];
        std::snprintf(text, sizeof(text), "%s!0x%llx", base ? base + 1 : moduleName,
                      static_cast<unsigned long long>(address));
        return text;
    }

    void writeReport(const std::unordered_map<DWORD, ThreadStats> &threads, double seconds, const FrameStats &frames)
    {
        static std::unordered_map<uint64_t, std::string> names;
        auto name = [&](uint64_t a) -> const std::string & {
            auto it = names.find(a);
            if (it == names.end())
                it = names.emplace(a, a == kVuJitKey ? std::string("[vu native code]") : symbolName(a)).first;
            return it->second;
        };

        FILE *f = std::fopen(g_outputPath.c_str(), "w");
        if (!f)
            return;
        std::fprintf(f, "PS2X profile: %.1f s wall\n", seconds);
        std::fprintf(f, "guest frames: %llu total, %.2f fps average, %.2f fps over last %.1f s\n\n",
                     static_cast<unsigned long long>(frames.total), seconds > 0.0 ? frames.total / seconds : 0.0,
                     frames.windowSeconds > 0.0 ? frames.windowFrames / frames.windowSeconds : 0.0,
                     frames.windowSeconds);

        std::vector<std::pair<DWORD, const ThreadStats *>> order;
        for (const auto &[id, stats] : threads)
            order.emplace_back(id, &stats);
        std::sort(order.begin(), order.end(), [](auto &a, auto &b) { return a.second->samples > b.second->samples; });

        auto dumpTop = [&](const std::unordered_map<uint64_t, uint64_t> &m, uint64_t denom, int count) {
            std::vector<std::pair<uint64_t, uint64_t>> v(m.begin(), m.end());
            std::sort(v.begin(), v.end(), [](auto &a, auto &b) { return a.second > b.second; });
            for (int i = 0; i < count && i < static_cast<int>(v.size()); ++i)
                std::fprintf(f, "    %6.2f%%  %8llu  %s\n", 100.0 * v[i].second / std::max<uint64_t>(denom, 1),
                             static_cast<unsigned long long>(v[i].second), name(v[i].first).c_str());
        };

        for (const auto &[id, stats] : order)
        {
            if (stats->samples == 0)
                continue;
            std::string narrow(stats->name.begin(), stats->name.end());
            std::fprintf(f, "=== thread %lu '%s' samples=%llu\n", static_cast<unsigned long>(id), narrow.c_str(),
                         static_cast<unsigned long long>(stats->samples));
            std::fprintf(f, "  self:\n");
            dumpTop(stats->self, stats->samples, 30);
            std::fprintf(f, "  inclusive:\n");
            dumpTop(stats->total, stats->samples, 120);
            std::fprintf(f, "  callers (function < caller < its caller):\n");
            std::vector<std::pair<uint64_t, std::array<uint64_t, 3>>> edges;
            for (const auto &[key, count] : stats->callers)
                edges.emplace_back(count, key);
            std::sort(edges.rbegin(), edges.rend());
            for (size_t i = 0; i < edges.size() && i < 60u; ++i)
                std::fprintf(f, "    %6.2f%%  %s < %s < %s\n", 100.0 * static_cast<double>(edges[i].first) / static_cast<double>(stats->samples),
                             name(edges[i].second[0]).c_str(), name(edges[i].second[1]).c_str(), name(edges[i].second[2]).c_str());
            std::fprintf(f, "\n");
        }
        std::fclose(f);
    }

    void samplerMain()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        SymInitialize(GetCurrentProcess(), nullptr, TRUE);

        const DWORD self = GetCurrentThreadId();
        const DWORD pid = GetCurrentProcessId();
        std::unordered_map<DWORD, ThreadStats> stats;
        std::unordered_map<DWORD, HANDLE> handles;
        const auto start = std::chrono::steady_clock::now();
        auto lastReport = start;
        auto lastEnum = start - std::chrono::seconds(10);
        FrameStats frameStats;
        uint64_t lastSignature = g_frameSignature ? g_frameSignature(g_frameUserData) : 0u;
        uint64_t framesAtLastReport = 0;

        timeBeginPeriod(1);
        while (g_running.load(std::memory_order_relaxed))
        {
            const auto now = std::chrono::steady_clock::now();
            if (g_frameSignature)
            {
                const uint64_t signature = g_frameSignature(g_frameUserData);
                if (signature != lastSignature)
                {
                    lastSignature = signature;
                    ++frameStats.total;
                }
            }
            if (now - lastEnum > std::chrono::seconds(1))
            {
                lastEnum = now;
                HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
                THREADENTRY32 te{sizeof(te)};
                for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
                {
                    if (te.th32OwnerProcessID != pid || te.th32ThreadID == self || handles.count(te.th32ThreadID))
                        continue;
                    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION,
                                          FALSE, te.th32ThreadID);
                    if (h)
                        handles.emplace(te.th32ThreadID, h);
                }
                CloseHandle(snap);
            }

            for (auto it = handles.begin(); it != handles.end();)
            {
                HANDLE h = it->second;
                if (SuspendThread(h) == static_cast<DWORD>(-1))
                {
                    CloseHandle(h);
                    it = handles.erase(it);
                    continue;
                }
                CONTEXT ctx{};
                ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
                uint64_t frames[kMaxFrames];
                int depth = 0;
                if (GetThreadContext(h, &ctx))
                    depth = walkStack(ctx, frames);
                ResumeThread(h);

                if (depth > 0)
                {
                    ThreadStats &ts = stats[it->first];
                    if (ts.samples == 0)
                        ts.name = threadName(h);
                    ++ts.samples;
                    ++ts.self[functionKey(frames[0])];
                    ++ts.callers[{functionKey(frames[0]), depth > 1 ? functionKey(frames[1]) : 0u, depth > 2 ? functionKey(frames[2]) : 0u}];
                    uint64_t seen[kMaxFrames];
                    int seenCount = 0;
                    for (int i = 0; i < depth; ++i)
                    {
                        const uint64_t key = functionKey(frames[i]);
                        if (std::find(seen, seen + seenCount, key) != seen + seenCount)
                            continue;
                        seen[seenCount++] = key;
                        ++ts.total[key];
                    }
                }
                ++it;
            }

            // PS2X_PROFILE_SKIP=<s>: drop what was sampled before then (loading).
            static double skip = []
            {
                const char *value = std::getenv("PS2X_PROFILE_SKIP");
                return value ? std::atof(value) : 0.0;
            }();
            if (skip > 0.0 && now - start > std::chrono::duration<double>(skip))
            {
                skip = 0.0;
                stats.clear();
            }

            if (now - lastReport > std::chrono::seconds(5))
            {
                frameStats.windowSeconds = std::chrono::duration<double>(now - lastReport).count();
                frameStats.windowFrames = frameStats.total - framesAtLastReport;
                framesAtLastReport = frameStats.total;
                lastReport = now;
                writeReport(stats, std::chrono::duration<double>(now - start).count(), frameStats);
            }
            Sleep(1);
        }
        timeEndPeriod(1);
        writeReport(stats, std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), frameStats);
        for (auto &[id, h] : handles)
            CloseHandle(h);
    }
}

void ps2xProfilerStart(uint64_t (*frameSignature)(void *), void *userData)
{
    const char *v = std::getenv("PS2X_PROFILE");
    if (!v || !*v || *v == '0' || g_running.exchange(true))
        return;
    g_frameSignature = frameSignature;
    g_frameUserData = userData;
    const char *out = std::getenv("PS2X_PROFILE_OUT");
    g_outputPath = (out && *out) ? out : "ps2_profile.txt";
    g_sampler = std::thread(samplerMain);
}

void ps2xProfilerStop()
{
    if (!g_running.exchange(false))
        return;
    if (g_sampler.joinable())
        g_sampler.join();
}

#endif // _WIN32: the sampling profiler

#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__) && defined(__x86_64__))
#include <fstream>
#include <mutex>
#if defined(_WIN32)
#include <intrin.h>
#else
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <pthread.h>
#include <x86intrin.h>
#endif
#include "runtime/ps2_settings.h"

namespace ps2xperf
{
    namespace
    {
#if defined(_WIN32)
        std::atomic<HANDLE> g_threads[kStages]{};
#else
        std::atomic<bool> g_registered[kStages]{};
        clockid_t g_clocks[kStages]{};
#endif
        uint64_t g_lastCycles[kStages]{};
        std::atomic<uint64_t> g_spin{0u};
        std::atomic<double> g_gpuNs{0.0};
        std::mutex g_mutex;
        Snapshot g_snapshot;
    }

    void registerThread(Stage stage)
    {
#if defined(_WIN32)
        HANDLE handle = nullptr;
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &handle,
                        THREAD_QUERY_LIMITED_INFORMATION, FALSE, 0);
        g_threads[stage].store(handle, std::memory_order_release);
#else
        if (!g_registered[stage].load(std::memory_order_acquire) && pthread_getcpuclockid(pthread_self(), &g_clocks[stage]) == 0)
            g_registered[stage].store(true, std::memory_order_release);
#endif
    }

    void addSpin(uint64_t tsc) { g_spin.fetch_add(tsc, std::memory_order_relaxed); }
    void addGpu(double ns) { g_gpuNs.store(g_gpuNs.load(std::memory_order_relaxed) + ns, std::memory_order_relaxed); }

    void frame(uint64_t draws)
    {
        using clock = std::chrono::steady_clock;
        static const clock::time_point begin = clock::now();
        static clock::time_point last = begin, windowStart = begin;
        static uint64_t windowTsc = __rdtsc(), windowDraws = 0u;
        static uint32_t frames = 0u;
        static double worst = 0.0;
        static double recentWorst[4]{};
        static uint32_t window = 0u;
        const auto now = clock::now();
        worst = std::max(worst, std::chrono::duration<double, std::milli>(now - last).count());
        last = now;
        ++frames;
        const double span = std::chrono::duration<double, std::milli>(now - windowStart).count();
        if (span < 500.0)
            return;
        const uint64_t tsc = __rdtsc();
        const double msPerCycle = span / static_cast<double>(std::max<uint64_t>(1u, tsc - windowTsc));
        const double count = static_cast<double>(frames);
        Snapshot next;
        next.fps = count * 1000.0 / span;
        next.ms = span / count;
        recentWorst[window++ & 3u] = worst;
        next.worstMs = *std::max_element(recentWorst, recentWorst + 4);
        const uint64_t spin = g_spin.exchange(0u, std::memory_order_relaxed);
        for (int stage = 0; stage < kStages; ++stage)
        {
#if defined(_WIN32)
            const HANDLE thread = g_threads[stage].load(std::memory_order_acquire);
            ULONG64 cycles = 0u;
            if (!thread || !QueryThreadCycleTime(thread, &cycles))
                continue;
#else
            timespec cpuTime{};
            if (!g_registered[stage].load(std::memory_order_acquire) || clock_gettime(g_clocks[stage], &cpuTime) != 0)
                continue;
            const uint64_t cycles = static_cast<uint64_t>(cpuTime.tv_sec) * 1000000000ull + static_cast<uint64_t>(cpuTime.tv_nsec); // ns so far
#endif
            uint64_t used = cycles - g_lastCycles[stage];
            g_lastCycles[stage] = cycles;
#if !defined(_WIN32)
            used = static_cast<uint64_t>(static_cast<double>(used) / 1.0e6 / msPerCycle);
#endif
            if (stage == kGsDraw)
                used -= std::min(used, spin);
            next.stageMs[stage] = static_cast<double>(used) * msPerCycle / count;
        }
        next.gpuMs = g_gpuNs.exchange(0.0, std::memory_order_relaxed) / 1.0e6 / count;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_snapshot = next;
        }
        // Detailed display or PS2X_PERF_LOG=1: one line per half second.
        static const bool always = std::getenv("PS2X_PERF_LOG") != nullptr;
        if (always || ps2x::settings::get().showPerf >= 2)
        {
            static std::ofstream out("ps2x_perf.csv", std::ios::trunc);
            static bool head = false;
            if (!head)
                out << "seconds,fps,frame_ms,worst_ms,game,vif,vu1,gs_parse,gs_draw,gpu,triangles\n";
            head = true;
            char line[200];
            std::snprintf(line, sizeof(line), "%.1f,%.1f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.0f\n",
                          std::chrono::duration<double>(now - begin).count(), next.fps, next.ms, worst, next.stageMs[0],
                          next.stageMs[1], next.stageMs[2], next.stageMs[3], next.stageMs[4], next.gpuMs,
                          static_cast<double>(draws - windowDraws) / count);
            out << line << std::flush;
        }
        windowStart = now;
        windowTsc = tsc;
        windowDraws = draws;
        frames = 0u;
        worst = 0.0;
    }

    Snapshot get()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_snapshot;
    }
}

#else

namespace ps2xperf
{
    void registerThread(Stage) {}
    void addSpin(uint64_t) {}
    void addGpu(double) {}
    void frame(uint64_t) {}
    Snapshot get() { return {}; }
}

#endif

#if !defined(_WIN32)
void ps2xProfilerStart(uint64_t (*)(void *), void *) {}
void ps2xProfilerStop() {}
#endif
