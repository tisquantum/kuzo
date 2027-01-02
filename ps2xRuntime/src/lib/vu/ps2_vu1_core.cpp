#include "runtime/ps2_vu1.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"
#include "ps2_vu1_detail.h"
#include "ps2_vu1_native.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <deque>
#include <immintrin.h>
#include <fstream>
#include <vector>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
#include <map>
#include <sstream>
#include <ps2_log.h>

extern bool g_vu0ForceInterpreter;
void vu1HleReport(); // ps2_vu1_hle.cpp
namespace
{
    struct NativeKickSync
    {
        VU1Interpreter *self = nullptr;
        uint32_t synced = 0u;
        uint32_t kickAt = 0xFFFFFFFFu;
        uint32_t kickAddr = 0u;
        bool startedHere = false;
    };

    constexpr uint8_t laneForComponent(uint32_t component)
    {
        return static_cast<uint8_t>(1u << (3u - component));
    }

    // Lowest set lane bit. Lane 0x8 is X, 0x1 is W.
    constexpr uint32_t componentOfLane(uint32_t lanes)
    {
        return 3u - static_cast<uint32_t>(std::countr_zero(lanes));
    }

    // PS2X_VU1_PROG_STATS=1: host time and instruction counts per VU1
    // microprogram, keyed by start address and a hash of its code up to the
    // first E-bit. Each program's code is also written to ps2_debug_dumps once.
    bool vu1ProgramStatsEnabled()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_VU1_PROG_STATS");
            return value && value[0] == '1';
        }();
        return enabled;
    }

    struct Vu1ProgramStats
    {
        uint32_t start = 0u;
        uint32_t pairs = 0u;
        uint32_t hash = 0u;
        uint64_t runs = 0u;
        uint64_t native = 0u;
        uint64_t interpreted = 0u;
        uint64_t cycles = 0u;
        uint64_t nanoseconds = 0u;
    };

    std::map<uint64_t, Vu1ProgramStats> &vu1ProgramTable()
    {
        static std::map<uint64_t, Vu1ProgramStats> table;
        return table;
    }

    struct Vu1SliceCache
    {
        uint64_t generation = ~0ull;
        uint64_t key = 0u;
        uint32_t pairs = 0u;
    };

    std::vector<Vu1SliceCache> &vu1SliceCache()
    {
        static std::vector<Vu1SliceCache> cache(2048u);
        return cache;
    }

    uint64_t vu1ProgramKey(const uint8_t *vuCode, uint32_t codeSize, uint32_t start, uint64_t generation)
    {
        const uint32_t slot = start / 8u;
        auto &cache = vu1SliceCache();
        if (slot < cache.size() && cache[slot].generation == generation && cache[slot].pairs != 0u)
            return cache[slot].key;

        uint32_t hash = 2166136261u;
        uint32_t pairs = 0u;
        bool endSeen = false;
        for (uint32_t at = start; at + 8u <= codeSize; at += 8u)
        {
            for (uint32_t i = 0u; i < 8u; ++i)
                hash = (hash ^ vuCode[at + i]) * 16777619u;
            ++pairs;
            if (endSeen)
                break;
            uint32_t upper = 0u;
            std::memcpy(&upper, vuCode + at + 4u, sizeof(upper));
            endSeen = (upper & 0x40000000u) != 0u;
        }
        const uint64_t key = (static_cast<uint64_t>(start) << 48) ^ (static_cast<uint64_t>(pairs) << 32) ^ hash;
        if (slot < cache.size())
            cache[slot] = Vu1SliceCache{generation, key, pairs};
        Vu1ProgramStats &stats = vu1ProgramTable()[key];
        if (stats.pairs == 0u)
        {
            stats.start = start;
            stats.pairs = pairs;
            stats.hash = hash;
            try
            {
                const std::filesystem::path dir = std::filesystem::current_path() / "ps2_debug_dumps" / "vu1_programs";
                std::filesystem::create_directories(dir);
                char name[64];
                std::snprintf(name, sizeof(name), "prog_%04x_%08x.bin", start, hash);
                std::ofstream(dir / name, std::ios::binary)
                    .write(reinterpret_cast<const char *>(vuCode + start), static_cast<std::streamsize>(pairs) * 8);
                std::snprintf(name, sizeof(name), "full_%04x_%08x.bin", start, hash);
                std::ofstream(dir / name, std::ios::binary).write(reinterpret_cast<const char *>(vuCode), codeSize);
            }
            catch (...)
            {
            }
        }
        return key;
    }

    void noteVu1ProgramRun(uint64_t key, uint32_t start, uint64_t native, uint64_t interpreted,
                           uint64_t cycles, uint64_t nanoseconds, bool ended)
    {
        auto &table = vu1ProgramTable();
        Vu1ProgramStats &stats = table[key];
        if (stats.pairs == 0u)
            stats.start = start;
        if (ended)
            ++stats.runs;
        stats.native += native;
        stats.interpreted += interpreted;
        stats.cycles += cycles;
        stats.nanoseconds += nanoseconds;

        static auto nextReport = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        const auto now = std::chrono::steady_clock::now();
        if (now < nextReport)
            return;
        nextReport = now + std::chrono::seconds(10);

        std::vector<const Vu1ProgramStats *> sorted;
        uint64_t totalNs = 0u;
        for (const auto &[unused, entry] : table)
        {
            sorted.push_back(&entry);
            totalNs += entry.nanoseconds;
        }
        std::sort(sorted.begin(), sorted.end(), [](const Vu1ProgramStats *a, const Vu1ProgramStats *b)
                  { return a->nanoseconds > b->nanoseconds; });
        std::ostringstream line;
        line << "[vu1:prog] total " << (totalNs / 1000000u) << " ms in " << table.size() << " programs\n";
        for (size_t i = 0; i < sorted.size() && i < 16u; ++i)
        {
            const Vu1ProgramStats &entry = *sorted[i];
            const uint64_t instructions = entry.native + entry.interpreted;
            char row[256];
            std::snprintf(row, sizeof(row),
                          "  start=0x%04x pairs=%4u hash=%08x share=%5.1f%% ms=%7llu runs=%8llu instr/run=%6llu cyc/run=%6llu native=%5.1f%%\n",
                          entry.start, entry.pairs, entry.hash,
                          totalNs ? 100.0 * static_cast<double>(entry.nanoseconds) / static_cast<double>(totalNs) : 0.0,
                          static_cast<unsigned long long>(entry.nanoseconds / 1000000u),
                          static_cast<unsigned long long>(entry.runs),
                          static_cast<unsigned long long>(entry.runs ? instructions / entry.runs : instructions),
                          static_cast<unsigned long long>(entry.runs ? entry.cycles / entry.runs : entry.cycles),
                          instructions ? 100.0 * static_cast<double>(entry.native) / static_cast<double>(instructions) : 0.0);
            line << row;
        }
        std::cerr << line.str() << std::flush;
    }

    // | 1 xgkick, 2 fdiv, 4 efu, 8 store, 0x10 vf, 0x20 vi, 0x40 acc
    constexpr uint32_t kVuStatsPipelinesBusy = 0x1000u;
    constexpr uint32_t kVuStatsNotEligible = 0x100u;

    // PS2X_VU_NATIVE_STATS=1: how much VU1 work runs native, and why the rest
    // is interpreted. Keys are VuNativeReject values or the two above.
    void noteNativeStats(bool native, uint32_t instructions, uint32_t reason)
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_VU_NATIVE_STATS");
            return value && value[0] == '1';
        }();
        if (!enabled)
            return;
        static uint64_t s_native = 0u;
        static uint64_t s_blocks = 0u;
        static uint64_t s_interpreted = 0u;
        static std::map<uint32_t, uint64_t> s_reasons;
        if (native)
        {
            s_native += instructions;
            ++s_blocks;
            return;
        }
        ++s_interpreted;
        ++s_reasons[reason];
        if ((s_interpreted % 2000000u) != 0u)
            return;
        std::vector<std::pair<uint64_t, uint32_t>> sorted;
        for (const auto &[key, count] : s_reasons)
            sorted.emplace_back(count, key);
        std::sort(sorted.rbegin(), sorted.rend());
        std::ostringstream line;
        line << "[vu1:native] native=" << s_native << " blocks=" << s_blocks << " interpreted=" << s_interpreted
             << " nativeShare=" << (100.0 * static_cast<double>(s_native) / static_cast<double>(s_native + s_interpreted))
             << "%\n";
        for (size_t i = 0; i < sorted.size() && i < 24u; ++i)
        {
            line << "  0x" << std::hex << sorted[i].second << std::dec << " = "
                 << (100.0 * static_cast<double>(sorted[i].first) / static_cast<double>(s_interpreted)) << "%\n";
        }
        std::cerr << line.str() << std::flush;
    }
}

namespace vu1spec
{
    thread_local Track *t_track = nullptr;
    thread_local bool t_trackingThread = false;
    thread_local bool t_speculative = false;
    thread_local bool t_reserved = false;

    uint8_t *memBits()
    {
        static thread_local uint8_t scratch[1024];
        return t_track ? t_track->mem : scratch;
    }
}

namespace
{
    bool isBranchLower(uint32_t lower)
    {
        const uint32_t opHi = (lower >> 25) & 0x7Fu;
        return opHi == 0x20u || opHi == 0x21u || opHi == 0x24u || opHi == 0x25u || opHi == 0x28u || opHi == 0x29u ||
               (opHi >= 0x2Cu && opHi <= 0x2Fu);
    }

    // Folds one interpreted pair into the program's track (see ps2_vu1_spec.h).
    // Both slots read before either writes. Pair is the interpreter's
    // DecodedInstructionPair.
    template <typename Pair>
    void noteSpecPair(vu1spec::Track &t, const Pair &decoded, uint32_t pc)
    {
        using namespace vu1spec;
        const uint32_t upper = decoded.upper;
        const uint32_t lower = decoded.iBit ? 0u : decoded.lower;
        const uint32_t op = upper & 0x3Fu;
        const uint32_t special = (upper & 3u) | ((upper >> 4) & 0x7Cu);
        bool readsQ = false;
        bool readsI = false;
        bool setsFlags = false;
        bool clip = false;
        if (op <= 0x2Fu)
        {
            readsQ = op == 0x1Cu || op == 0x20u || op == 0x21u || op == 0x24u || op == 0x25u;
            readsI = op == 0x1Du || op == 0x1Eu || op == 0x1Fu || op == 0x22u || op == 0x23u || op == 0x26u || op == 0x27u;
            setsFlags = !((op >= 0x10u && op <= 0x17u) || op == 0x1Du || op == 0x1Fu || op == 0x2Bu || op == 0x2Fu);
        }
        else if (op >= 0x3Cu)
        {
            readsQ = special == 0x1Cu || special == 0x20u || special == 0x21u || special == 0x24u || special == 0x25u;
            readsI = special == 0x1Eu || special == 0x22u || special == 0x23u || special == 0x26u || special == 0x27u;
            clip = special == 0x1Fu;
            setsFlags = special <= 0x0Fu || (special >= 0x18u && special <= 0x1Cu) || special == 0x1Eu ||
                        (special >= 0x20u && special <= 0x2Au) || (special >= 0x2Cu && special <= 0x2Eu);
        }
        if (((upper >> 21) & 0xFu) == 0u)
            setsFlags = false;

        const uint32_t opHi = (lower >> 25) & 0x7Fu;
        const uint32_t lowSpecial = (lower & 3u) | ((lower >> 4) & 0x7Cu);
        const bool lowerSpecial = lower != 0u && opHi == 0x40u && (lower & 0x3Fu) >= 0x3Cu;
        const bool branch = lower != 0u && isBranchLower(lower);

        // Reads.
        for (const auto *usage : {&decoded.upperUsage, &decoded.lowerUsage})
        {
            for (uint8_t i = 0; i < usage->vfReadCount; ++i)
            {
                const uint8_t reg = usage->vfRead[i].reg;
                for (uint32_t c = 0u; c < 4u; ++c)
                {
                    if (reg != 0u && (usage->vfRead[i].lanes & (0x8u >> c)) != 0u)
                        t.read(reg * 4u + c, 0x80000000u | pc);
                }
            }
            for (uint32_t bits = usage->viRead & 0xFFFEu; bits != 0u; bits &= bits - 1u)
            {
                const uint32_t slot = kVi + static_cast<uint32_t>(std::countr_zero(bits));
                // A branch right after a delayed VI write reads the old value.
                if (branch && (t.lastViWrite & (bits & (0u - bits))) != 0u)
                    t.liveIn.set(slot);
                else
                    t.read(slot, 0x80000000u | pc);
            }
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((usage->accRead & (0x8u >> c)) != 0u)
                    t.read(kAcc + c, 0x80000000u | pc);
            }
        }
        const uint32_t at = 0x80000000u | pc;
        if (readsQ)
            t.read(kQ, at);
        if (readsI)
            t.read(kI, at);
        if (clip && t.clips < 8u)
            t.liveIn.set(kClip);
        if (lower != 0u)
        {
            if (opHi == 0x10u || opHi == 0x12u || opHi == 0x13u || opHi == 0x1Cu || opHi == 0x11u)
            {
                if (t.clips < 8u)
                    t.liveIn.set(kClip);
            }
            else if (opHi == 0x14u || opHi == 0x15u || opHi == 0x16u || opHi == 0x17u)
                t.statusExact = true;
            else if (opHi == 0x18u || opHi == 0x1Au || opHi == 0x1Bu)
                t.read(kMac, at);
            else if (lowerSpecial)
            {
                if (lowSpecial == 0x40u || lowSpecial == 0x41u || lowSpecial == 0x42u || lowSpecial == 0x43u)
                    t.read(kR, at);
                else if (lowSpecial == 0x64u)
                    t.read(kP, at);
                else if (lowSpecial == 0x3Bu && t.written.has(kQ))
                {
                    // WAITQ: the program's DIV has landed.
                    t.defined.set(kQ);
                    t.qRem = 0u;
                }
            }
        }

        // Writes.
        for (const auto *usage : {&decoded.upperUsage, &decoded.lowerUsage})
        {
            const uint8_t reg = usage->vfWrite.reg;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if (reg != 0u && (usage->vfWrite.lanes & (0x8u >> c)) != 0u)
                    t.write(reg * 4u + c);
            }
            for (uint32_t bits = usage->viWrite & 0xFFFEu; bits != 0u; bits &= bits - 1u)
                t.write(kVi + static_cast<uint32_t>(std::countr_zero(bits)));
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((usage->accWrite & (0x8u >> c)) != 0u)
                    t.write(kAcc + c);
            }
        }
        t.lastViWrite = decoded.lowerUsage.delaysNextBranchRead ? decoded.lowerUsage.viWrite : uint16_t{0};
        if (setsFlags)
        {
            t.written.set(kMac);
            t.fmacFlags = true;
            t.pend(t.flagRem, kMac, 4u);
        }
        if (clip)
        {
            t.written.set(kClip);
            ++t.clips;
        }
        if (decoded.iBit)
            t.write(kI);
        if (lower != 0u)
        {
            if (opHi == 0x11u)
                t.written.set(kClip);
            else if (lowerSpecial)
            {
                if (lowSpecial == 0x38u || lowSpecial == 0x39u || lowSpecial == 0x3Au)
                {
                    t.written.set(kQ);
                    t.divStatus = true;
                    t.pend(t.qRem, kQ, lowSpecial == 0x3Au ? 13u : 7u);
                }
                else if (lowSpecial == 0x40u || lowSpecial == 0x42u || lowSpecial == 0x43u)
                    t.write(kR);
                else if (lowSpecial >= 0x70u && lowSpecial <= 0x7Du)
                {
                    t.written.set(kP);
                    t.pend(t.pRem, kP, decoded.lowerUsage.latency != 0u ? decoded.lowerUsage.latency : 64u);
                }
            }
        }
        t.elapse(1u);
    }
}

namespace vu1dep
{
    const bool g_on = []()
    {
        const char *value = std::getenv("PS2X_VU1_DEPSTATS");
        return value && value[0] == '1';
    }();

    // Program index that last wrote each qword / register lane (0: VIF or never).
    struct Tracker
    {
        int64_t program = 0;
        int64_t memWriter[1024]{};
        int64_t regWriter[49][4]{}; // VF 0..31, ACC 32, VI 33..48
        bool memWrote[1024]{};
        bool regWrote[49][4]{};
        int64_t memDist = INT64_MAX;
        int64_t regDist = INT64_MAX;
        uint32_t regWhy = 0u; // register of the nearest dependency
        uint64_t memHist[6]{};
        uint64_t regHist[6]{};
        uint64_t anyHist[6]{};
        std::map<uint32_t, uint64_t> regCause;
        std::map<uint32_t, std::pair<uint64_t, uint64_t>> byStart; // start pc -> (runs, depends on previous)
        // State when the program started: a write that leaves a value as it
        // was is no dependency (the next program reads the same either way).
        uint32_t regsBefore[49][4]{};
        uint8_t memBefore[16384]{};
    };

    // Register slot lane as raw bits: VF 0..31, ACC 32, VI 33..48 (lane 0).
    uint32_t regBits(const VU1State &state, uint32_t slot, uint32_t lane)
    {
        uint32_t bits = 0u;
        if (slot < 32u)
            std::memcpy(&bits, &state.vf[slot][lane], 4u);
        else if (slot == 32u)
            std::memcpy(&bits, &state.acc[lane], 4u);
        else
            bits = static_cast<uint32_t>(state.vi[slot - 33u]);
        return bits;
    }

    Tracker &tracker()
    {
        static Tracker t;
        return t;
    }

    void memRead(uint32_t byteAddr)
    {
        if (vu1spec::Track *track = vu1spec::t_track)
            track->readMem(byteAddr, 0xFu);
        if (!g_on)
            return;
        Tracker &t = tracker();
        const uint32_t q = (byteAddr / 16u) & 1023u;
        if (t.memWrote[q] || t.memWriter[q] == 0)
            return;
        t.memDist = std::min(t.memDist, t.program - t.memWriter[q]);
    }

    void memWrite(uint32_t byteAddr, uint8_t lanes)
    {
        if (vu1spec::Track *track = vu1spec::t_track)
            track->writeMem(byteAddr, lanes);
        if (!g_on)
            return;
        Tracker &t = tracker();
        const uint32_t q = (byteAddr / 16u) & 1023u;
        t.memWrote[q] = true;
    }

    void vifWrite(uint32_t qword)
    {
        if (!g_on)
            return;
        tracker().memWriter[qword & 1023u] = 0;
    }

    void begin(const VU1State &state, const uint8_t *data)
    {
        Tracker &t = tracker();
        ++t.program;
        for (uint32_t slot = 0u; slot < 49u; ++slot)
            for (uint32_t lane = 0u; lane < 4u; ++lane)
                t.regsBefore[slot][lane] = regBits(state, slot, lane);
        if (data)
            std::memcpy(t.memBefore, data, sizeof(t.memBefore));
        std::memset(t.memWrote, 0, sizeof(t.memWrote));
        std::memset(t.regWrote, 0, sizeof(t.regWrote));
        t.memDist = INT64_MAX;
        t.regDist = INT64_MAX;
    }

    void regRead(uint8_t reg, uint8_t lanes, bool vi)
    {
        Tracker &t = tracker();
        const uint32_t slot = vi ? 33u + reg : reg;
        for (uint32_t lane = 0u; lane < 4u; ++lane)
        {
            if (!((lanes >> lane) & 1u) || t.regWrote[slot][lane] || t.regWriter[slot][lane] == 0)
                continue;
            const int64_t dist = t.program - t.regWriter[slot][lane];
            if (dist < t.regDist)
            {
                t.regDist = dist;
                t.regWhy = slot;
            }
        }
    }

    void regWrite(uint8_t reg, uint8_t lanes, bool vi)
    {
        Tracker &t = tracker();
        const uint32_t slot = vi ? 33u + reg : reg;
        for (uint32_t lane = 0u; lane < 4u; ++lane)
        {
            if (!((lanes >> lane) & 1u))
                continue;
            t.regWrote[slot][lane] = true;
        }
    }

    void end(uint32_t startPc, const VU1State &state, const uint8_t *data)
    {
        Tracker &t = tracker();
        for (uint32_t slot = 0u; slot < 49u; ++slot)
            for (uint32_t lane = 0u; lane < 4u; ++lane)
                if (t.regWrote[slot][lane] && regBits(state, slot, lane) != t.regsBefore[slot][lane])
                    t.regWriter[slot][lane] = t.program;
        for (uint32_t q = 0u; q < 1024u && data; ++q)
            if (t.memWrote[q] && std::memcmp(data + q * 16u, t.memBefore + q * 16u, 16u) != 0)
                t.memWriter[q] = t.program;
        const auto bucket = [](int64_t dist) { return dist == INT64_MAX ? 5u : static_cast<uint32_t>(std::min<int64_t>(dist, 4)); };
        ++t.memHist[bucket(t.memDist)];
        ++t.regHist[bucket(t.regDist)];
        ++t.anyHist[bucket(std::min(t.memDist, t.regDist))];
        if (t.regDist == 1)
            ++t.regCause[t.regWhy];
        auto &start = t.byStart[startPc];
        ++start.first;
        if (std::min(t.memDist, t.regDist) == 1)
            ++start.second;
        if ((t.program % 20000) != 0)
            return;
        const auto line = [&](const char *name, const uint64_t *hist)
        {
            const double total = static_cast<double>(t.program);
            std::fprintf(stderr, "  %s: prev %.1f%% 2 back %.1f%% 3 back %.1f%% 4+ back %.1f%% none %.1f%%\n", name,
                         100.0 * hist[1] / total, 100.0 * hist[2] / total, 100.0 * hist[3] / total,
                         100.0 * hist[4] / total, 100.0 * hist[5] / total);
        };
        std::fprintf(stderr, "[vu1:dep] %lld programs (nearest earlier program that wrote something read first)\n",
                     static_cast<long long>(t.program));
        line("memory", t.memHist);
        line("registers", t.regHist);
        line("either", t.anyHist);
        std::fprintf(stderr, "  registers read from the previous program:");
        for (const auto &[slot, count] : t.regCause)
        {
            if (slot < 32u)
                std::fprintf(stderr, " vf%u=%llu", slot, static_cast<unsigned long long>(count));
            else if (slot == 32u)
                std::fprintf(stderr, " acc=%llu", static_cast<unsigned long long>(count));
            else
                std::fprintf(stderr, " vi%u=%llu", slot - 33u, static_cast<unsigned long long>(count));
        }
        std::fprintf(stderr, "\n  by start pc (runs, depend on previous):");
        for (const auto &[pc, counts] : t.byStart)
            std::fprintf(stderr, " %04x=%llu/%llu", pc, static_cast<unsigned long long>(counts.first),
                         static_cast<unsigned long long>(counts.second));
        std::fprintf(stderr, "\n");
    }
}

void VU1Interpreter::addVfRead(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (lanes == 0u)
        return;
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
        {
            usage.vfRead[index].lanes |= lanes;
            return;
        }
    }
    if (usage.vfReadCount < usage.vfRead.size())
        usage.vfRead[usage.vfReadCount++] = {reg, lanes};
}

void VU1Interpreter::addVfWrite(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (reg == 0u || lanes == 0u)
        return;
    if (usage.vfWrite.reg == 0u)
        usage.vfWrite = {reg, lanes};
    else if (usage.vfWrite.reg == reg)
        usage.vfWrite.lanes |= lanes;
}

uint8_t VU1Interpreter::vfReadLanes(const InstructionUsage &usage, uint8_t reg)
{
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
            return usage.vfRead[index].lanes;
    }
    return 0u;
}

VU1Interpreter::VU1Interpreter(Unit unit)
    : m_unit(unit)
{
    reset();
}

void VU1Interpreter::resetScheduler()
{
    // A program that ran to its end leaves nothing in them.
    if (m_nextCommitCycle != UINT64_MAX || m_fdiv.valid)
    {
        m_flagPipeline = {};
        m_fdiv = {};
        m_efu = {};
        m_storePipeline = {};
        m_vfWritePipeline = {};
        m_viWritePipeline = {};
        m_accWritePipeline = {};
        m_nextCommitCycle = UINT64_MAX;
    }
    // The 64 KB packet buffer is refilled before it is read. Clearing it here
    // was a 64 KB memset for every microprogram start.
    m_xgkick.sourceAddress = 0;
    m_xgkick.totalBytes = 0;
    m_xgkick.copiedBytes = 0;
    m_xgkick.currentTagEnd = 0;
    m_xgkick.cycleCredit = 0;
    m_xgkick.issueCycle = 0;
    m_xgkick.active = false;
    m_xgkick.currentTagEop = false;
    m_vfReady = {};
    m_viReady = {};
    m_accReady = {};
    m_vfLatestWrite = {};
    m_viLatestWrite = {};
    m_accLatestWrite = {};
    m_nextWriteSequence = 0;
    m_efuResourceReady = 0;
    m_workingClip = m_state.clip;
    m_viBranchBackupValue = 0;
    m_viBranchBackupReg = 0;
    m_viBranchBackupValid = false;
    m_stopRequested = false;
    m_pendingHaltD = false;
    m_pendingHaltT = false;
}

void VU1Interpreter::reset()
{
    std::memset(&m_state, 0, sizeof(m_state));
    m_state.vf[0][3] = 1.0f;
    m_state.q = 1.0f;
    m_state.r = 0x3F800000u;
    m_cycle = 0;
    resetScheduler();
}

float VU1Interpreter::broadcast(const float *vf, uint8_t bc)
{
    return normalizeOperand(vf[bc & 3u]);
}

float VU1Interpreter::normalizeOperand(float value) const
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t exponent = (bits >> 23) & 0xFFu;
    if (exponent == 0u)
    {
        bits &= 0x80000000u;
    }
    else if (exponent == 0xFFu)
    {
        bits = (bits & 0x80000000u) | 0x7F7FFFFFu;
    }
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

float VU1Interpreter::normalizeResult(float value, uint32_t &laneFlags) const
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = bits & 0x80000000u;
    const uint32_t magnitude = bits & 0x7FFFFFFFu;
    const uint32_t exponent = (bits >> 23) & 0xFFu;

    laneFlags = sign != 0u ? 0x2u : 0u;
    if (magnitude == 0u)
    {
        laneFlags |= 0x1u;
    }
    else if (exponent == 0u)
    {
        laneFlags |= 0x5u;
        bits = sign;
    }
    else if (exponent == 0xFFu)
    {
        laneFlags |= 0x8u;
        bits = sign | 0x7F7FFFFFu;
    }

    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

uint32_t VU1Interpreter::microAddressMask() const
{
    return m_unit == Unit::VU1 ? 0x3FFFu : 0x0FFFu;
}

int32_t VU1Interpreter::readBranchVi(uint8_t reg) const
{
    if (reg == 0u)
        return 0;
    if (m_viBranchBackupValid &&
        m_viBranchBackupReg == reg)
    {
        return m_viBranchBackupValue;
    }
    return m_state.vi[reg];
}

void VU1Interpreter::recordViWriteForBranch(uint8_t reg, int32_t oldValue)
{
    if (reg == 0u)
        return;
    m_viBranchBackupValue = oldValue;
    m_viBranchBackupReg = reg;
    m_viBranchBackupValid = true;
}

void VU1Interpreter::applyDest(float *dst, const float *result, uint8_t dest)
{
    if (dest & 0x8u)
        dst[0] = result[0];
    if (dest & 0x4u)
        dst[1] = result[1];
    if (dest & 0x2u)
        dst[2] = result[2];
    if (dest & 0x1u)
        dst[3] = result[3];
}

void VU1Interpreter::applyDestAcc(const float *result, uint8_t dest)
{
    applyDest(m_state.acc, result, dest);
}

void VU1Interpreter::normalizeFmacResult(float *result, uint8_t dest,
                                         uint8_t laneFlags[4])
{
    for (uint32_t component = 0; component < 4u; ++component)
    {
        laneFlags[component] = 0u;
        if ((dest & laneForComponent(component)) == 0u)
            continue;

        long double exactResult = 0.0L;
        if (calculateFmacExactResult(component, exactResult))
        {
            laneFlags[component] = normalizeFmacExactResult(result[component], exactResult);
            continue;
        }

        uint32_t flags = 0u;
        result[component] = normalizeResult(result[component], flags);
        laneFlags[component] = static_cast<uint8_t>(flags);
    }
}

bool VU1Interpreter::calculateFmacExactResult(uint32_t component,
                                               long double &result) const
{
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu
                                ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu))
                                : 0xFFu;
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);

    const auto operand = [this](float value)
    {
        return static_cast<long double>(normalizeOperand(value));
    };
    const auto vs = [&](uint32_t lane)
    {
        return operand(m_state.vf[fs][lane]);
    };
    const auto vt = [&](uint32_t lane)
    {
        return operand(m_state.vf[ft][lane]);
    };
    const auto acc = [&](uint32_t lane)
    {
        return operand(m_state.acc[lane]);
    };

    const long double q = operand(m_state.q);
    const long double i = operand(m_state.i);

    if (op < 0x3Cu)
    {
        if (op <= 0x03u)
            result = vs(component) + vt(op & 3u);
        else if (op <= 0x07u)
            result = vs(component) - vt(op & 3u);
        else if (op <= 0x0Bu)
            result = acc(component) + vs(component) * vt(op & 3u);
        else if (op <= 0x0Fu)
            result = acc(component) - vs(component) * vt(op & 3u);
        else if (op >= 0x18u && op <= 0x1Bu)
            result = vs(component) * vt(op & 3u);
        else
        {
            switch (op)
            {
            case 0x1Cu:
                result = vs(component) * q;
                break;
            case 0x1Eu:
                result = vs(component) * i;
                break;
            case 0x20u:
                result = vs(component) + q;
                break;
            case 0x21u:
                result = acc(component) + vs(component) * q;
                break;
            case 0x22u:
                result = vs(component) + i;
                break;
            case 0x23u:
                result = acc(component) + vs(component) * i;
                break;
            case 0x24u:
                result = vs(component) - q;
                break;
            case 0x25u:
                result = acc(component) - vs(component) * q;
                break;
            case 0x26u:
                result = vs(component) - i;
                break;
            case 0x27u:
                result = acc(component) - vs(component) * i;
                break;
            case 0x28u:
                result = vs(component) + vt(component);
                break;
            case 0x29u:
                result = acc(component) + vs(component) * vt(component);
                break;
            case 0x2Au:
                result = vs(component) * vt(component);
                break;
            case 0x2Cu:
                result = vs(component) - vt(component);
                break;
            case 0x2Du:
                result = acc(component) - vs(component) * vt(component);
                break;
            case 0x2Eu:
            {
                static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
                static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
                result = component == 3u
                             ? 0.0L
                             : acc(component) - vs(left[component]) * vt(right[component]);
                break;
            }
            default:
                return false;
            }
        }
        return true;
    }

    if (special <= 0x03u)
        result = vs(component) + vt(special & 3u);
    else if (special <= 0x07u)
        result = vs(component) - vt(special & 3u);
    else if (special <= 0x0Bu)
        result = acc(component) + vs(component) * vt(special & 3u);
    else if (special <= 0x0Fu)
        result = acc(component) - vs(component) * vt(special & 3u);
    else if (special >= 0x18u && special <= 0x1Bu)
        result = vs(component) * vt(special & 3u);
    else
    {
        switch (special)
        {
        case 0x1Cu:
            result = vs(component) * q;
            break;
        case 0x1Eu:
            result = vs(component) * i;
            break;
        case 0x20u:
            result = vs(component) + q;
            break;
        case 0x21u:
            result = acc(component) + vs(component) * q;
            break;
        case 0x22u:
            result = vs(component) + i;
            break;
        case 0x23u:
            result = acc(component) + vs(component) * i;
            break;
        case 0x24u:
            result = vs(component) - q;
            break;
        case 0x25u:
            result = acc(component) - vs(component) * q;
            break;
        case 0x26u:
            result = vs(component) - i;
            break;
        case 0x27u:
            result = acc(component) - vs(component) * i;
            break;
        case 0x28u:
            result = vs(component) + vt(component);
            break;
        case 0x29u:
            result = acc(component) + vs(component) * vt(component);
            break;
        case 0x2Au:
            result = vs(component) * vt(component);
            break;
        case 0x2Cu:
            result = vs(component) - vt(component);
            break;
        case 0x2Du:
            result = acc(component) - vs(component) * vt(component);
            break;
        case 0x2Eu:
        {
            static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
            static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
            result = component == 3u
                         ? 0.0L
                         : vs(left[component]) * vt(right[component]);
            break;
        }
        default:
            return false;
        }
    }
    return true;
}

uint8_t VU1Interpreter::normalizeFmacExactResult(float &value,
                                                  long double exactResult) const
{
    const bool negative = std::signbit(exactResult);
    const long double magnitude = std::fabs(exactResult);
    const long double maximum = static_cast<long double>(std::numeric_limits<float>::max());
    const long double minimum = static_cast<long double>(std::numeric_limits<float>::min());
    uint8_t flags = negative ? 0x2u : 0u;

    uint32_t bits = negative ? 0x80000000u : 0u;
    if (magnitude == 0.0L)
    {
        flags |= 0x1u;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude > maximum)
    {
        flags |= 0x8u;
        bits |= 0x7F7FFFFFu;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude < minimum)
    {
        flags |= 0x5u;
        std::memcpy(&value, &bits, sizeof(value));
    }

    return flags;
}

uint32_t VU1Interpreter::calculateFmacProductSticky(uint8_t dest) const
{
    uint32_t extraSticky = 0u;
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu)) : 0xFFu;
    const bool productSum =
        (op >= 0x08u && op <= 0x0Fu) ||
        op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
        op == 0x29u || op == 0x2Du || op == 0x2Eu ||
        (special >= 0x08u && special <= 0x0Fu) ||
        special == 0x21u || special == 0x23u || special == 0x25u ||
        special == 0x27u || special == 0x29u || special == 0x2Du;
    if (!productSum)
        return 0u;

    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((dest & laneForComponent(component)) == 0u)
            continue;
        static constexpr uint8_t crossLeft[4] = {1u, 2u, 0u, 3u};
        static constexpr uint8_t crossRight[4] = {2u, 0u, 1u, 3u};
        const uint8_t leftComponent = op == 0x2Eu ? crossLeft[component] : static_cast<uint8_t>(component);
        const float left = normalizeOperand(m_state.vf[fs][leftComponent]);
        float right = 0.0f;
        if ((op >= 0x08u && op <= 0x0Fu) || (special >= 0x08u && special <= 0x0Fu))
        {
            right = normalizeOperand(m_state.vf[ft][(op >= 0x08u && op <= 0x0Fu ? op : special) & 3u]);
        }
        else if (op == 0x21u || op == 0x25u || special == 0x21u || special == 0x25u)
        {
            right = normalizeOperand(m_state.q);
        }
        else if (op == 0x23u || op == 0x27u || special == 0x23u || special == 0x27u)
        {
            right = normalizeOperand(m_state.i);
        }
        else if (op == 0x2Eu)
        {
            right = normalizeOperand(m_state.vf[ft][crossRight[component]]);
        }
        else
        {
            right = normalizeOperand(m_state.vf[ft][component]);
        }

        float product = left * right;
        const long double exactProduct = static_cast<long double>(left) * static_cast<long double>(right);
        const uint8_t productFlags = normalizeFmacExactResult(product, exactProduct);
        // Product-sum instructions report Z/S/U/O from the add/subtract result
        // as current flags, while every product condition accumulates into the
        // corresponding sticky flag.
        extraSticky |= productFlags & 0xFu;
    }
    return extraSticky;
}

void VU1Interpreter::updateFmacFlags(const uint8_t laneFlags[4], uint8_t dest,
                                     uint32_t extraSticky)
{
    if (dest == 0u)
        return;

    uint32_t mac = 0u;
    uint32_t status = 0u;
    for (uint32_t component = 0; component < 4u; ++component)
    {
        const uint8_t lane = laneForComponent(component);
        if ((dest & lane) == 0u)
            continue;

        const uint32_t flags = laneFlags[component];
        if ((flags & 0x1u) != 0u)
            mac |= lane;
        if ((flags & 0x2u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 4;
        if ((flags & 0x4u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 8;
        if ((flags & 0x8u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 12;
        status |= flags;
    }

    FlagPipelineEntry *entry = nullptr;
    for (FlagPipelineEntry &candidate : m_flagPipeline)
    {
        if (!candidate.valid)
        {
            entry = &candidate;
            break;
        }
    }
    if (!entry)
    {
        reportReservedInstruction(true, 0xFFFFFFFFu);
        return;
    }

    *entry = {};
    entry->valid = true;
    entry->issueCycle = m_cycle;
    entry->readyCycle = m_cycle + kFmacLatency;
    notePipelineReady(entry->readyCycle);
    entry->mac = mac;
    entry->status = status;
    entry->extraSticky = extraSticky;
    entry->writesMac = true;
    entry->writesStatus = true;
}

void VU1Interpreter::applyFmacDest(float *dst, float *result, uint8_t dest)
{
    uint8_t laneFlags[4]{};
    normalizeFmacResult(result, dest, laneFlags);
    updateFmacFlags(laneFlags, dest, calculateFmacProductSticky(dest));
    applyDest(dst, result, dest);
}

void VU1Interpreter::applyFmacDestAcc(float *result, uint8_t dest)
{
    uint8_t laneFlags[4]{};
    normalizeFmacResult(result, dest, laneFlags);
    updateFmacFlags(laneFlags, dest, calculateFmacProductSticky(dest));
    applyDestAcc(result, dest);
}

void VU1Interpreter::queueFsset(uint16_t immediate)
{
    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (entry.valid && entry.issueCycle == m_cycle)
            entry.writesStatus = false;
    }

    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (!entry.valid)
        {
            entry = {};
            entry.valid = true;
            entry.issueCycle = m_cycle;
            entry.readyCycle = m_cycle + kFmacLatency;
            notePipelineReady(entry.readyCycle);
            entry.status = static_cast<uint32_t>(immediate) & 0xFC0u;
            entry.writesSticky = true;
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFFEu);
}

void VU1Interpreter::queueClip(uint32_t clip)
{
    m_workingClip = ((m_workingClip << 6) | (clip & 0x3Fu)) & 0xFFFFFFu;
    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (!entry.valid)
        {
            entry = {};
            entry.valid = true;
            entry.issueCycle = m_cycle;
            entry.readyCycle = m_cycle + kFmacLatency;
            notePipelineReady(entry.readyCycle);
            entry.clip = m_workingClip;
            entry.writesClip = true;
            return;
        }
    }
    reportReservedInstruction(true, 0xFFFFFFFDu);
}

void VU1Interpreter::queueFcset(uint32_t clip)
{
    m_workingClip = clip & 0xFFFFFFu;
    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (entry.valid && entry.issueCycle == m_cycle)
            entry.writesClip = false;
    }
    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (!entry.valid)
        {
            entry = {};
            entry.valid = true;
            entry.issueCycle = m_cycle;
            entry.readyCycle = m_cycle + kFmacLatency;
            notePipelineReady(entry.readyCycle);
            entry.clip = m_workingClip;
            entry.writesClip = true;
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFFAu);
}

void VU1Interpreter::queueQ(float value, uint32_t latency, uint32_t statusDi)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    m_fdiv.valid = true;
    m_fdiv.readyCycle = m_cycle + latency;
    notePipelineReady(m_fdiv.readyCycle);
    m_fdiv.value = value;
    m_fdiv.statusDi = statusDi & 0x30u;
}

void VU1Interpreter::queueP(float value, uint32_t latency)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    for (ScalarPipelineEntry &entry : m_efu)
    {
        if (!entry.valid)
        {
            entry.valid = true;
            entry.readyCycle = m_cycle + latency;
            notePipelineReady(entry.readyCycle);
            entry.value = value;
            // EFU throughput is one cycle shorter than result visibility.
            m_efuResourceReady = m_cycle + (latency > 0u ? latency - 1u : 0u);
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF9u);
}

void VU1Interpreter::queueStore(uint32_t address, const uint32_t words[4], uint8_t laneMask)
{
    if ((address / 16u) == 448u)
    {
        static int noted = 0;
        if (noted < 4)
        {
            ++noted;
            float f[4] = {};
            std::memcpy(f, words, sizeof(f));
            std::printf("[kri] vu istore448 pc %u %g %g %g %g\n", m_state.pc, f[0], f[1], f[2], f[3]);
        }
    }
    for (PendingStore &store : m_storePipeline)
    {
        if (!store.valid)
        {
            store.valid = true;
            store.readyCycle = m_cycle + 1u;
            notePipelineReady(store.readyCycle);
            store.address = address;
            store.laneMask = laneMask;
            std::copy(words, words + 4, store.words.begin());
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFFCu);
}

void VU1Interpreter::queueVfWrite(uint8_t reg, uint8_t laneMask,
                                  const float value[4], uint32_t latency)
{
    if (reg == 0u || laneMask == 0u)
        return;
    for (PendingVfWrite &write : m_vfWritePipeline)
    {
        if (!write.valid)
        {
            write = {};
            write.valid = true;
            write.readyCycle = m_cycle + latency;
            notePipelineReady(write.readyCycle);
            write.sequence = ++m_nextWriteSequence;
            write.reg = reg;
            write.laneMask = laneMask;
            std::copy(value, value + 4, write.value.begin());
            for (uint32_t bits = laneMask & 0xFu; bits != 0u; bits &= bits - 1u)
                m_vfLatestWrite[reg][componentOfLane(bits)] = write.sequence;
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF7u);
}

void VU1Interpreter::queueViWrite(uint8_t reg, int32_t value, uint32_t latency)
{
    if (reg == 0u)
        return;
    for (PendingViWrite &write : m_viWritePipeline)
    {
        if (!write.valid)
        {
            write = {};
            write.valid = true;
            write.readyCycle = m_cycle + latency;
            notePipelineReady(write.readyCycle);
            write.sequence = ++m_nextWriteSequence;
            write.reg = reg;
            write.value = value;
            m_viLatestWrite[reg] = write.sequence;
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF6u);
}

void VU1Interpreter::queueAccWrite(uint8_t laneMask, const float value[4], uint32_t latency)
{
    if (laneMask == 0u)
        return;
    for (PendingAccWrite &write : m_accWritePipeline)
    {
        if (!write.valid)
        {
            write = {};
            write.valid = true;
            write.readyCycle = m_cycle + latency;
            notePipelineReady(write.readyCycle);
            write.sequence = ++m_nextWriteSequence;
            write.laneMask = laneMask;
            std::copy(value, value + 4, write.value.begin());
            for (uint32_t bits = laneMask & 0xFu; bits != 0u; bits &= bits - 1u)
                m_accLatestWrite[componentOfLane(bits)] = write.sequence;
            return;
        }
    }
    reportReservedInstruction(true, 0xFFFFFFF5u);
}

void VU1Interpreter::commitReadyPipelines()
{
    if (m_cycle < m_nextCommitCycle)
        return;

    uint64_t next = UINT64_MAX;
    const auto pending = [&](bool valid, uint64_t readyCycle)
    {
        if (!valid)
            return false;
        if (readyCycle > m_cycle)
        {
            next = std::min(next, readyCycle);
            return false;
        }
        return true;
    };

    int readyFlags[kMaxFlagEntries];
    int readyFlagCount = 0;
    for (int index = 0; index < static_cast<int>(m_flagPipeline.size()); ++index)
    {
        if (!pending(m_flagPipeline[static_cast<size_t>(index)].valid, m_flagPipeline[static_cast<size_t>(index)].readyCycle))
            continue;
        readyFlags[readyFlagCount++] = index;
    }
    std::stable_sort(readyFlags, readyFlags + readyFlagCount, [&](int a, int b)
                     { return m_flagPipeline[static_cast<size_t>(a)].readyCycle < m_flagPipeline[static_cast<size_t>(b)].readyCycle; });
    for (int ready = 0; ready < readyFlagCount; ++ready)
    {
        FlagPipelineEntry &entry = m_flagPipeline[static_cast<size_t>(readyFlags[ready])];
        if (entry.writesMac)
            m_state.mac = entry.mac;
        if (entry.writesStatus)
        {
            const uint32_t current = entry.status & 0xFu;
            m_state.status = (m_state.status & 0xFF0u) | current | ((current | entry.extraSticky) << 6);
        }
        if (entry.writesSticky)
        {
            m_state.status = (m_state.status & 0x03Fu) | (entry.status & 0xFC0u);
        }
        if (entry.writesClip)
            m_state.clip = entry.clip;
        entry = {};
    }

    if (pending(m_fdiv.valid, m_fdiv.readyCycle))
    {
        m_state.q = m_fdiv.value;
        const uint32_t currentDi = m_fdiv.statusDi & 0x30u;
        m_state.status = (m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
        m_fdiv = {};
    }

    for (ScalarPipelineEntry &entry : m_efu)
    {
        if (pending(entry.valid, entry.readyCycle))
        {
            m_state.p = entry.value;
            entry = {};
        }
    }

    for (PendingStore &store : m_storePipeline)
    {
        if (!pending(store.valid, store.readyCycle))
            continue;
        if (m_activeVuData && store.address + 16u <= m_activeVuDataSize)
        {
            uint64_t lo = 0u;
            uint64_t hi = 0u;
            std::memcpy(&lo, m_activeVuData + store.address, 8u);
            std::memcpy(&hi, m_activeVuData + store.address + 8u, 8u);
            uint32_t oldWords[4]{};
            std::memcpy(oldWords, &lo, 8u);
            std::memcpy(oldWords + 2, &hi, 8u);
            for (uint32_t bits = store.laneMask & 0xFu; bits != 0u; bits &= bits - 1u)
            {
                const uint32_t component = componentOfLane(bits);
                oldWords[component] = store.words[component];
            }
            std::memcpy(&lo, oldWords, 8u);
            std::memcpy(&hi, oldWords + 2, 8u);
            std::memcpy(m_activeVuData + store.address, &lo, 8u);
            std::memcpy(m_activeVuData + store.address + 8u, &hi, 8u);
            if (vu1dep::memHooks() && m_unit == Unit::VU1)
                vu1dep::memWrite(store.address, store.laneMask);
        }
        store = {};
    }

    for (PendingVfWrite &write : m_vfWritePipeline)
    {
        if (!pending(write.valid, write.readyCycle))
            continue;
        for (uint32_t bits = write.laneMask & 0xFu; bits != 0u; bits &= bits - 1u)
        {
            const uint32_t component = componentOfLane(bits);
            if (m_vfLatestWrite[write.reg][component] == write.sequence)
                m_state.vf[write.reg][component] = write.value[component];
        }
        write = {};
    }

    for (PendingViWrite &write : m_viWritePipeline)
    {
        if (!pending(write.valid, write.readyCycle))
            continue;
        if (m_viLatestWrite[write.reg] == write.sequence)
            m_state.vi[write.reg] = static_cast<int16_t>(write.value);
        write = {};
    }

    for (PendingAccWrite &write : m_accWritePipeline)
    {
        if (!pending(write.valid, write.readyCycle))
            continue;
        for (uint32_t bits = write.laneMask & 0xFu; bits != 0u; bits &= bits - 1u)
        {
            const uint32_t component = componentOfLane(bits);
            if (m_accLatestWrite[component] == write.sequence)
                m_state.acc[component] = write.value[component];
        }
        write = {};
    }

    m_nextCommitCycle = next;
}

namespace
{
    // PATH1 copies a packet two cycles per quadword while the program goes on,
    // and Kri has a program that stores into a packet on its way, so that is
    // kept. Most kicks are followed by nothing but the end of the program
    // though: those packets go out whole, which cannot change a byte of them.
    // PS2X_VU1_KICK=0 copies every packet slowly; =verify does too, and
    // compares those that would have gone out whole.
    enum class Kick : uint8_t
    {
        Slow,
        Whole,
        Verify,
    };
    Kick kickMode()
    {
        static const Kick mode = []
        {
            const char *value = std::getenv("PS2X_VU1_KICK");
            return !value ? Kick::Whole : value[0] == '0' ? Kick::Slow : value[0] == 'v' ? Kick::Verify : Kick::Whole;
        }();
        return mode;
    }

    struct KickCheck
    {
        uint32_t source = 0u;
        std::vector<uint8_t> memory;
    };
    thread_local std::deque<KickCheck> t_kickChecks;
}

// True when a program at pc has nothing left but NOPs, constants and more kicks.
bool VU1Interpreter::onlyEndFollows(uint32_t pc)
{
    const uint8_t *code = m_activeMemory ? m_activeMemory->getVU1Code() : nullptr;
    if (!code)
        return false;
    const uint64_t generation = m_activeMemory->getVU1CodeGeneration();
    if (m_endFollowsGeneration != generation)
    {
        m_endFollowsGeneration = generation;
        m_endFollows.fill(0u);
    }
    pc &= microAddressMask();
    uint8_t &known = m_endFollows[pc / 8u];
    if (known != 0u)
        return known == 1u;
    known = 2u;
    bool last = false;
    for (uint32_t pair = 0u; pair < 16u && pc + 8u <= PS2_VU1_CODE_SIZE; ++pair, pc += 8u)
    {
        static constexpr uint32_t kNopUpper = 0x000002FFu, kNopLower = 0x8000033Cu, kEnd = 0x40000000u;
        uint32_t words[2];
        std::memcpy(words, code + pc, sizeof(words));
        const bool nop = words[0] == kNopLower;
        const bool kick = (words[0] & 0xFE0007FFu) == 0x800006FCu;
        const bool constant = (words[0] >> 25) == 0x08u || (words[0] >> 25) == 0x09u; // IADDIU, ISUBIU
        if ((words[1] & ~kEnd) != kNopUpper || !(nop || kick || constant))
            return false;
        if (last)
        {
            known = 1u;
            return true;
        }
        last = (words[1] & kEnd) != 0u;
    }
    return false;
}

bool VU1Interpreter::sendNativeKick(void *context, uint32_t cycles, uint32_t kickAddr, uint32_t kickAt)
{
    NativeKickSync *sync = static_cast<NativeKickSync *>(context);
    VU1Interpreter *self = sync->self;
    if (!self->onlyEndFollows(self->m_state.pc))
        return false;
    if (kickMode() == Kick::Verify)
    {
        t_kickChecks.push_back({(kickAddr * 16u) % self->m_activeVuDataSize,
                                std::vector<uint8_t>(self->m_activeVuData, self->m_activeVuData + self->m_activeVuDataSize)});
        return false;
    }
    if (self->m_xgkick.active) // one the interpreter began
        return false;
    self->startXgkick(kickAddr);
    self->m_xgkick.cycleCredit = 0x7FFFFFFFu;
    self->drainXgkick();
    sync->startedHere = true;
    sync->kickAt = kickAt;
    sync->kickAddr = kickAddr;
    sync->synced = cycles;
    return !self->m_xgkick.active;
}

uint32_t VU1Interpreter::syncNativeKick(void *context, uint32_t cycles, uint32_t kickAddr, uint32_t kickAt)
{
    NativeKickSync *sync = static_cast<NativeKickSync *>(context);
    VU1Interpreter *self = sync->self;
    if (cycles > sync->synced)
    {
        const bool differentKick = kickAt != 0xFFFFFFFFu &&
                                   (!sync->startedHere || sync->kickAt != kickAt || sync->kickAddr != kickAddr);
        if (differentKick && !self->m_xgkick.active)
        {
            self->startXgkick(kickAddr);
            const uint32_t span = cycles > kickAt ? cycles - kickAt : 0u;
            self->m_xgkick.cycleCredit += span;
            self->drainXgkick();
            sync->startedHere = true;
            sync->kickAt = kickAt;
            sync->kickAddr = kickAddr;
            sync->synced = cycles;
        }
        else if (self->m_xgkick.active)
        {
            self->m_xgkick.cycleCredit += cycles - sync->synced;
            self->drainXgkick();
            sync->synced = cycles;
        }
    }
    if (!self->m_xgkick.active)
        return 0u;
    // One qword per two cycles. A tag whose length is not known yet costs the
    // next qword; the caller asks again once that tag has been read.
    uint32_t bytesLeft = 16u;
    if (self->m_xgkick.currentTagEnd > self->m_xgkick.copiedBytes)
        bytesLeft = self->m_xgkick.currentTagEnd - self->m_xgkick.copiedBytes;
    const uint32_t need = (bytesLeft / 16u) * 2u;
    if (need == 0u || self->m_xgkick.cycleCredit >= need)
        return 2u;
    return need - self->m_xgkick.cycleCredit;
}

void VU1Interpreter::drainXgkick()
{
    if (!m_xgkick.active || !m_activeVuData || m_activeVuDataSize == 0u)
        return;
    while (m_xgkick.active && m_xgkick.cycleCredit >= 2u)
    {
        m_xgkick.cycleCredit -= 2u;
        if (m_xgkick.copiedBytes > XgkickPipeline::kBufferSize - 16u)
        {
            reportReservedInstruction(false, 0xFFFFFFFBu);
            m_xgkick.active = false;
            return;
        }

        const uint32_t qwordOffset = m_xgkick.copiedBytes;
        const uint32_t source = (m_xgkick.sourceAddress + m_xgkick.copiedBytes) % m_activeVuDataSize;
        if (vu1spec::Track *track = vu1spec::t_track)
            track->readMem(source, 0xFu);
        if (source + 16u <= m_activeVuDataSize)
        {
            const uint64_t *src64 = reinterpret_cast<const uint64_t *>(m_activeVuData + source);
            uint64_t *dst64 = reinterpret_cast<uint64_t *>(m_xgkick.packet.data() + qwordOffset);
            dst64[0] = src64[0];
            dst64[1] = src64[1];
        }
        else
        {
            for (uint32_t i = 0; i < 16u; ++i)
                m_xgkick.packet[qwordOffset + i] = m_activeVuData[(source + i) % m_activeVuDataSize];
        }
        m_xgkick.copiedBytes += 16u;

        if (m_xgkick.currentTagEnd == 0u)
        {
            uint64_t tagLo = 0;
            std::memcpy(&tagLo, m_xgkick.packet.data() + qwordOffset, sizeof(tagLo));
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t tagBytes = 16u;
            if (format == 0u)
                tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
            else if (format == 1u)
                tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
            else if (format == 2u || format == 3u) // FLG=3 ("disabled" in the GS manual) behaves exactly like IMAGE: NLOOP qwords of image data.
                tagBytes += static_cast<uint64_t>(nloop) * 16u;
            else
            {
                reportReservedInstruction(false, 0xFFFFFFF8u);
                m_xgkick.active = false;
                return;
            }

            if (tagBytes > XgkickPipeline::kBufferSize - qwordOffset)
            {
                reportReservedInstruction(false, 0xFFFFFFFBu);
                m_xgkick.active = false;
                return;
            }
            m_xgkick.currentTagEnd = qwordOffset + static_cast<uint32_t>(tagBytes);
            m_xgkick.currentTagEop = ((tagLo >> 15) & 1u) != 0u;
            if (m_xgkick.currentTagEop)
                m_xgkick.totalBytes = m_xgkick.currentTagEnd;
        }

        // The tag length is known and the bytes are contiguous. One copy
        // covers every qword this credit can pay for.
        if (m_xgkick.currentTagEnd > m_xgkick.copiedBytes && m_xgkick.cycleCredit >= 2u)
        {
            uint32_t bytes = m_xgkick.currentTagEnd - m_xgkick.copiedBytes;
            const uint32_t afford = (m_xgkick.cycleCredit / 2u) * 16u;
            if (bytes > afford)
                bytes = afford;
            const uint32_t sourceNow = (m_xgkick.sourceAddress + m_xgkick.copiedBytes) % m_activeVuDataSize;
            const uint32_t untilWrap = m_activeVuDataSize - sourceNow;
            if (bytes > untilWrap)
                bytes = untilWrap;
            bytes &= ~15u;
            if (bytes >= 16u && m_xgkick.copiedBytes + bytes <= XgkickPipeline::kBufferSize)
            {
                std::memcpy(m_xgkick.packet.data() + m_xgkick.copiedBytes, m_activeVuData + sourceNow, bytes);
                if (vu1spec::Track *track = vu1spec::t_track)
                {
                    for (uint32_t at = 0u; at < bytes; at += 16u)
                        track->readMem(sourceNow + at, 0xFu);
                }
                m_xgkick.copiedBytes += bytes;
                m_xgkick.cycleCredit -= (bytes / 16u) * 2u;
            }
        }

        if (m_xgkick.copiedBytes >= m_xgkick.currentTagEnd)
        {
            if (m_xgkick.currentTagEop)
                finishXgkick();
            else
            {
                // The next transferred qword is another GIFtag.
                m_xgkick.currentTagEnd = 0u;
                m_xgkick.currentTagEop = false;
            }
        }
    }
}

void VU1Interpreter::progressXgkick()
{
    if (!m_xgkick.active || !m_activeVuData || m_activeVuDataSize == 0u)
        return;

    ++m_xgkick.cycleCredit;
    drainXgkick();
}

void VU1Interpreter::finishXgkick()
{
    if (!m_xgkick.active)
        return;

    if (kickMode() == Kick::Verify && m_unit == Unit::VU1)
    {
        static uint64_t s_checked = 0u, s_changed = 0u;
        while (!t_kickChecks.empty() && t_kickChecks.front().source != m_xgkick.sourceAddress)
            t_kickChecks.pop_front(); // never sent
        if (!t_kickChecks.empty())
        {
            const KickCheck &check = t_kickChecks.front();
            bool same = true;
            for (uint32_t at = 0u; at < m_xgkick.totalBytes && same; at += 16u)
                same = std::memcmp(m_xgkick.packet.data() + at, check.memory.data() + (check.source + at) % check.memory.size(), 16u) == 0;
            t_kickChecks.pop_front();
            s_changed += same ? 0u : 1u;
            if ((++s_checked % 100000u) == 0u)
                std::fprintf(stderr, "[vu1:kick] %llu packets compared, %llu changed on their way\n",
                             static_cast<unsigned long long>(s_checked), static_cast<unsigned long long>(s_changed));
        }
    }
    if (m_activeMemory)
        m_activeMemory->submitGifPacket(GifPathId::Path1, m_xgkick.packet.data(), m_xgkick.totalBytes);
    else if (m_activeGs)
        m_activeGs->processGIFPacket(m_xgkick.packet.data(), m_xgkick.totalBytes);
    m_xgkick.active = false;
}

void VU1Interpreter::startXgkick(uint32_t qwordAddress)
{
    if (m_unit != Unit::VU1 || !m_activeVuData || m_activeVuDataSize < 16u)
        return;

    const uint32_t sourceAddress = (qwordAddress * 16u) % m_activeVuDataSize;
    // The packet bytes are overwritten as PATH1 copies them. Zeroing the
    // whole 64KB buffer here was a memset on every kick.
    m_xgkick.sourceAddress = sourceAddress;
    m_xgkick.totalBytes = 0;
    m_xgkick.copiedBytes = 0;
    m_xgkick.currentTagEnd = 0;
    m_xgkick.cycleCredit = 1u; // XGKICK's issue cycle counts toward PATH1.
    m_xgkick.issueCycle = m_cycle;
    m_xgkick.active = true;
    m_xgkick.currentTagEop = false;
}

void VU1Interpreter::advanceOneCycle()
{
    ++m_cycle;
    m_state.cycles = m_cycle;
    // LSU commits become visible at the cycle boundary before PATH1 consumes
    // its next qword from VU memory.
    commitReadyPipelines();
    progressXgkick();
}

void VU1Interpreter::advanceTo(uint64_t targetCycle)
{
    while (m_cycle < targetCycle)
    {
        // A commit is already due. Take one real cycle so it lands before the
        // PATH1 copy of that cycle.
        if (m_nextCommitCycle <= m_cycle)
        {
            advanceOneCycle();
            continue;
        }
        uint64_t limit = targetCycle;
        if (m_nextCommitCycle != UINT64_MAX && m_nextCommitCycle < limit)
            limit = m_nextCommitCycle;
        if (limit <= m_cycle + 1u)
        {
            advanceOneCycle();
            continue;
        }
        // No pipeline write lands on (m_cycle, limit). Catch the kick up
        // through the cycle before `limit`, then take that cycle for real so
        // a commit exactly at `limit` is visible to its own PATH1 qword.
        uint64_t span = limit - 1u - m_cycle;
        if (m_xgkick.active)
        {
            const uint64_t room = 0xFFFFFFFFull - m_xgkick.cycleCredit;
            if (span > room)
                span = room;
            if (span == 0u)
            {
                advanceOneCycle();
                continue;
            }
            m_xgkick.cycleCredit += static_cast<uint32_t>(span);
        }
        m_cycle += span;
        m_state.cycles = m_cycle;
        if (m_xgkick.active)
            drainXgkick();
        advanceOneCycle();
    }
}

bool VU1Interpreter::pipelinesPending() const
{
    if (m_fdiv.valid || m_xgkick.active)
        return true;
    for (const ScalarPipelineEntry &entry : m_efu)
        if (entry.valid)
            return true;
    for (const FlagPipelineEntry &entry : m_flagPipeline)
        if (entry.valid)
            return true;
    for (const PendingStore &store : m_storePipeline)
        if (store.valid)
            return true;
    for (const PendingVfWrite &write : m_vfWritePipeline)
        if (write.valid)
            return true;
    for (const PendingViWrite &write : m_viWritePipeline)
        if (write.valid)
            return true;
    for (const PendingAccWrite &write : m_accWritePipeline)
        if (write.valid)
            return true;
    return false;
}

void VU1Interpreter::flushPipelines()
{
    while (pipelinesPending())
    {
        // The program is over, so nothing else will store into the packet.
        // Finish PATH1 in one drain instead of one qword per cycle.
        if (m_nextCommitCycle == UINT64_MAX && m_xgkick.active)
        {
            const uint32_t oldCredit = m_xgkick.cycleCredit;
            const uint32_t before = m_xgkick.copiedBytes;
            const uint32_t roomQwords = (XgkickPipeline::kBufferSize - before) / 16u;
            const uint64_t credit = static_cast<uint64_t>(oldCredit) + static_cast<uint64_t>(roomQwords) * 2u;
            m_xgkick.cycleCredit = credit > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(credit);
            drainXgkick();
            const uint32_t copiedQwords = (m_xgkick.copiedBytes - before) / 16u;
            const uint32_t need = copiedQwords * 2u;
            if (need > oldCredit)
            {
                m_cycle += static_cast<uint64_t>(need - oldCredit);
                m_state.cycles = m_cycle;
            }
            if (m_xgkick.active)
                advanceOneCycle();
            continue;
        }
        if (m_nextCommitCycle != UINT64_MAX && m_nextCommitCycle > m_cycle)
            advanceTo(m_nextCommitCycle);
        else
            advanceOneCycle();
    }
}

uint64_t VU1Interpreter::calculatePairReadyCycle(const DecodedInstructionPair &decoded) const
{
    uint64_t ready = m_cycle;
    const InstructionUsage *usages[2] = {
        &decoded.upperUsage,
        &decoded.lowerUsage};
    for (const InstructionUsage *usage : usages)
    {
        if (!usage)
            continue;
        for (uint32_t index = 0; index < usage->vfReadCount; ++index)
        {
            const VfAccess &access = usage->vfRead[index];
            for (uint32_t bits = access.lanes & 0xFu; bits != 0u; bits &= bits - 1u)
                ready = std::max(ready, m_vfReady[access.reg][componentOfLane(bits)]);
        }
        for (uint32_t bits = usage->viRead & 0xFFFEu; bits != 0u; bits &= bits - 1u)
            ready = std::max(ready, m_viReady[std::countr_zero(bits)]);
        for (uint32_t bits = usage->accRead & 0xFu; bits != 0u; bits &= bits - 1u)
            ready = std::max(ready, m_accReady[componentOfLane(bits)]);
    }

    if (decoded.lowerUsage.pipeline == PipelineFdiv && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.pipeline == PipelineEfu)
        ready = std::max(ready, m_efuResourceReady);
    if (decoded.lowerUsage.waitQ && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.waitP)
    {
        for (const ScalarPipelineEntry &entry : m_efu)
            if (entry.valid)
                ready = std::max(ready, entry.readyCycle);
    }
    if (decoded.lowerUsage.pipeline == PipelineXgkick && m_xgkick.active)
        ready = std::max(ready, m_cycle + 1u);
    return ready;
}

void VU1Interpreter::markPairWrites(const DecodedInstructionPair &decoded)
{
    const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
    if (lowerWrite.reg != 0u &&
        decoded.suppressedLowerVf != lowerWrite.reg)
    {
        const uint32_t latency = decoded.lowerUsage.vfLatency != 0u
                                     ? decoded.lowerUsage.vfLatency
                                     : decoded.lowerUsage.latency;
        for (uint32_t bits = lowerWrite.lanes & 0xFu; bits != 0u; bits &= bits - 1u)
            m_vfReady[lowerWrite.reg][componentOfLane(bits)] = m_cycle + latency;
    }

    const VfAccess upperWrite = decoded.upperUsage.vfWrite;
    if (upperWrite.reg != 0u)
    {
        const uint32_t latency = decoded.upperUsage.vfLatency != 0u
                                     ? decoded.upperUsage.vfLatency
                                     : decoded.upperUsage.latency;
        for (uint32_t bits = upperWrite.lanes & 0xFu; bits != 0u; bits &= bits - 1u)
            m_vfReady[upperWrite.reg][componentOfLane(bits)] = m_cycle + latency;
    }

    for (uint32_t bits = decoded.lowerUsage.viWrite & 0xFFFEu; bits != 0u; bits &= bits - 1u)
        m_viReady[std::countr_zero(bits)] = m_cycle + (decoded.lowerUsage.viLatency != 0u ? decoded.lowerUsage.viLatency : decoded.lowerUsage.latency);
    for (uint32_t bits = decoded.upperUsage.accWrite & 0xFu; bits != 0u; bits &= bits - 1u)
        m_accReady[componentOfLane(bits)] = m_cycle + kAccForwardLatency;
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeUpperUsage(uint32_t upper) const
{
    InstructionUsage usage;
    usage.pipeline = PipelineFmac;
    usage.latency = kFmacLatency;

    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t dest = DEST(upper);
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    const uint8_t fd = FD(upper);

    if (op <= 0x2Fu)
    {
        addVfRead(usage, fs, dest);
        addVfWrite(usage, fd, dest);
        if (op <= 0x1Bu)
            addVfRead(usage, ft, laneForComponent(op & 3u));
        else if (op >= 0x28u)
            addVfRead(usage, ft, op == 0x2Eu ? 0xEu : dest);
        if (op == 0x08u || op == 0x09u || op == 0x0Au || op == 0x0Bu ||
            op == 0x0Cu || op == 0x0Du || op == 0x0Eu || op == 0x0Fu ||
            op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
            op == 0x29u || op == 0x2Du || op == 0x2Eu)
        {
            usage.accRead = dest;
        }
        return usage;
    }

    if (op >= 0x3Cu)
    {
        const uint8_t special = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
        const bool writesAcc =
            special <= 0x0Fu ||
            (special >= 0x18u && special <= 0x1Cu) ||
            special == 0x1Eu ||
            (special >= 0x20u && special <= 0x2Au) ||
            (special >= 0x2Cu && special <= 0x2Eu);
        if (writesAcc)
        {
            addVfRead(usage, fs, dest);
            if (special <= 0x1Bu)
                addVfRead(usage, ft, laneForComponent(special & 3u));
            else if ((special >= 0x28u && special <= 0x2Eu))
                addVfRead(usage, ft, special == 0x2Eu ? 0xEu : dest);
            usage.accWrite = dest;
            if ((special >= 0x08u && special <= 0x0Fu) ||
                special == 0x21u || special == 0x23u || special == 0x25u ||
                special == 0x27u || special == 0x29u || special == 0x2Du)
            {
                usage.accRead = dest;
            }
        }
        else if (special >= 0x10u && special <= 0x17u)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Du)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Fu)
        {
            addVfRead(usage, fs, 0xEu);
            addVfRead(usage, ft, 0x1u);
            usage.writesClip = true;
        }
        else if (special != 0x2Fu && special != 0x30u)
        {
            usage.reserved = true;
        }
        return usage;
    }

    usage.reserved = true;
    return usage;
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeLowerUsage(uint32_t lower) const
{
    InstructionUsage usage;
    if (lower == 0u || lower == 0x8000033Cu)
        return usage;

    const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
    const uint8_t vfT = FT(lower);
    const uint8_t vfS = FS(lower);
    const uint8_t viT = VIT(lower);
    const uint8_t viS = VIS(lower);
    const uint8_t viD = VID(lower);
    const uint8_t dest = DEST(lower);
    auto readVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viRead |= static_cast<uint16_t>(1u << reg);
    };
    auto writeVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viWrite |= static_cast<uint16_t>(1u << reg);
    };

    switch (opHi)
    {
    case 0x00:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        return usage;
    case 0x01:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viT);
        addVfRead(usage, vfS, dest);
        return usage;
    case 0x04:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x05:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x08:
    case 0x09:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x10:
    case 0x12:
    case 0x13:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(1u);
        return usage;
    case 0x11:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        usage.writesClip = true;
        return usage;
    case 0x14:
    case 0x16:
    case 0x17:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x15:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        return usage;
    case 0x18:
    case 0x1A:
    case 0x1B:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x1C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(viT);
        return usage;
    case 0x20:
        usage.pipeline = PipelineBranch;
        return usage;
    case 0x21:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x24:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x25:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x28:
    case 0x29:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x2C:
    case 0x2D:
    case 0x2E:
    case 0x2F:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x40:
        break;
    default:
        usage.reserved = true;
        return usage;
    }

    const uint8_t direct = static_cast<uint8_t>(lower & 0x3Fu);
    if (direct == 0x30u || direct == 0x31u || direct == 0x34u || direct == 0x35u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        readVi(viT);
        writeVi(viD);
        return usage;
    }
    if (direct == 0x32u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    }
    if (direct < 0x3Cu)
    {
        usage.reserved = true;
        return usage;
    }

    const uint8_t special = static_cast<uint8_t>((lower & 3u) | ((lower >> 4) & 0x7Cu));
    switch (special)
    {
    case 0x30:
    case 0x31:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfRead(usage, vfS, special == 0x31u ? 0xFu : dest);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x34:
    case 0x36:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        usage.viLatency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x35:
    case 0x37:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viT);
        writeVi(viT);
        addVfRead(usage, vfS, dest);
        break;
    case 0x38:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x39:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3A:
        usage.pipeline = PipelineFdiv;
        usage.latency = 13u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3B:
        usage.pipeline = PipelineFdiv;
        usage.waitQ = true;
        break;
    case 0x3C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        writeVi(viT);
        break;
    case 0x3D:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x3E:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        break;
    case 0x3F:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        break;
    case 0x40:
    case 0x41:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x42:
    case 0x43:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x64:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x68:
    case 0x69:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        break;
    case 0x6C:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineXgkick;
        usage.latency = 2u;
        readVi(viS);
        break;
    case 0x70:
    case 0x71:
    case 0x72:
    case 0x73:
    case 0x74:
    case 0x75:
    case 0x76:
    case 0x77:
    case 0x78:
    case 0x79:
    case 0x7A:
    case 0x7C:
    case 0x7D:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        switch (special)
        {
        case 0x70:
            usage.latency = 11u;
            break;
        case 0x71:
        case 0x72:
        case 0x77:
            usage.latency = 18u;
            break;
        case 0x73:
            usage.latency = 24u;
            break;
        case 0x74:
        case 0x75:
        case 0x7C:
            usage.latency = 54u;
            break;
        case 0x76:
        case 0x78:
        case 0x7A:
            usage.latency = 12u;
            break;
        case 0x79:
            usage.latency = 29u;
            break;
        case 0x7D:
            usage.latency = 44u;
            break;
        default:
            break;
        }
        if (special >= 0x70u && special <= 0x73u)
            addVfRead(usage, vfS, 0xEu);
        else if (special == 0x74u)
            addVfRead(usage, vfS, 0xCu);
        else if (special == 0x75u)
            addVfRead(usage, vfS, 0xAu);
        else if (special == 0x76u)
            addVfRead(usage, vfS, 0xFu);
        else
            addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x7B:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        usage.waitP = true;
        break;
    default:
        usage.reserved = true;
        break;
    }
    return usage;
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::decodeInstructionPair(const uint8_t *vuCode, uint32_t pc) const
{
    DecodedInstructionPair decoded;
    std::memcpy(&decoded.lower, vuCode + pc, sizeof(decoded.lower));
    std::memcpy(&decoded.upper, vuCode + pc + sizeof(decoded.lower), sizeof(decoded.upper));
    decoded.iBit = (decoded.upper & 0x80000000u) != 0u;
    decoded.eBit = (decoded.upper & 0x40000000u) != 0u;
    decoded.mBit = (decoded.upper & 0x20000000u) != 0u;
    decoded.dBit = (decoded.upper & 0x10000000u) != 0u;
    decoded.tBit = (decoded.upper & 0x08000000u) != 0u;
    decoded.upperUsage = decodeUpperUsage(decoded.upper);
    if (!decoded.iBit)
        decoded.lowerUsage = decodeLowerUsage(decoded.lower);

    const uint8_t upperWriteReg = decoded.upperUsage.vfWrite.reg;
    if (upperWriteReg != 0u && (vfReadLanes(decoded.lowerUsage, upperWriteReg) != 0u || decoded.lowerUsage.vfWrite.reg == upperWriteReg))
    {
        decoded.upperVfShadowReg = upperWriteReg;
        if (decoded.lowerUsage.vfWrite.reg == upperWriteReg)
            decoded.suppressedLowerVf = upperWriteReg;
    }
    return decoded;
}

void VU1Interpreter::rebuildDecodedCodeCache(const uint8_t *vuCode, uint32_t codeSize,
                                             const PS2Memory *memory, uint64_t generation)
{
    // Pairs are decoded on first use per generation (getDecodedInstructionPairForPc):
    // Kri uploads microcode many times a frame and runs few pairs of it here.
    (void)vuCode;
    m_decodedGeneration.fill(UINT64_MAX);

    m_cachedVuCode = vuCode;
    m_cachedMemory = memory;
    m_cachedCodeSize = codeSize;
    m_cachedCodeGeneration = generation;
    m_decodedCodeCacheValid = true;
}

const VU1Interpreter::DecodedInstructionPair &VU1Interpreter::getDecodedInstructionPairForPc(
    const uint8_t *vuCode, uint32_t codeSize, PS2Memory *memory, uint32_t pc)
{
    const auto uncached = [&]() -> const DecodedInstructionPair &
    {
        m_uncachedDecoded = decodeInstructionPair(vuCode, pc);
        return m_uncachedDecoded;
    };
    if ((pc & 7u) != 0u)
        return uncached();

    const bool trackedVu1Code = memory != nullptr &&
                                ((m_unit == Unit::VU1 && vuCode == memory->getVU1Code()) ||
                                 (m_unit == Unit::VU0 && vuCode == memory->getVU0Code()));
    if (!trackedVu1Code)
        return uncached();

    const uint64_t generation = m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration();
    if (!m_decodedCodeCacheValid ||
        m_cachedVuCode != vuCode ||
        m_cachedMemory != memory ||
        m_cachedCodeSize != codeSize)
    {
        rebuildDecodedCodeCache(vuCode, codeSize, memory, generation);
    }
    m_cachedCodeGeneration = generation;
    const uint32_t pairIndex = pc / 8u;
    if (pairIndex >= kMaxDecodedPairs)
        return uncached();
    if (m_decodedGeneration[pairIndex] != generation)
    {
        m_decodedCodeCache[pairIndex] = decodeInstructionPair(vuCode, pairIndex * 8u);
        m_decodedGeneration[pairIndex] = generation;
    }
    return m_decodedCodeCache[pairIndex];
}

void VU1Interpreter::reportReservedInstruction(bool upper, uint32_t instruction)
{
    if (vu1spec::t_speculative)
    {
        vu1spec::t_reserved = true;
        m_stopRequested = true;
        return;
    }
    RUNTIME_ERROR(
        "[VU" << (m_unit == Unit::VU1 ? "1" : "0")
              << " reserved " << (upper ? "upper" : "lower")
              << "] cycle=" << m_cycle
              << " pc=0x" << std::hex << m_state.pc
              << " instruction=0x" << instruction
              << std::dec << '\n');
    m_stopRequested = true;
}

void VU1Interpreter::execute(uint8_t *vuCode, uint32_t codeSize,
                             uint8_t *vuData, uint32_t dataSize,
                             GS &gs, PS2Memory *memory,
                             uint32_t startPC, uint32_t top, uint32_t itop,
                             uint32_t maxCycles)
{
    resetScheduler();
    m_state.pc = startPC & microAddressMask();
    m_programStart = m_state.pc;
    m_state.ebit = false;
    m_state.haltAfterDelaySlot = false;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    m_state.top = top;
    m_state.itop = itop;
    m_state.branchPending = false;
    m_state.branchTarget = 0;
    m_state.branchDelay = 0;
    m_state.vf[0][0] = 0.0f;
    m_state.vf[0][1] = 0.0f;
    m_state.vf[0][2] = 0.0f;
    m_state.vf[0][3] = 1.0f;
    {
        // The native program needs the VU rounding mode too.
        const unsigned previousCsr = _mm_getcsr();
        _mm_setcsr(previousCsr | 0xE040u);
        const bool done = tryNativeProgram(vuCode, codeSize, vuData, dataSize, gs, memory);
        _mm_setcsr(previousCsr);
        vu1HleReport();
        if (done)
            return;
    }
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
    checkNativeProgram(vuData);
}

// Games end a list with a program that does nothing (NOP[E] and a NOP), and
// Kri does so several hundred times per frame. Only the PC and time move.
bool VU1Interpreter::runEmptyProgram(const uint8_t *vuCode, uint32_t codeSize)
{
    static constexpr uint32_t kNopUpper = 0x000002FFu, kNopLower = 0x8000033Cu, kEnd = 0x40000000u;
    const uint32_t pc = m_state.pc & microAddressMask();
    if (m_unit != Unit::VU1 || pc + 16u >= codeSize || m_state.ebit || m_state.haltAfterDelaySlot ||
        m_nextCommitCycle != UINT64_MAX || m_fdiv.valid || m_xgkick.active)
        return false;
    uint32_t words[4];
    std::memcpy(words, vuCode + pc, sizeof(words));
    if (words[0] != kNopLower || words[1] != (kNopUpper | kEnd) || words[2] != kNopLower || words[3] != kNopUpper)
        return false;
    m_state.pc = pc + 16u;
    m_cycle += 2u;
    m_state.cycles = m_cycle;
    m_viBranchBackupValid = false;
    return true;
}

void VU1Interpreter::resume(uint8_t *vuCode, uint32_t codeSize,
                            uint8_t *vuData, uint32_t dataSize,
                            GS &gs, PS2Memory *memory,
                            uint32_t top, uint32_t itop, uint32_t maxCycles)
{
    m_state.top = top;
    m_state.itop = itop;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    if (!m_state.branchPending && runEmptyProgram(vuCode, codeSize))
        return;
    if (!m_state.branchPending)
    {
        // MSCNT starts the next program at TPC (Kri's world strips: 0x298).
        const uint32_t previousStart = m_programStart;
        m_programStart = m_state.pc & microAddressMask();
        const unsigned previousCsr = _mm_getcsr();
        _mm_setcsr(previousCsr | 0xE040u);
        const bool done = tryNativeProgram(vuCode, codeSize, vuData, dataSize, gs, memory);
        _mm_setcsr(previousCsr);
        vu1HleReport();
        if (done)
            return;
        m_programStart = previousStart;
    }
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
    checkNativeProgram(vuData);
}

// PS2X_VU0_VERIFY reruns VU0 programs interpreted to check the native blocks.
bool g_vu0ForceInterpreter = false;
extern thread_local uint32_t t_vuEvilBranchPc;

void VU1Interpreter::run(uint8_t *vuCode, uint32_t codeSize,
                         uint8_t *vuData, uint32_t dataSize,
                         GS &gs, PS2Memory *memory, uint32_t maxCycles)
{
    m_activeVuData = vuData;
    m_activeVuDataSize = dataSize;
    m_activeGs = &gs;
    m_activeMemory = memory;
    if (vu1dep::g_on && m_unit == Unit::VU1)
        vu1dep::begin(m_state, vuData);

    // VU rounds toward zero and flushes denormals. fesetround goes through the
    // CRT on every microprogram; the native blocks already use this MXCSR.
    const unsigned previousCsr = _mm_getcsr();
    _mm_setcsr(previousCsr | 0xE040u);
    const uint64_t budgetEnd = m_cycle + maxCycles;
    bool programEnded = false;
    const bool programStats = m_unit == Unit::VU1 && vu1ProgramStatsEnabled();
    auto sliceClock = programStats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    uint64_t sliceCycle = m_cycle;
    uint64_t runNative = 0u;
    uint64_t runInterpreted = 0u;
    uint32_t sliceStart = m_programStart;
    uint32_t sliceEnd = sliceStart;
    uint64_t sliceKey = 0u;
    const uint64_t codeGeneration = memory ? memory->getVU1CodeGeneration() : 0u;
    if (programStats)
    {
        if (codeGeneration != m_programKeyGeneration || m_programStart != m_programKeyStart)
        {
            m_programKeyGeneration = codeGeneration;
            m_programKeyStart = m_programStart;
            m_programKey = vu1ProgramKey(vuCode, codeSize, m_programStart, codeGeneration);
        }
        sliceKey = m_programKey;
        sliceEnd = sliceStart + vu1ProgramTable()[sliceKey].pairs * 8u;
    }
    // A call often branches out of the microprogram it started in. Time spent
    // after that belongs to the program at the new PC, not the dispatcher.
    const auto closeSlice = [&](bool ended)
    {
        if (!programStats)
            return;
        const auto now = std::chrono::steady_clock::now();
        noteVu1ProgramRun(sliceKey, sliceStart, runNative, runInterpreted, m_cycle - sliceCycle,
                          static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - sliceClock).count()),
                          ended);
        runNative = 0u;
        runInterpreted = 0u;
        sliceClock = now;
        sliceCycle = m_cycle;
    };
    while (m_cycle < budgetEnd && !m_stopRequested)
    {
        commitReadyPipelines();
        if (m_state.pc + 8u > codeSize)
            break;
        if (programStats && (m_state.pc < sliceStart || m_state.pc >= sliceEnd))
        {
            closeSlice(false);
            sliceStart = m_state.pc;
            sliceKey = vu1ProgramKey(vuCode, codeSize, sliceStart, codeGeneration);
            sliceEnd = sliceStart + vu1ProgramTable()[sliceKey].pairs * 8u;
        }

        // VU0 runs native too: FMAC flags come from the exact result like the
        // interpreter's (PS2X_VU0_VERIFY=1 checks it). PS2X_VU0_NATIVE=0
        // interprets VU0.
        static const bool vu0Native = []
        {
            const char *value = std::getenv("PS2X_VU0_NATIVE");
            return !(value && value[0] == '0');
        }();
        const bool trackedCode = memory != nullptr &&
                                 ((m_unit == Unit::VU1 && vuCode == memory->getVU1Code()) ||
                                  (vu0Native && !g_vu0ForceInterpreter && m_unit == Unit::VU0 && vuCode == memory->getVU0Code()));
        uint32_t interpretedReason = kVuStatsNotEligible;
        if (trackedCode && !m_state.branchPending && !m_state.ebit && !m_state.haltAfterDelaySlot)
        {
            // The first instruction would stall on its operands here anyway;
            // taking the stall now lets a block start on it. An idle pipeline
            // cannot stall, so skip the decode.
            if (m_nextCommitCycle != UINT64_MAX)
            {
                const DecodedInstructionPair &first = getDecodedInstructionPairForPc(vuCode, codeSize, memory, m_state.pc);
                if (!first.upperUsage.reserved && !first.lowerUsage.reserved)
                {
                    uint64_t readyCycle = calculatePairReadyCycle(first);
                    while (readyCycle > m_cycle && readyCycle < budgetEnd)
                    {
                        advanceTo(readyCycle);
                        readyCycle = calculatePairReadyCycle(first);
                    }
                    commitReadyPipelines();
                }
            }
            // Results still in flight are handed to the native block, which
            // runs only if it reads none of them before they would be ready.
            VuPendingWrite inFlight[kMaxPendingVfWrites + kMaxPendingViWrites + kMaxPendingAccWrites + kMaxFlagEntries + 1u];
            VuPendingState pending;
            NativeKickSync kickSync;
            kickSync.self = this;
            pending.writes = inFlight;
            pending.xgkickActive = m_xgkick.active;
            pending.syncXgkick = syncNativeKick;
            pending.kickContext = &kickSync;
            if (m_unit == Unit::VU1 && kickMode() != Kick::Slow)
                pending.kicked = sendNativeKick;
            pending.branchBackupReg = m_viBranchBackupValid ? m_viBranchBackupReg : 0u;
            if (m_nextCommitCycle != UINT64_MAX)
            {
                uint32_t count = 0u;
                bool flagsPending = false;
                for (const FlagPipelineEntry &entry : m_flagPipeline)
                {
                    if (!entry.valid)
                        continue;
                    const VuPendingKind kind = entry.writesClip ? VuPendingKind::Clip : VuPendingKind::Flags;
                    inFlight[count++] = {kind, 0u, 0u, static_cast<uint32_t>(entry.readyCycle - m_cycle)};
                    flagsPending = true;
                }
                for (const PendingVfWrite &write : m_vfWritePipeline)
                {
                    if (write.valid)
                        inFlight[count++] = {VuPendingKind::Vf, write.reg, write.laneMask, static_cast<uint32_t>(write.readyCycle - m_cycle)};
                }
                for (const PendingViWrite &write : m_viWritePipeline)
                {
                    if (write.valid)
                        inFlight[count++] = {VuPendingKind::Vi, write.reg, 0u, static_cast<uint32_t>(write.readyCycle - m_cycle)};
                }
                for (const PendingAccWrite &write : m_accWritePipeline)
                {
                    if (write.valid)
                        inFlight[count++] = {VuPendingKind::Acc, 0u, write.laneMask, static_cast<uint32_t>(write.readyCycle - m_cycle)};
                }
                if (m_fdiv.valid)
                    inFlight[count++] = {VuPendingKind::Q, 0u, 0u, static_cast<uint32_t>(m_fdiv.readyCycle - m_cycle)};
                pending.count = count;
                pending.storePending = std::any_of(m_storePipeline.begin(), m_storePipeline.end(),
                                                   [](const PendingStore &entry) { return entry.valid; });
                pending.commitContext = this;
                pending.commit = [](void *context)
                {
                    VU1Interpreter &self = *static_cast<VU1Interpreter *>(context);
                    for (PendingVfWrite &write : self.m_vfWritePipeline)
                    {
                        if (!write.valid)
                            continue;
                        for (uint32_t bits = write.laneMask & 0xFu; bits != 0u; bits &= bits - 1u)
                        {
                            const uint32_t component = componentOfLane(bits);
                            if (self.m_vfLatestWrite[write.reg][component] == write.sequence)
                                self.m_state.vf[write.reg][component] = write.value[component];
                        }
                        write = {};
                    }
                    for (PendingViWrite &write : self.m_viWritePipeline)
                    {
                        if (!write.valid)
                            continue;
                        if (self.m_viLatestWrite[write.reg] == write.sequence)
                            self.m_state.vi[write.reg] = static_cast<int16_t>(write.value);
                        write = {};
                    }
                    for (PendingAccWrite &write : self.m_accWritePipeline)
                    {
                        if (!write.valid)
                            continue;
                        for (uint32_t bits = write.laneMask & 0xFu; bits != 0u; bits &= bits - 1u)
                        {
                            const uint32_t component = componentOfLane(bits);
                            if (self.m_accLatestWrite[component] == write.sequence)
                                self.m_state.acc[component] = write.value[component];
                        }
                        write = {};
                    }
                    // An in-flight DIV lands too: the block reads state.q, and
                    // conflictsWithPending has checked that nothing in it reads
                    // Q, status or the divider before the result is due. Left
                    // here, a MULq after it used the previous Q (Kri's
                    // per-vertex 1/w), which threw vertices across the screen.
                    if (self.m_fdiv.valid)
                    {
                        self.m_state.q = self.m_fdiv.value;
                        const uint32_t currentDi = self.m_fdiv.statusDi & 0x30u;
                        self.m_state.status = (self.m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
                        self.m_fdiv = {};
                    }
                };
                if (flagsPending)
                    pending.commitFlags = [](void *context, uint32_t within)
                {
                    VU1Interpreter &self = *static_cast<VU1Interpreter *>(context);
                    for (;;)
                    {
                        FlagPipelineEntry *oldest = nullptr;
                        for (FlagPipelineEntry &entry : self.m_flagPipeline)
                        {
                            if (!entry.valid)
                                continue;
                            if (entry.readyCycle - self.m_cycle > within)
                                continue;
                            if (!oldest || entry.readyCycle < oldest->readyCycle)
                                oldest = &entry;
                        }
                        if (!oldest)
                            break;
                        if (oldest->writesMac)
                            self.m_state.mac = oldest->mac;
                        if (oldest->writesStatus)
                        {
                            const uint32_t current = oldest->status & 0xFu;
                            self.m_state.status = (self.m_state.status & 0xFF0u) | current | ((current | oldest->extraSticky) << 6);
                        }
                        if (oldest->writesSticky)
                            self.m_state.status = (self.m_state.status & 0x03Fu) | (oldest->status & 0xFC0u);
                        if (oldest->writesClip)
                            self.m_state.clip = oldest->clip;
                        *oldest = {};
                    }
                };
            }

            const uint64_t generation = m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration();
            uint32_t freeFlagSlots = 0u;
            for (const FlagPipelineEntry &entry : m_flagPipeline)
            {
                if (!entry.valid)
                    ++freeFlagSlots;
            }
            const VuNativeResult native = vu1RunNativeBlock(m_state, vuCode, codeSize, vuData, dataSize, generation, m_cycle, budgetEnd, m_workingClip, freeFlagSlots, pending);
            if (native.ran)
            {
                m_cycle += native.instructions;
                const bool sameKick = native.xgkick && kickSync.startedHere &&
                                      kickSync.kickAt == native.xgkickIndex &&
                                      kickSync.kickAddr == native.xgkickAddr;
                if (native.xgkick && !sameKick && !m_xgkick.active)
                {
                    // startXgkick counts the issue before its cycle. The
                    // remaining add is one progress per cycle from the kick
                    // through the end of the run, then the copies drain.
                    startXgkick(native.xgkickAddr);
                    m_xgkick.cycleCredit += native.instructions - native.xgkickIndex;
                    drainXgkick();
                }
                else if (m_xgkick.active && (kickSync.startedHere || kickSync.synced > 0u))
                {
                    // Copies before each store were drained as the chain crossed
                    // it. Credit only the cycles after the last of those.
                    if (native.instructions > kickSync.synced)
                    {
                        m_xgkick.cycleCredit += native.instructions - kickSync.synced;
                        drainXgkick();
                    }
                }
                else if (m_xgkick.active)
                {
                    // The block stored nothing, so PATH1 reads the same bytes
                    // it would have read cycle by cycle.
                    m_xgkick.cycleCredit += native.instructions - 1u;
                    progressXgkick();
                }
                m_workingClip = native.workingClip;
                for (uint32_t clip = 0u; clip < native.clipCount; ++clip)
                {
                    const VuClipTail &snapshot = native.clips[clip];
                    // Latency is 4. A CLIP early in a long block is already
                    // architecturally visible; subtracting in uint32 used to
                    // wrap and flushPipelines then spun for 2^32 cycles.
                    const uint32_t visibleAt = snapshot.index + 4u;
                    if (visibleAt <= native.instructions)
                    {
                        m_state.clip = snapshot.working;
                        continue;
                    }
                    const uint32_t remaining = visibleAt - native.instructions;
                    for (FlagPipelineEntry &entry : m_flagPipeline)
                    {
                        if (entry.valid)
                            continue;
                        entry = {};
                        entry.valid = true;
                        entry.issueCycle = m_cycle - native.instructions + snapshot.index;
                        entry.readyCycle = m_cycle + remaining;
                        entry.clip = snapshot.working;
                        entry.writesClip = true;
                        notePipelineReady(entry.readyCycle);
                        break;
                    }
                }
                if (native.divPending)
                {
                    if (native.divRemaining == 0u)
                    {
                        m_state.q = native.divValue;
                        const uint32_t currentDi = native.divStatus & 0x30u;
                        m_state.status = (m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
                    }
                    else
                    {
                        m_fdiv.valid = true;
                        m_fdiv.readyCycle = m_cycle + native.divRemaining;
                        m_fdiv.value = native.divValue;
                        m_fdiv.statusDi = native.divStatus & 0x30u;
                        notePipelineReady(m_fdiv.readyCycle);
                    }
                }
                for (uint32_t tail = 0u; tail < native.flagTailCount; ++tail)
                {
                    const VuFlagSlot &flags = native.flagTails[tail];
                    for (FlagPipelineEntry &entry : m_flagPipeline)
                    {
                        if (entry.valid)
                            continue;
                        entry = {};
                        entry.valid = true;
                        entry.issueCycle = m_cycle - native.instructions + flags.index;
                        const uint32_t due = flags.index + kFmacLatency;
                        const uint32_t remaining = due > native.instructions ? due - native.instructions : 0u;
                        entry.readyCycle = m_cycle + remaining;
                        entry.mac = flags.mac;
                        entry.status = flags.status;
                        entry.extraSticky = flags.sticky;
                        entry.writesMac = true;
                        entry.writesStatus = true;
                        notePipelineReady(entry.readyCycle);
                        break;
                    }
                }
                for (uint32_t tail = 0u; tail < native.tailCount; ++tail)
                {
                    const VuTailWrite &write = native.tails[tail];
                    const uint32_t due = write.index + 4u;
                    const uint32_t remaining = due > native.instructions ? due - native.instructions : 0u;
                    if (remaining == 0u)
                    {
                        for (uint32_t bits = write.lanes & 0xFu; bits != 0u; bits &= bits - 1u)
                        {
                            const uint32_t component = componentOfLane(bits);
                            m_state.vf[write.reg][component] = write.value[component];
                        }
                    }
                    else
                    {
                        queueVfWrite(static_cast<uint8_t>(write.reg), static_cast<uint8_t>(write.lanes), write.value, remaining);
                        for (uint32_t bits = write.lanes & 0xFu; bits != 0u; bits &= bits - 1u)
                        {
                            const uint32_t component = componentOfLane(bits);
                            m_vfReady[write.reg][component] = m_cycle + remaining;
                        }
                    }
                }
                if (native.delayVi)
                {
                    m_viBranchBackupValue = native.delayViOld;
                    m_viBranchBackupReg = native.delayViReg;
                    m_viBranchBackupValid = true;
                }
                else
                {
                    m_viBranchBackupValid = false;
                }
                m_state.vf[0][0] = 0.0f;
                m_state.vf[0][1] = 0.0f;
                m_state.vf[0][2] = 0.0f;
                m_state.vf[0][3] = 1.0f;
                m_state.vi[0] = 0;
                if (m_unit == Unit::VU1)
                    noteNativeStats(true, native.instructions, 0u);
                runNative += native.instructions;
                continue;
            }
            interpretedReason = native.reject;
        }
        if (m_unit == Unit::VU1)
            noteNativeStats(false, 1u, interpretedReason);
        ++runInterpreted;

        const DecodedInstructionPair &decoded = getDecodedInstructionPairForPc(vuCode, codeSize, memory, m_state.pc);
        if (decoded.upperUsage.reserved || decoded.lowerUsage.reserved)
        {
            reportReservedInstruction(decoded.upperUsage.reserved, decoded.upperUsage.reserved ? decoded.upper : decoded.lower);
            break;
        }
        if (vu1spec::Track *track = vu1spec::t_track; track && m_unit == Unit::VU1)
            noteSpecPair(*track, decoded, m_state.pc);
        if (vu1dep::g_on && m_unit == Unit::VU1)
        {
            for (const InstructionUsage *usage : {&decoded.upperUsage, &decoded.lowerUsage})
            {
                for (uint8_t i = 0; i < usage->vfReadCount; ++i)
                    vu1dep::regRead(usage->vfRead[i].reg, usage->vfRead[i].lanes, false);
                for (uint32_t bits = usage->viRead & 0xFFFEu; bits != 0u; bits &= bits - 1u)
                    vu1dep::regRead(static_cast<uint8_t>(std::countr_zero(bits)), 1u, true);
                if (usage->accRead)
                    vu1dep::regRead(32u, usage->accRead, false);
            }
            for (const InstructionUsage *usage : {&decoded.upperUsage, &decoded.lowerUsage})
            {
                if (usage->vfWrite.reg != 0u)
                    vu1dep::regWrite(usage->vfWrite.reg, usage->vfWrite.lanes, false);
                for (uint32_t bits = usage->viWrite & 0xFFFEu; bits != 0u; bits &= bits - 1u)
                    vu1dep::regWrite(static_cast<uint8_t>(std::countr_zero(bits)), 1u, true);
                if (usage->accWrite)
                    vu1dep::regWrite(32u, usage->accWrite, false);
            }
        }

        uint64_t readyCycle = calculatePairReadyCycle(decoded);
        while (readyCycle > m_cycle)
        {
            if (readyCycle >= budgetEnd)
            {
                advanceTo(budgetEnd);
                break;
            }
            advanceTo(readyCycle);
            readyCycle = calculatePairReadyCycle(decoded);
        }
        if (m_cycle >= budgetEnd)
            break;

        uint8_t writtenVi = 0u;
        int32_t oldVi = 0;
        if (const uint32_t viWrites = decoded.lowerUsage.viWrite & 0xFFFEu; viWrites != 0u)
        {
            writtenVi = static_cast<uint8_t>(std::countr_zero(viWrites));
            oldVi = m_state.vi[writtenVi];
        }

        const VfAccess upperWrite = decoded.upperUsage.vfWrite;
        const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
        const bool hasUpperWrite = upperWrite.reg != 0u;
        const bool hasLowerWrite = lowerWrite.reg != 0u && decoded.suppressedLowerVf != lowerWrite.reg;
        const bool hasDistinctLowerWrite = hasLowerWrite && (!hasUpperWrite || lowerWrite.reg != upperWrite.reg);
        float oldUpperVf[4]{};
        float newUpperVf[4]{};
        float oldLowerVf[4]{};
        float newLowerVf[4]{};
        float oldAcc[4]{};
        float newAcc[4]{};
        if (hasUpperWrite)
            std::memcpy(oldUpperVf, m_state.vf[upperWrite.reg], sizeof(oldUpperVf));
        if (hasDistinctLowerWrite)
            std::memcpy(oldLowerVf, m_state.vf[lowerWrite.reg], sizeof(oldLowerVf));
        if (decoded.upperUsage.accWrite != 0u)
            std::memcpy(oldAcc, m_state.acc, sizeof(oldAcc));

        if (decoded.iBit)
        {
            execUpper(decoded.upper);
            float immediate = 0.0f;
            std::memcpy(&immediate, &decoded.lower, sizeof(immediate));
            m_state.i = normalizeOperand(immediate);
        }
        else if (decoded.upperVfShadowReg != 0u)
        {
            float oldVf[4]{};
            float upperVf[4]{};
            std::memcpy(oldVf,
                        m_state.vf[decoded.upperVfShadowReg],
                        sizeof(oldVf));
            execUpper(decoded.upper);
            std::memcpy(upperVf,
                        m_state.vf[decoded.upperVfShadowReg],
                        sizeof(upperVf));
            std::memcpy(m_state.vf[decoded.upperVfShadowReg],
                        oldVf,
                        sizeof(oldVf));
            execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
            std::memcpy(m_state.vf[decoded.upperVfShadowReg],
                        upperVf,
                        sizeof(upperVf));
        }
        else
        {
            execUpper(decoded.upper);
            execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
        }

        m_viBranchBackupValid = false;

        if (hasUpperWrite)
        {
            std::memcpy(newUpperVf, m_state.vf[upperWrite.reg], sizeof(newUpperVf));
            std::memcpy(m_state.vf[upperWrite.reg], oldUpperVf, sizeof(oldUpperVf));
            const uint32_t latency =
                decoded.upperUsage.vfLatency != 0u
                    ? decoded.upperUsage.vfLatency
                    : decoded.upperUsage.latency;
            queueVfWrite(upperWrite.reg, upperWrite.lanes, newUpperVf, latency);
        }
        if (hasDistinctLowerWrite)
        {
            std::memcpy(newLowerVf, m_state.vf[lowerWrite.reg], sizeof(newLowerVf));
            std::memcpy(m_state.vf[lowerWrite.reg], oldLowerVf, sizeof(oldLowerVf));
            const uint32_t latency = decoded.lowerUsage.vfLatency != 0u
                                         ? decoded.lowerUsage.vfLatency
                                         : decoded.lowerUsage.latency;
            queueVfWrite(lowerWrite.reg, lowerWrite.lanes, newLowerVf, latency);
        }
        if (decoded.upperUsage.accWrite != 0u)
        {
            std::memcpy(newAcc, m_state.acc, sizeof(newAcc));
            std::memcpy(m_state.acc, oldAcc, sizeof(oldAcc));
            // ACC is forwarded to the next upper instruction. Its arithmetic
            // flags still use the normal four-cycle FMAC timeline.
            queueAccWrite(decoded.upperUsage.accWrite, newAcc,
                          kAccForwardLatency);
        }
        if (writtenVi != 0u)
        {
            const int32_t newVi = m_state.vi[writtenVi];
            m_state.vi[writtenVi] = oldVi;
            const uint32_t latency =
                decoded.lowerUsage.viLatency != 0u
                    ? decoded.lowerUsage.viLatency
                    : decoded.lowerUsage.latency;
            queueViWrite(writtenVi, newVi, latency);
        }

        markPairWrites(decoded);
        if (writtenVi != 0u && decoded.lowerUsage.delaysNextBranchRead)
            recordViWriteForBranch(writtenVi, oldVi);

        m_state.vf[0][0] = 0.0f;
        m_state.vf[0][1] = 0.0f;
        m_state.vf[0][2] = 0.0f;
        m_state.vf[0][3] = 1.0f;
        m_state.vi[0] = 0;

        uint32_t nextPc = m_state.pc + 8u;
        if (nextPc >= codeSize)
            nextPc = 0u;
        m_state.pc = nextPc;
        if (t_vuEvilBranchPc != UINT32_MAX)
        {
            // A branch in a taken branch's delay slot: one instruction at the
            // first target, then the second target (ps2_vu1_lower.cpp).
            m_state.pc = t_vuEvilBranchPc & microAddressMask();
            t_vuEvilBranchPc = UINT32_MAX;
        }

        if (m_state.branchPending)
        {
            if (m_state.branchDelay == 0u)
            {
                m_state.pc = m_state.branchTarget & microAddressMask();
                m_state.branchPending = false;
            }
            else
            {
                --m_state.branchDelay;
            }
        }

        const bool dHalt = decoded.dBit && m_state.dBitEnabled;
        const bool tHalt = decoded.tBit && m_state.tBitEnabled;
        const bool haltBit = dHalt || tHalt;
        const bool haltBranch = haltBit && decoded.lowerUsage.pipeline == PipelineBranch;

        if (m_state.haltAfterDelaySlot)
        {
            m_state.stoppedByD = m_pendingHaltD;
            m_state.stoppedByT = m_pendingHaltT;
            programEnded = true;
        }
        else if (m_state.ebit)
            programEnded = true;
        else if (haltBit && !haltBranch)
        {
            m_state.stoppedByD = dHalt;
            m_state.stoppedByT = tHalt;
            programEnded = true;
        }
        else if (decoded.eBit)
            m_state.ebit = true;
        else if (haltBranch)
        {
            m_state.haltAfterDelaySlot = true;
            m_pendingHaltD = dHalt;
            m_pendingHaltT = tHalt;
        }

        advanceOneCycle();
        if (programEnded)
            break;
    }

    static const bool s_statsEnabled = []
    {
        const char *value = std::getenv("PS2X_VU1_STATS");
        return value && value[0] != '\0' && value[0] != '0';
    }();
    if (s_statsEnabled && m_unit == Unit::VU1)
    {
        struct Stats
        {
            uint64_t runs = 0;
            uint64_t unfinished = 0;
            uint64_t stopped = 0;
            uint64_t maxCycles = 0;
            std::map<uint32_t, uint64_t> unfinishedPcs;
        };
        static Stats s_stats;
        ++s_stats.runs;
        s_stats.maxCycles = std::max<uint64_t>(s_stats.maxCycles, m_cycle - (budgetEnd - maxCycles));
        if (m_stopRequested)
            ++s_stats.stopped;
        else if (!programEnded)
        {
            ++s_stats.unfinished;
            ++s_stats.unfinishedPcs[m_state.pc];
        }
        if ((s_stats.runs % 20000u) == 0u)
        {
            std::ostringstream line;
            line << "[vu1:stats] runs=" << s_stats.runs << " unfinished=" << s_stats.unfinished
                 << " stopped=" << s_stats.stopped << " maxCycles=" << s_stats.maxCycles << std::hex;
            for (const auto &[pc, count] : s_stats.unfinishedPcs)
                line << " pc0x" << pc << "=" << std::dec << count << std::hex;
            std::cerr << line.str() << std::endl;
        }
    }

    if (programEnded)
    {
        flushPipelines();
        m_state.ebit = false;
        m_state.haltAfterDelaySlot = false;
        m_pendingHaltD = false;
        m_pendingHaltT = false;
    }
    m_state.cycles = m_cycle;
    _mm_setcsr(previousCsr);
    closeSlice(programEnded);
    if (vu1dep::g_on && m_unit == Unit::VU1)
        vu1dep::end(m_programStart, m_state, m_activeVuData);
}
