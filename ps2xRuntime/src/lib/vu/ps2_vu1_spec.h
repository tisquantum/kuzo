#pragma once

// Speculative parallel VU1 (PS2X_VU_SPEC, see ps2_vu1_spec.cpp).
//
// A VU1 program may run on a worker thread before the program ahead of it
// has finished, starting from VU memory and registers that lack that
// program's results. While it runs with t_track set, the interpreter and the
// JIT record what it read from the state it started with and what it wrote.
// The committer then checks those reads against the real state and, when
// they match, applies only the writes. Anything uncertain counts as a read.
#include <bit>
#include <cstdint>
#include <cstring>

namespace vu1spec
{
    // Register slots. VF lane c (0 = x) of register r is r * 4 + c.
    constexpr uint32_t kAcc = 128u; // + lane
    constexpr uint32_t kVi = 132u;  // + register (1..15)
    constexpr uint32_t kQ = 148u;
    constexpr uint32_t kI = 149u;
    constexpr uint32_t kP = 150u;
    constexpr uint32_t kR = 151u;
    constexpr uint32_t kMac = 152u;
    constexpr uint32_t kClip = 153u;
    constexpr uint32_t kSlots = 154u;

    struct RegSet
    {
        uint64_t w[3]{};

        void set(uint32_t slot) { w[slot >> 6] |= 1ull << (slot & 63u); }
        bool has(uint32_t slot) const { return ((w[slot >> 6] >> (slot & 63u)) & 1u) != 0u; }
        void setVf(uint8_t reg, uint8_t lanes)
        {
            if (reg == 0u)
                return;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((lanes & (0x8u >> c)) != 0u)
                    set(reg * 4u + c);
            }
        }
        void setAcc(uint8_t lanes)
        {
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((lanes & (0x8u >> c)) != 0u)
                    set(kAcc + c);
            }
        }
        void setVi(uint16_t mask)
        {
            for (uint32_t bits = mask & 0xFFFEu; bits != 0u; bits &= bits - 1u)
                set(kVi + static_cast<uint32_t>(std::countr_zero(bits)));
        }
    };

    struct Track
    {
        // Per qword of VU1 memory: low nibble the lanes written, high nibble
        // the lanes read (DEST order, 0x8 = x).
        uint8_t mem[1024];
        RegSet liveIn;  // read before the program defined it
        RegSet written; // the program's value has to be copied out
        RegSet defined; // later reads see the program's own value
        uint16_t lastViWrite = 0u; // VI the last pair wrote; an opening branch reads its old value
        uint32_t qRem = 0u;        // cycles until an in-flight Q lands
        uint32_t flagRem = 0u;     // cycles until in-flight MAC/status land
        uint32_t pRem = 0u;        // cycles until an in-flight P lands
        uint32_t clips = 0u;       // CLIPs so far; the clip flag keeps the last four
        bool fmacFlags = false;    // an FMAC set status Z/S/U/O (and sticky)
        bool divStatus = false;    // a DIV set status D/I (and sticky)
        bool statusExact = false;  // status was read or set some other way: it must match
        // Diagnostics (PS2X_VU_SPEC_STATS): pc where each slot became live-in
        // (bit 31: interpreted pair).
        bool explain = false;
        uint32_t why[kSlots];

        void reset()
        {
            std::memset(mem, 0, sizeof(mem));
            liveIn = {};
            written = {};
            defined = {};
            lastViWrite = 0u;
            qRem = 0u;
            flagRem = 0u;
            pRem = 0u;
            clips = 0u;
            fmacFlags = false;
            divStatus = false;
            statusExact = false;
            if (explain)
                std::memset(why, 0xFF, sizeof(why));
        }

        // Live-in for the slots in `slots` not defined yet.
        void readSet(const RegSet &slots, uint32_t pc)
        {
            for (uint32_t k = 0u; k < 3u; ++k)
            {
                const uint64_t fresh = slots.w[k] & ~defined.w[k] & ~liveIn.w[k];
                liveIn.w[k] |= fresh;
                if (explain)
                {
                    for (uint64_t bits = fresh; bits != 0u; bits &= bits - 1u)
                        why[k * 64u + static_cast<uint32_t>(std::countr_zero(bits))] = pc;
                }
            }
        }

        void read(uint32_t slot, uint32_t pc = 0x80000000u)
        {
            if (defined.has(slot) || liveIn.has(slot))
                return;
            liveIn.set(slot);
            if (explain)
                why[slot] = pc;
        }

        void write(uint32_t slot)
        {
            written.set(slot);
            defined.set(slot);
        }

        // Lanes the program wrote itself first are not reads of the state it started with.
        void readMem(uint32_t byteAddr, uint8_t lanes)
        {
            uint8_t &bits = mem[(byteAddr >> 4) & 1023u];
            bits |= static_cast<uint8_t>((lanes & ~bits & 0xFu) << 4);
        }
        void writeMem(uint32_t byteAddr, uint8_t lanes) { mem[(byteAddr >> 4) & 1023u] |= static_cast<uint8_t>(lanes & 0xFu); }

        // A result for `slot` lands in `cycles`. The first one to land makes
        // the program's own value visible, so a countdown already running stays.
        void pend(uint32_t &rem, uint32_t slot, uint32_t cycles)
        {
            if (defined.has(slot) || cycles == 0u)
                return;
            rem = rem == 0u ? cycles : (cycles < rem ? cycles : rem);
        }

        // A pair or block took `cycles`: results in flight may have landed.
        void elapse(uint32_t cycles)
        {
            const auto land = [&](uint32_t &rem, uint32_t slot)
            {
                if (rem == 0u)
                    return;
                if (rem <= cycles)
                {
                    rem = 0u;
                    defined.set(slot);
                }
                else
                    rem -= cycles;
            };
            land(qRem, kQ);
            land(flagRem, kMac);
            land(pRem, kP);
        }
    };

    // Set while a tracked program runs on this thread.
    extern thread_local Track *t_track;
    // The JIT emits memory marks into code compiled on this thread (each
    // thread has its own code cache).
    extern thread_local bool t_trackingThread;
    // A speculative run: it may start from a mispredicted PC, so a reserved
    // instruction just stops it without a report.
    extern thread_local bool t_speculative;
    extern thread_local bool t_reserved; // the speculative run hit one

    // Where generated code marks memory: the program's track, or scratch.
    uint8_t *memBits();
}
