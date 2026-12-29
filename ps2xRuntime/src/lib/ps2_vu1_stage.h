#pragma once

// VIF1 -> VU1 pipeline (PS2X_ASYNC_XFER with PS2X_VU_THREAD, on by default).
//
// The transfer worker decodes VIF1 commands and converts UNPACK data, but
// everything that touches VU1 memory, runs VU1 or reaches the GIF arbiter is
// recorded here instead and replayed in the same order by the VU1 stage
// thread. The stage therefore sees exactly the serial sequence of effects,
// while the worker decodes the next batches.

#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <vector>

class GS;
class PS2Memory;
class VU1Interpreter;

namespace vu1stage
{
    enum Op : uint8_t
    {
        kWrites = 1,   // UNPACK results: Write records
        kMpg = 2,      // u32 dest, code bytes
        kMscal = 3,    // u32 pc, top, itop
        kMscnt = 4,    // u32 top, itop
        kGif = 5,      // u8 path, drainImmediately, directHl, pad; packet bytes
        kMskPath3 = 6, // u8 masked
        kDrain = 7,    // GIF arbiter drain at the end of a transfer batch
    };

    // Consecutive qwords written by UNPACK with the same byte mask: this
    // header, then count * 16 data bytes. Bytes outside byteMask keep what VU
    // memory holds when the stage applies it (write-protected lanes).
    struct WriteRun
    {
        uint16_t qword;
        uint16_t count;
        uint16_t byteMask;
        uint16_t pad;
    };

    // Calls fn(firstQword, count, byteMask, data) for each run in a kWrites payload.
    template <typename Fn>
    void forEachWriteRun(const uint8_t *payload, uint32_t size, Fn &&fn)
    {
        for (uint32_t i = 0u; i + sizeof(WriteRun) <= size;)
        {
            WriteRun run;
            std::memcpy(&run, payload + i, sizeof(run));
            i += sizeof(run);
            const uint32_t bytes = static_cast<uint32_t>(run.count) * 16u;
            if (bytes > size - i)
                return;
            fn(static_cast<uint32_t>(run.qword), static_cast<uint32_t>(run.count), run.byteMask, payload + i);
            i += bytes;
        }
    }

    struct Ops
    {
        std::vector<uint8_t> bytes;
        uint32_t programs = 0u; // MSCAL/MSCNT recorded, to pace hand-over
        size_t openWrites = SIZE_MAX;
        size_t openRun = SIZE_MAX;

        void clear()
        {
            bytes.clear();
            programs = 0u;
            openWrites = SIZE_MAX;
            openRun = SIZE_MAX;
        }

        bool empty() const { return bytes.empty(); }

        // Each op is {u8 op, 3 pad, u32 payload bytes} then the payload.
        size_t begin(uint8_t op)
        {
            closeWrites();
            const size_t at = bytes.size();
            bytes.resize(at + 8u);
            bytes[at] = op;
            return at;
        }

        void end(size_t at)
        {
            const uint32_t size = static_cast<uint32_t>(bytes.size() - at - 8u);
            std::memcpy(bytes.data() + at + 4u, &size, 4u);
        }

        void append(const void *data, size_t size)
        {
            if (size == 0u)
                return;
            const auto *from = static_cast<const uint8_t *>(data);
            bytes.insert(bytes.end(), from, from + size);
        }

        void put(uint8_t op, const void *payload, size_t size)
        {
            const size_t at = begin(op);
            append(payload, size);
            end(at);
        }

        // Consecutive UNPACK writes share one op, and consecutive qwords with
        // the same mask one run.
        void write(uint32_t qword, uint16_t byteMask, const uint8_t *data16)
        {
            const uint16_t q = static_cast<uint16_t>(qword);
            if (openRun != SIZE_MAX)
            {
                WriteRun run;
                std::memcpy(&run, bytes.data() + openRun, sizeof(run));
                if (run.byteMask == byteMask && static_cast<uint16_t>(run.qword + run.count) == q && run.count != 0xFFFFu)
                {
                    ++run.count;
                    std::memcpy(bytes.data() + openRun, &run, sizeof(run));
                    append(data16, 16u);
                    return;
                }
            }
            if (openWrites == SIZE_MAX)
            {
                openWrites = bytes.size();
                bytes.resize(openWrites + 8u);
                bytes[openWrites] = kWrites;
            }
            openRun = bytes.size();
            const WriteRun run{q, 1u, byteMask, 0u};
            append(&run, sizeof(run));
            append(data16, 16u);
        }

        // Room for `count` consecutive qwords with one mask, to be filled in
        // by the caller: the same record as that many write() calls.
        uint8_t *writeRun(uint32_t qword, uint32_t count, uint16_t byteMask)
        {
            const uint16_t q = static_cast<uint16_t>(qword);
            bool joined = false;
            if (openRun != SIZE_MAX)
            {
                WriteRun run;
                std::memcpy(&run, bytes.data() + openRun, sizeof(run));
                if (run.byteMask == byteMask && static_cast<uint16_t>(run.qword + run.count) == q &&
                    run.count + count <= 0xFFFFu)
                {
                    run.count = static_cast<uint16_t>(run.count + count);
                    std::memcpy(bytes.data() + openRun, &run, sizeof(run));
                    joined = true;
                }
            }
            if (!joined)
            {
                if (openWrites == SIZE_MAX)
                {
                    openWrites = bytes.size();
                    bytes.resize(openWrites + 8u);
                    bytes[openWrites] = kWrites;
                }
                openRun = bytes.size();
                const WriteRun run{q, static_cast<uint16_t>(count), byteMask, 0u};
                append(&run, sizeof(run));
            }
            const size_t at = bytes.size();
            bytes.resize(at + static_cast<size_t>(count) * 16u);
            return bytes.data() + at;
        }

        void closeWrites()
        {
            if (openWrites == SIZE_MAX)
                return;
            const size_t at = openWrites;
            openWrites = SIZE_MAX;
            openRun = SIZE_MAX;
            end(at);
        }
    };

    // Set on the transfer worker while it records for the stage; null means
    // effects happen directly (EE thread, the stage itself, or serial mode).
    extern thread_local Ops *t_record;

    // Hands what has been recorded so far to the stage when enough programs
    // have piled up (worker only).
    void noteProgram();

    // What the stage needs to run VU1 programs itself (set by PS2Runtime).
    struct Host
    {
        VU1Interpreter *vu1 = nullptr; // the committed VU1: its state is the real one
        GS *gs = nullptr;
        std::function<bool()> haltBitsEnabled; // FBRST D/T bits: such programs run serially
        std::function<void()> programEnded;    // VPU_STAT after a program that ended on its E bit
    };
    void setHost(Host host);

    // PS2X_VU_SPEC: worker threads for speculative VU1 (0 = replay serially).
    unsigned speculationWorkers();

    // The VU1 stage with speculative parallel VU1 (ps2_vu1_spec.cpp). Owns
    // the stage thread and its workers.
    class Speculator
    {
    public:
        // Applies one recorded op in order (the serial stage's replay).
        using Replay = std::function<void(uint8_t op, const uint8_t *payload, uint32_t size)>;
        // A job is fully committed (stage thread).
        using Finished = std::function<void(Ops &&ops)>;
        // Runs first on every thread the speculator starts.
        using ThreadInit = std::function<void()>;

        Speculator(PS2Memory &memory, Replay replay, Finished finished, ThreadInit threadInit, unsigned workers);
        ~Speculator();

        void push(Ops &&ops);

    private:
        class Impl;
        std::unique_ptr<Impl> m_impl;
    };
}

namespace vu1dep
{
    // VIF writes a qword: later programs read VIF data, not a program's.
    void vifWrite(uint32_t qword);
}
