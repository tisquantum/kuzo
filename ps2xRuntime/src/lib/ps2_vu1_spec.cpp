// Speculative parallel VU1 (PS2X_VU_SPEC=<workers>, default 0 = off; needs
// the VU1 stage). Commits are exact (PS2X_VU_SPEC_VERIFY finds no
// mismatches), but in Kri it is still slower than the serial stage: the
// stage spends about as long snapshotting, binding and committing a program
// as running it, and about a quarter of programs read what the program
// before them produced and are run again serially.
//
// Tuning switches: PS2X_VU_SPEC_WAIT=0 (no holding back programs that
// conflicted), PS2X_VU_SPEC_TARGET=<n> (tasks kept queued for the workers),
// PS2X_VU_SPEC_FWDMEM=0 (no forwarding of finished runs' memory writes),
// PS2X_VU_SPEC_DUMP=<hex pc> (stats also dump VU1 code there).
//
// The VU1 stage replays the recorded VIF1 effects in order. Here a lookahead
// walks the same stream ahead of the commit point. For every MSCAL it copies
// VU memory as the VIF has left it so far (the lookahead image) together with
// the committed registers, and a worker runs the program on that copy while
// the programs ahead of it are still running. The run is tracked
// (vu/ps2_vu1_spec.h): what it read from the state it started with, what it
// wrote, and the GS packets it kicked.
//
// The commit point then reaches the program with the real state of every
// program before it. If everything the run read still has the value it read,
// the run is exactly what a serial run would have done: its writes, register
// results and packets are applied. Otherwise the stage runs it again, serially.
// Programs that keep conflicting go straight to the serial path.
//
// MPG and MSCNT stop the lookahead until the commit point has passed them.
// PS2X_VU_SPEC_VERIFY=1 also runs every committed program serially on a copy
// and compares; PS2X_VU_SPEC_STATS=1 prints how programs were committed.

#include "ps2_vu1_stage.h"

#include "runtime/ps2_memory.h"
#include "runtime/ps2_vu1.h"
#include "vu/ps2_vu1_spec.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <immintrin.h>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace vu1stage
{
    namespace
    {
        constexpr uint32_t kDataSize = PS2_VU1_DATA_SIZE;
        constexpr uint32_t kQwords = kDataSize / 16u;
        constexpr uint32_t kMaxTasks = 32u;
        constexpr uint32_t kMaxCycles = 65536u;
        // Programs this short run in the lookahead itself, so the programs
        // after them start from their registers (matrix setup and the like).
        constexpr uint32_t kInlineCycles = 256u;

        std::mutex g_hostMutex;
        Host g_host;

        bool envFlag(const char *name)
        {
            const char *value = std::getenv(name);
            return value && value[0] == '1';
        }

        enum TaskState : uint8_t
        {
            kQueued,
            kRunning,
            kDone,
            kSerial, // the stage runs it when it gets there
            kPending, // has its memory snapshot; registers are bound when a worker is free
        };

        struct Task
        {
            uint64_t seq = 0u;
            uint32_t args[3]{}; // pc, top, itop
            std::atomic<uint8_t> state{kQueued};
            bool ok = false;
            bool waited = false; // held back for a program ahead of it (stats)
            // MSCNT: starts where the program before it stopped. args[0] is
            // that PC as predicted when the task is bound.
            bool cont = false;
            uint32_t cycles = 0u;
            uint32_t budget = kMaxCycles;
            VU1State in{};
            VU1State out{};
            vu1spec::Track track;
            Ops gif;
            alignas(64) uint8_t snap[kDataSize];
            alignas(64) uint8_t work[kDataSize];
        };

        uint32_t &slotRef(VU1State &state, uint32_t slot)
        {
            using namespace vu1spec;
            if (slot < kAcc)
                return reinterpret_cast<uint32_t &>(state.vf[slot >> 2][slot & 3u]);
            if (slot < kVi)
                return reinterpret_cast<uint32_t &>(state.acc[slot - kAcc]);
            if (slot < kQ)
                return reinterpret_cast<uint32_t &>(state.vi[slot - kVi]);
            switch (slot)
            {
            case kQ:
                return reinterpret_cast<uint32_t &>(state.q);
            case kI:
                return reinterpret_cast<uint32_t &>(state.i);
            case kP:
                return reinterpret_cast<uint32_t &>(state.p);
            case kR:
                return state.r;
            case kMac:
                return state.mac;
            default:
                return state.clip;
            }
        }

        uint32_t slotBits(const VU1State &state, uint32_t slot)
        {
            return slotRef(const_cast<VU1State &>(state), slot);
        }

        template <typename Fn>
        void forEachSlot(const vu1spec::RegSet &set, Fn &&fn)
        {
            for (uint32_t k = 0u; k < 3u; ++k)
            {
                for (uint64_t bits = set.w[k]; bits != 0u; bits &= bits - 1u)
                {
                    const uint32_t slot = k * 64u + static_cast<uint32_t>(std::countr_zero(bits));
                    if (slot < vu1spec::kSlots)
                        fn(slot);
                }
            }
        }

        // Visits qwords whose track byte has any of `mask`.
        template <typename Fn>
        void forEachQword(const uint8_t *mem, uint8_t mask, Fn &&fn)
        {
            const uint64_t wide = 0x0101010101010101ull * mask;
            for (uint32_t base = 0u; base < kQwords; base += 8u)
            {
                uint64_t word = 0u;
                std::memcpy(&word, mem + base, 8u);
                if ((word & wide) == 0u)
                    continue;
                for (uint32_t i = 0u; i < 8u; ++i)
                {
                    const uint8_t bits = static_cast<uint8_t>(mem[base + i] & mask);
                    if (bits != 0u)
                        fn(base + i, bits);
                }
            }
        }
    }

    void setHost(Host host)
    {
        std::lock_guard<std::mutex> lock(g_hostMutex);
        g_host = std::move(host);
    }

    unsigned speculationWorkers()
    {
        static const unsigned workers = []()
        {
            const char *value = std::getenv("PS2X_VU_SPEC");
            // Off by default: in Kri it is slower than the serial stage so
            // far (see the header comment).
            if (value == nullptr || value[0] == '\0')
                return 0u;
            return static_cast<unsigned>(std::max(0, std::atoi(value)));
        }();
        return workers;
    }

    class Speculator::Impl
    {
    public:
        Impl(PS2Memory &memory, Replay replay, Finished finished, ThreadInit threadInit, unsigned workers)
            : m_memory(memory), m_replay(std::move(replay)), m_finished(std::move(finished)),
              m_threadInit(std::move(threadInit)), m_verify(envFlag("PS2X_VU_SPEC_VERIFY")),
              m_stats(envFlag("PS2X_VU_SPEC_STATS"))
        {
            m_tasks.resize(kMaxTasks);
            for (auto &task : m_tasks)
            {
                task = std::make_unique<Task>();
                m_free.push_back(task.get());
            }
            m_image.assign(kDataSize, 0u);
            m_lastVif.assign(kQwords, 0u);
            if (m_verify)
            {
                m_verifyVu = std::make_unique<VU1Interpreter>(VU1Interpreter::Unit::VU1);
                m_verifyMem.assign(kDataSize, 0u);
            }
            for (unsigned i = 0u; i < workers; ++i)
                m_workerVu.push_back(std::make_unique<VU1Interpreter>(VU1Interpreter::Unit::VU1));
            m_target = workers + 1u;
            if (const char *value = std::getenv("PS2X_VU_SPEC_TARGET"))
                m_target = static_cast<uint32_t>(std::max(1, std::atoi(value)));
            for (unsigned i = 0u; i < workers; ++i)
                m_workers.emplace_back([this, i] { workerLoop(i); });
            m_stage = std::thread([this] { stageLoop(); });
            std::fprintf(stderr, "[vu1:spec] %u workers%s\n", workers, m_verify ? ", verifying" : "");
        }

        ~Impl()
        {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_stop = true;
            }
            m_stageWake.notify_all();
            m_workWake.notify_all();
            if (m_stage.joinable())
                m_stage.join();
            for (std::thread &worker : m_workers)
            {
                if (worker.joinable())
                    worker.join();
            }
        }

        void push(Ops &&ops)
        {
            bool wake = false;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_incoming.push_back(std::move(ops));
                m_incomingCount.fetch_add(1u, std::memory_order_release);
                wake = m_stageWaiting;
            }
            if (wake)
                m_stageWake.notify_one();
        }

    private:
        PS2Memory &m_memory;
        Replay m_replay;
        Finished m_finished;
        ThreadInit m_threadInit;
        const bool m_verify;
        const bool m_stats;
        Host m_host;

        std::mutex m_mutex;
        std::condition_variable m_stageWake;
        std::condition_variable m_workWake;
        std::deque<Ops> m_incoming;
        std::atomic<uint32_t> m_incomingCount{0u};
        std::deque<Task *> m_queue; // tasks for the workers, oldest first
        bool m_stop = false;
        bool m_stageWaiting = false;
        std::thread m_stage;
        std::vector<std::thread> m_workers;
        std::vector<std::unique_ptr<VU1Interpreter>> m_workerVu;

        // Stage thread only.
        std::vector<std::unique_ptr<Task>> m_tasks;
        std::vector<Task *> m_free;
        std::deque<Task *> m_inflight; // every MSCAL between commit and lookahead, in order
        std::deque<Ops> m_jobs;        // jobs not yet fully committed
        size_t m_commitOff = 0u;       // in m_jobs.front()
        uint64_t m_commitSeq = 0u;     // ops committed so far
        size_t m_lookJob = 0u;
        size_t m_lookOff = 0u;
        uint64_t m_lookSeq = 0u;
        bool m_barrier = false;               // lookahead waits at an MPG/MSCNT
        std::vector<uint8_t> m_image;         // committed memory plus VIF writes up to the lookahead
        std::vector<uint64_t> m_lastVif;      // op seq of the last VIF write to each qword of m_image
        vu1spec::Track m_serialTrack;
        // Registers as the programs in flight are expected to leave them:
        // each one's registers from its last commit (some programs read
        // what the one before left in Q or VF registers).
        struct Outcome
        {
            vu1spec::RegSet written;
            uint32_t values[vu1spec::kSlots]{};
            // What its runs read from the state they started with: only
            // those registers and qwords need forwarding when it is bound.
            vu1spec::RegSet reads;
            uint64_t memReads[kQwords / 64u]{};
            bool readsKnown = false;
            uint64_t memWritten[kQwords / 64u]{}; // last run
            uint32_t endPc = 0u;                   // where its last run stopped
            bool endKnown = false;
            // What its conflicts were on. It is bound only once no program
            // ahead of it that wrote any of these last time is still running.
            vu1spec::RegSet conflictRegs;
            uint64_t conflictMem[kQwords / 64u]{};
            bool conflicted = false;
        };
        // Filled by tryCommit: what did not match.
        vu1spec::RegSet m_badRegs;
        uint64_t m_badMem[kQwords / 64u]{};
        std::unordered_map<uint32_t, Outcome> m_outcomes; // start pc -> last commit
        uint32_t m_pending = 0u;             // kPending tasks in m_inflight
        bool m_lastEnded = true;             // the last committed program ended on its E bit
        std::atomic<uint64_t> m_doneCount{0u}; // runs the workers have finished
        uint64_t m_feedBlockedAt = ~0ull;      // m_doneCount when feed found only waiting tasks
        std::atomic<uint32_t> m_queued{0u}; // m_queue.size()
        uint32_t m_target = 1u;             // queued tasks kept ready for the workers

        std::unique_ptr<VU1Interpreter> m_inlineVu = std::make_unique<VU1Interpreter>(VU1Interpreter::Unit::VU1);
        std::unordered_map<uint32_t, uint32_t> m_cycles; // start pc -> cycles of its last tracked run
        std::unique_ptr<VU1Interpreter> m_verifyVu;
        std::vector<uint8_t> m_verifyMem;
        Ops m_verifyGif;
        uint64_t m_verifyRuns = 0u;
        uint64_t m_verifyBad = 0u;

        struct Stats
        {
            uint64_t programs = 0u;
            uint64_t committed = 0u;  // speculative runs that held
            uint64_t conflictMem = 0u;
            uint64_t conflictReg = 0u;
            uint64_t conflictStatus = 0u;
            uint64_t unfinished = 0u;
            uint64_t predicted = 0u;  // ran serially without trying
            uint64_t caught = 0u;     // head was still queued: the stage ran it
            uint64_t waits = 0u;      // stage blocked on a running head
            uint64_t lost = 0u;       // no task matched the commit point (a bug)
            uint64_t inlined = 0u;    // short programs the lookahead ran itself
            uint64_t regCause[vu1spec::kSlots]{};
        } m_counts;

        bool headDone() const
        {
            return !m_inflight.empty() && m_inflight.front()->state.load(std::memory_order_acquire) == kDone;
        }

        void stageLoop()
        {
            if (m_threadInit)
                m_threadInit();
            vu1spec::t_trackingThread = true;
            for (;;)
            {
                {
                    std::unique_lock<std::mutex> lock(m_mutex);
                    if (m_jobs.empty() && m_incoming.empty())
                    {
                        m_stageWaiting = true;
                        m_stageWake.wait(lock, [this] { return m_stop || !m_incoming.empty(); });
                        m_stageWaiting = false;
                        if (m_stop && m_incoming.empty())
                            return;
                    }
                    if (m_jobs.empty() && !m_incoming.empty())
                    {
                        // Idle: the EE may have written VU memory directly.
                        std::memcpy(m_image.data(), m_memory.getVU1Data(), kDataSize);
                        std::fill(m_lastVif.begin(), m_lastVif.end(), 0u);
                    }
                    while (!m_incoming.empty())
                    {
                        m_jobs.push_back(std::move(m_incoming.front()));
                        m_incoming.pop_front();
                    }
                    m_incomingCount.store(0u, std::memory_order_relaxed);
                }
                {
                    std::lock_guard<std::mutex> lock(g_hostMutex);
                    if (m_host.vu1 == nullptr)
                        m_host = g_host;
                }
                bool progress = lookahead();
                progress |= feed();
                progress |= commit();
                if (progress)
                    continue;
                // Blocked on the head program: spin briefly, then sleep.
                ++m_counts.waits;
                bool ready = false;
                for (uint32_t spin = 0u; spin < 4000u; ++spin)
                {
                    if (headDone() || wantsFeed() || m_incomingCount.load(std::memory_order_acquire) != 0u)
                    {
                        ready = true;
                        break;
                    }
                    _mm_pause();
                }
                if (ready)
                    continue;
                std::unique_lock<std::mutex> lock(m_mutex);
                m_stageWaiting = true;
                m_stageWake.wait(lock, [this] { return m_stop || !m_incoming.empty() || headDone() || wantsFeed(); });
                m_stageWaiting = false;
                if (m_stop)
                    return;
            }
        }

        void workerLoop(unsigned index)
        {
            if (m_threadInit)
                m_threadInit();
            vu1spec::t_trackingThread = true;
            VU1Interpreter &vu = *m_workerVu[index];
            for (;;)
            {
                Task *task = nullptr;
                {
                    std::unique_lock<std::mutex> lock(m_mutex);
                    m_workWake.wait(lock, [this] { return m_stop || !m_queue.empty(); });
                    if (m_stop)
                        return;
                    task = m_queue.front();
                    m_queue.pop_front();
                    m_queued.fetch_sub(1u, std::memory_order_acq_rel);
                    task->state.store(kRunning, std::memory_order_relaxed);
                }
                runTask(vu, *task);
                bool wake = false;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    task->state.store(kDone, std::memory_order_release);
                    m_doneCount.fetch_add(1u, std::memory_order_release);
                    wake = m_stageWaiting;
                }
                if (wake)
                    m_stageWake.notify_one();
            }
        }

        void runTask(VU1Interpreter &vu, Task &task)
        {
            VU1State &state = vu.state();
            const uint64_t before = state.cycles;
            state = task.in;
            state.dBitEnabled = false;
            state.tBitEnabled = false;
            std::memcpy(task.work, task.snap, kDataSize);
            task.track.explain = m_stats;
            task.track.reset();
            task.gif.clear();
            task.ok = false;
            vu1spec::t_track = &task.track;
            vu1spec::t_speculative = true;
            vu1spec::t_reserved = false;
            t_record = &task.gif;
            try
            {
                // A run far longer than last time probably started from a
                // wrong PC; the serial run will do it.
                const uint32_t budget = task.budget;
                vu.execute(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE, task.work, kDataSize, *m_host.gs, &m_memory,
                           task.args[0], task.args[1], task.args[2], budget);
                task.cycles = static_cast<uint32_t>(std::min<uint64_t>(state.cycles - before, budget));
                task.ok = task.cycles < budget && !state.stoppedByD && !state.stoppedByT && !vu1spec::t_reserved;
            }
            catch (const std::exception &error)
            {
                std::fprintf(stderr, "[vu1:spec] worker: %s\n", error.what());
            }
            t_record = nullptr;
            vu1spec::t_speculative = false;
            vu1spec::t_track = nullptr;
            task.out = state;
        }

        // Registers a program starts from: the committed ones, then what each
        // program ahead of it left (its actual results if it has finished,
        // else its results from last time). Finished programs' memory writes
        // also go into its snapshot where the VIF has not written since.
        void bind(Task &task)
        {
            const auto self = m_outcomes.find(task.args[0] & (PS2_VU1_CODE_SIZE - 1u) & ~7u);
            const Outcome *known = !task.cont && self != m_outcomes.end() && self->second.readsKnown ? &self->second : nullptr;
            vu1spec::RegSet need;
            for (uint32_t k = 0u; k < 3u; ++k)
                need.w[k] = known ? known->reads.w[k] : ~0ull;
            const auto both = [&](const vu1spec::RegSet &set)
            {
                vu1spec::RegSet out;
                for (uint32_t k = 0u; k < 3u; ++k)
                    out.w[k] = set.w[k] & need.w[k];
                return out;
            };
            VU1State regs = m_host.vu1->state();
            uint32_t startPc = regs.pc;
            for (Task *before : m_inflight)
            {
                if (before == &task)
                    break;
                const auto history = m_outcomes.find(before->args[0] & (PS2_VU1_CODE_SIZE - 1u) & ~7u);
                if (before->state.load(std::memory_order_acquire) == kDone && before->ok)
                    startPc = before->out.pc;
                else if (history != m_outcomes.end() && history->second.endKnown)
                    startPc = history->second.endPc;
                if (before->state.load(std::memory_order_acquire) == kDone && before->ok)
                {
                    forEachSlot(both(before->track.written), [&](uint32_t slot) { slotRef(regs, slot) = slotBits(before->out, slot); });
                    regs.status = before->out.status;
                    static const bool forwardMemory = []()
                    {
                        const char *value = std::getenv("PS2X_VU_SPEC_FWDMEM");
                        return !(value && value[0] == '0');
                    }();
                    if (forwardMemory)
                    forEachQword(before->track.mem, 0x0Fu, [&](uint32_t q, uint8_t bits)
                                 {
                                     if (m_lastVif[q] >= before->seq ||
                                         (known && ((known->memReads[q >> 6] >> (q & 63u)) & 1u) == 0u))
                                         return;
                                     for (uint32_t c = 0u; c < 4u; ++c)
                                     {
                                         if ((bits & (0x8u >> c)) != 0u)
                                             std::memcpy(task.snap + q * 16u + c * 4u, before->work + q * 16u + c * 4u, 4u);
                                     }
                                 });
                    continue;
                }
                const auto found = m_outcomes.find(before->args[0] & (PS2_VU1_CODE_SIZE - 1u) & ~7u);
                if (found != m_outcomes.end())
                    forEachSlot(both(found->second.written), [&](uint32_t slot) { slotRef(regs, slot) = found->second.values[slot]; });
            }
            task.in = regs;
            if (task.cont)
                task.args[0] = startPc;
            const auto cycles = m_cycles.find(task.args[0] & (PS2_VU1_CODE_SIZE - 1u) & ~7u);
            task.budget = cycles == m_cycles.end() ? kMaxCycles : std::clamp<uint32_t>(cycles->second * 4u, 4096u, kMaxCycles);
        }

        // Hands pending programs to the workers a few at a time, so each is
        // bound as late as possible.
        bool feed()
        {
            if (m_pending == 0u)
                return false;
            bool any = false;
            bool blocked = false;
            for (Task *task : m_inflight)
            {
                if (task->state.load(std::memory_order_acquire) != kPending)
                    continue;
                if (m_queued.load(std::memory_order_acquire) >= m_target)
                    break;
                if (waitsOnAhead(*task))
                {
                    blocked = true;
                    task->waited = true;
                    continue;
                }
                bind(*task);
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    task->state.store(kQueued, std::memory_order_relaxed);
                    m_queue.push_back(task);
                    m_queued.fetch_add(1u, std::memory_order_acq_rel);
                }
                m_workWake.notify_one();
                --m_pending;
                any = true;
                if (m_pending == 0u)
                    break;
            }
            // Only waiting tasks are left: nothing to do until a run finishes.
            m_feedBlockedAt = !any && blocked ? m_doneCount.load(std::memory_order_acquire) : ~0ull;
            return any;
        }

        // A program that conflicted before waits while a program ahead of it
        // that wrote what it conflicted on is still to finish.
        bool waitsOnAhead(const Task &task) const
        {
            static const bool enabled = []()
            {
                const char *value = std::getenv("PS2X_VU_SPEC_WAIT");
                return !(value && value[0] == '0');
            }();
            const auto self = m_outcomes.find(task.args[0] & (PS2_VU1_CODE_SIZE - 1u) & ~7u);
            if (!enabled || self == m_outcomes.end() || !self->second.conflicted)
                return false;
            const Outcome &mine = self->second;
            for (const Task *before : m_inflight)
            {
                if (before == &task)
                    break;
                if (before->state.load(std::memory_order_acquire) == kDone)
                    continue;
                const auto found = m_outcomes.find(before->args[0] & (PS2_VU1_CODE_SIZE - 1u) & ~7u);
                if (found == m_outcomes.end())
                    continue;
                const Outcome &theirs = found->second;
                for (uint32_t k = 0u; k < 3u; ++k)
                {
                    if ((theirs.written.w[k] & mine.conflictRegs.w[k]) != 0u)
                        return true;
                }
                for (uint32_t k = 0u; k < kQwords / 64u; ++k)
                {
                    if ((theirs.memWritten[k] & mine.conflictMem[k]) != 0u)
                        return true;
                }
            }
            return false;
        }

        bool wantsFeed() const
        {
            return m_pending != 0u && m_queued.load(std::memory_order_acquire) < m_target &&
                   m_doneCount.load(std::memory_order_acquire) != m_feedBlockedAt;
        }

        // Walks ahead of the commit point, starting programs.
        bool lookahead()
        {
            bool progress = false;
            while (!m_barrier && m_lookJob < m_jobs.size())
            {
                const Ops &job = m_jobs[m_lookJob];
                if (m_lookOff + 8u > job.bytes.size())
                {
                    ++m_lookJob;
                    m_lookOff = 0u;
                    continue;
                }
                const uint8_t *at = job.bytes.data() + m_lookOff;
                uint32_t size = 0u;
                std::memcpy(&size, at + 4u, 4u);
                const uint8_t *payload = at + 8u;
                switch (at[0])
                {
                case kWrites:
                    forEachWriteRun(payload, size, [this](uint32_t first, uint32_t count, uint16_t byteMask, const uint8_t *data)
                    {
                        for (uint32_t k = 0u; k < count; ++k)
                        {
                            const uint32_t q = (first + k) & (kQwords - 1u);
                            uint8_t *dst = m_image.data() + q * 16u;
                            const uint8_t *src = data + k * 16u;
                            if (byteMask == 0xFFFFu)
                                std::memcpy(dst, src, 16u);
                            else
                            {
                                for (uint32_t b = 0u; b < 16u; ++b)
                                {
                                    if ((byteMask >> b) & 1u)
                                        dst[b] = src[b];
                                }
                            }
                            m_lastVif[q] = m_lookSeq;
                        }
                    });
                    break;
                case kMscal:
                case kMscnt:
                {
                    if (m_free.empty())
                        return progress;
                    Task *task = m_free.back();
                    m_free.pop_back();
                    task->seq = m_lookSeq;
                    task->cont = at[0] == kMscnt;
                    if (task->cont)
                    {
                        task->args[0] = 0u;
                        std::memcpy(task->args + 1, payload, 2u * sizeof(uint32_t));
                    }
                    else
                        std::memcpy(task->args, payload, sizeof(task->args));
                    const uint32_t pc = task->args[0] & (PS2_VU1_CODE_SIZE - 1u) & ~7u;
                    m_inflight.push_back(task);
                    if (m_host.vu1 == nullptr)
                    {
                        task->state.store(kSerial, std::memory_order_relaxed);
                        break;
                    }
                    std::memcpy(task->snap, m_image.data(), kDataSize);
                    task->waited = false;
                    if (const auto known = m_cycles.find(pc);
                        task->cont || known == m_cycles.end() || known->second > kInlineCycles)
                    {
                        task->state.store(kPending, std::memory_order_relaxed);
                        ++m_pending;
                        break;
                    }
                    {
                        bind(*task);
                        runTask(*m_inlineVu, *task);
                        task->state.store(kDone, std::memory_order_relaxed);
                        ++m_counts.inlined;
                        if (task->ok)
                        {
                            forEachQword(task->track.mem, 0x0Fu, [&](uint32_t q, uint8_t bits)
                                         {
                                             for (uint32_t c = 0u; c < 4u; ++c)
                                             {
                                                 if ((bits & (0x8u >> c)) != 0u)
                                                     std::memcpy(m_image.data() + q * 16u + c * 4u, task->work + q * 16u + c * 4u, 4u);
                                             }
                                         });
                        }
                        break;
                    }
                }
                case kMpg:
                    m_barrier = true;
                    return progress;
                default:
                    break;
                }
                m_lookOff += 8u + size;
                ++m_lookSeq;
                progress = true;
            }
            return progress;
        }

        bool commit()
        {
            bool progress = false;
            while (!m_jobs.empty())
            {
                Ops &job = m_jobs.front();
                if (m_commitOff + 8u > job.bytes.size())
                {
                    Ops done = std::move(job);
                    m_jobs.pop_front();
                    m_commitOff = 0u;
                    if (m_lookJob > 0u)
                        --m_lookJob;
                    else
                        m_lookOff = 0u;
                    m_finished(std::move(done));
                    progress = true;
                    continue;
                }
                const uint8_t *at = job.bytes.data() + m_commitOff;
                const uint8_t op = at[0];
                uint32_t size = 0u;
                std::memcpy(&size, at + 4u, 4u);
                const uint8_t *payload = at + 8u;
                if (op == kMscal || op == kMscnt)
                {
                    if (!commitProgram(op, payload, size))
                        return progress;
                }
                else
                {
                    try
                    {
                        m_replay(op, payload, size);
                    }
                    catch (const std::exception &error)
                    {
                        std::fprintf(stderr, "[vu1:spec] replay: %s\n", error.what());
                    }
                }
                m_commitOff += 8u + size;
                ++m_commitSeq;
                progress = true;
                if (op == kMpg)
                {
                    // The lookahead stopped here, so nothing is in flight.
                    std::memcpy(m_image.data(), m_memory.getVU1Data(), kDataSize);
                    std::fill(m_lastVif.begin(), m_lastVif.end(), 0u);
                    m_lookJob = 0u;
                    m_lookOff = m_commitOff;
                    m_lookSeq = m_commitSeq;
                    m_barrier = false;
                    // The lookahead has to start the programs after it first.
                    return progress;
                }
            }
            return progress;
        }

        // Commits the MSCAL at the commit point. False while its run is still going.
        bool commitProgram(uint8_t op, const uint8_t *payload, uint32_t size)
        {
            Task *task = m_inflight.empty() ? nullptr : m_inflight.front();
            if (task == nullptr || task->seq != m_commitSeq)
            {
                // The lookahead has not reached it yet.
                if (m_commitSeq >= m_lookSeq)
                    return false;
                ++m_counts.lost;
                runSerial(op, payload, size, nullptr);
                printStats();
                return true;
            }
            uint8_t state = task->state.load(std::memory_order_acquire);
            if (state == kQueued)
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                state = task->state.load(std::memory_order_acquire);
                if (state == kQueued)
                {
                    m_queue.erase(std::find(m_queue.begin(), m_queue.end(), task));
                    m_queued.fetch_sub(1u, std::memory_order_acq_rel);
                    state = kSerial;
                    ++m_counts.caught;
                }
            }
            if (state == kPending)
            {
                --m_pending;
                state = kSerial;
                ++m_counts.caught;
            }
            if (state == kRunning)
                return false;

            ++m_counts.programs;
            const uint32_t pc = task->args[0] & (PS2_VU1_CODE_SIZE - 1u) & ~7u;
            const vu1spec::Track *track = &m_serialTrack;
            if (state == kDone && task->ok)
                m_cycles[pc] = task->cycles;
            if (state == kSerial)
                runSerial(op, payload, size, task);
            else if (tryCommit(*task))
            {
                ++m_counts.committed;
                track = &task->track;
            }
            else
            {
                if (task->ok)
                {
                    Outcome &outcome = m_outcomes[pc];
                    for (uint32_t k = 0u; k < 3u; ++k)
                        outcome.conflictRegs.w[k] |= m_badRegs.w[k];
                    for (uint32_t k = 0u; k < kQwords / 64u; ++k)
                        outcome.conflictMem[k] |= m_badMem[k];
                    outcome.conflicted = true;
                }
                runSerial(op, payload, size, task);
            }
            if (task->waited)
                ++m_counts.predicted;
            if (m_host.vu1 != nullptr)
            {
                Outcome &outcome = m_outcomes[pc];
                outcome.written = track->written;
                std::memset(outcome.memWritten, 0, sizeof(outcome.memWritten));
                forEachQword(track->mem, 0x0Fu, [&](uint32_t q, uint8_t) { outcome.memWritten[q >> 6] |= 1ull << (q & 63u); });
                const VU1State &real = m_host.vu1->state();
                forEachSlot(track->written, [&](uint32_t slot) { outcome.values[slot] = slotBits(real, slot); });
                for (uint32_t k = 0u; k < 3u; ++k)
                    outcome.reads.w[k] |= track->liveIn.w[k];
                forEachQword(track->mem, 0xF0u, [&](uint32_t q, uint8_t) { outcome.memReads[q >> 6] |= 1ull << (q & 63u); });
                outcome.readsKnown = true;
                outcome.endPc = real.pc;
                outcome.endKnown = true;
            }
            m_inflight.pop_front();
            m_free.push_back(task);
            printStats();
            return true;
        }

        void runSerial(uint8_t op, const uint8_t *payload, uint32_t size, Task *task)
        {
            m_serialTrack.reset();
            vu1spec::t_track = &m_serialTrack;
            const uint64_t before = m_host.vu1 ? m_host.vu1->state().cycles : 0u;
            try
            {
                m_replay(op, payload, size);
            }
            catch (const std::exception &error)
            {
                std::fprintf(stderr, "[vu1:spec] serial: %s\n", error.what());
            }
            vu1spec::t_track = nullptr;
            if (m_host.vu1)
            {
                const VU1State &state = m_host.vu1->state();
                m_lastEnded = state.cycles - before < kMaxCycles && !state.stoppedByD && !state.stoppedByT;
            }
            propagate(m_serialTrack, task ? task->seq : m_commitSeq);
        }

        // Committed writes reach the lookahead image unless the VIF has
        // written the qword again since.
        void propagate(const vu1spec::Track &track, uint64_t seq)
        {
            const uint8_t *real = m_memory.getVU1Data();
            forEachQword(track.mem, 0x0Fu, [&](uint32_t q, uint8_t)
                         {
                             if (m_lastVif[q] <= seq)
                                 std::memcpy(m_image.data() + q * 16u, real + q * 16u, 16u);
                         });
        }

        bool tryCommit(Task &task)
        {
            using namespace vu1spec;
            if (!task.ok)
            {
                ++m_counts.unfinished;
                return false;
            }
            if (m_host.haltBitsEnabled && m_host.haltBitsEnabled())
                return false;
            VU1State &real = m_host.vu1->state();
            uint8_t *mem = m_memory.getVU1Data();
            const Track &track = task.track;
            if (task.cont && (!m_lastEnded || real.pc != task.args[0]))
            {
                ++m_counts.conflictReg;
                return false;
            }

            m_badRegs = {};
            std::memset(m_badMem, 0, sizeof(m_badMem));
            bool memOk = true;
            forEachQword(track.mem, 0xF0u, [&](uint32_t q, uint8_t bits)
                         {
                             for (uint32_t c = 0u; c < 4u; ++c)
                             {
                                 if (((bits >> 4) & (0x8u >> c)) != 0u &&
                                     std::memcmp(task.snap + q * 16u + c * 4u, mem + q * 16u + c * 4u, 4u) != 0)
                                 {
                                     memOk = false;
                                     m_badMem[q >> 6] |= 1ull << (q & 63u);
                                     return;
                                 }
                             }
                         });
            if (!memOk)
            {
                ++m_counts.conflictMem;
                return false;
            }
            bool regOk = true;
            forEachSlot(track.liveIn, [&](uint32_t slot)
                        {
                            if (slotBits(task.in, slot) != slotBits(real, slot))
                            {
                                if (!regOk)
                                {
                                    m_badRegs.set(slot);
                                    return;
                                }
                                regOk = false;
                                m_badRegs.set(slot);
                                ++m_counts.regCause[slot];
                                if (m_stats)
                                    ++m_why[(static_cast<uint64_t>(task.args[0] & 0xFFFFu) << 48) |
                                            (static_cast<uint64_t>(slot) << 32) | track.why[slot]];
                            }
                        });
            if (!regOk)
            {
                ++m_counts.conflictReg;
                return false;
            }
            // Sticky bits only accumulate, so the run's sticky bits are the
            // real ones plus what it added, unless something cleared them.
            const bool statusOk = track.statusExact ? task.in.status == real.status
                                                    : (task.in.status & 0xFC0u & ~real.status) == 0u;
            if (!statusOk)
            {
                ++m_counts.conflictStatus;
                return false;
            }

            if (m_verify)
                verifyBegin(task);

            forEachQword(track.mem, 0x0Fu, [&](uint32_t q, uint8_t bits)
                         {
                             for (uint32_t c = 0u; c < 4u; ++c)
                             {
                                 if ((bits & (0x8u >> c)) != 0u)
                                     std::memcpy(mem + q * 16u + c * 4u, task.work + q * 16u + c * 4u, 4u);
                             }
                         });
            forEachSlot(track.written, [&](uint32_t slot) { slotRef(real, slot) = slotBits(task.out, slot); });
            if (track.statusExact)
                real.status = task.out.status;
            else
            {
                const uint32_t zsuo = track.fmacFlags ? (task.out.status & 0xFu) : (real.status & 0xFu);
                const uint32_t di = track.divStatus ? (task.out.status & 0x30u) : (real.status & 0x30u);
                real.status = zsuo | di | ((real.status | task.out.status) & 0xFC0u);
            }
            real.pc = task.out.pc;
            m_lastEnded = true;
            real.top = task.out.top;
            real.itop = task.out.itop;
            real.ebit = task.out.ebit;
            real.haltAfterDelaySlot = task.out.haltAfterDelaySlot;
            real.stoppedByD = false;
            real.stoppedByT = false;
            real.branchPending = task.out.branchPending;
            real.branchTarget = task.out.branchTarget;
            real.branchDelay = task.out.branchDelay;

            replayOps(task.gif);
            if (m_host.programEnded)
                m_host.programEnded();
            propagate(track, task.seq);

            if (m_verify)
                verifyEnd(task);
            return true;
        }

        void replayOps(const Ops &ops)
        {
            const uint8_t *at = ops.bytes.data();
            const uint8_t *const end = at + ops.bytes.size();
            while (at + 8u <= end)
            {
                uint32_t size = 0u;
                std::memcpy(&size, at + 4u, 4u);
                m_replay(at[0], at + 8u, size);
                at += 8u + size;
            }
        }

        // PS2X_VU_SPEC_VERIFY: the serial run on the state before the commit.
        void verifyBegin(const Task &task)
        {
            VU1State &state = m_verifyVu->state();
            state = m_host.vu1->state();
            state.dBitEnabled = false;
            state.tBitEnabled = false;
            std::memcpy(m_verifyMem.data(), m_memory.getVU1Data(), kDataSize);
            m_verifyGif.clear();
            t_record = &m_verifyGif;
            m_verifyVu->execute(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE, m_verifyMem.data(), kDataSize, *m_host.gs,
                                &m_memory, task.args[0], task.args[1], task.args[2], kMaxCycles);
            t_record = nullptr;
        }

        void verifyEnd(const Task &task)
        {
            ++m_verifyRuns;
            const VU1State &want = m_verifyVu->state();
            VU1State &got = m_host.vu1->state();
            char why[256] = {};
            const uint8_t *mem = m_memory.getVU1Data();
            for (uint32_t q = 0u; q < kQwords && why[0] == '\0'; ++q)
            {
                if (std::memcmp(mem + q * 16u, m_verifyMem.data() + q * 16u, 16u) != 0)
                    std::snprintf(why, sizeof(why), "memory qword 0x%03x (track %02x)", q, task.track.mem[q]);
            }
            for (uint32_t slot = 0u; slot < vu1spec::kSlots && why[0] == '\0'; ++slot)
            {
                if ((slot & 3u) == 0u && slot < 4u)
                    continue; // vf0
                if (slot == vu1spec::kVi)
                    continue; // vi0
                if (slotBits(want, slot) != slotBits(got, slot))
                    std::snprintf(why, sizeof(why), "slot %u: want %08x got %08x (in %08x, liveIn %d written %d)", slot,
                                  slotBits(want, slot), slotBits(got, slot), slotBits(task.in, slot),
                                  task.track.liveIn.has(slot) ? 1 : 0, task.track.written.has(slot) ? 1 : 0);
            }
            if (why[0] == '\0' && want.status != got.status)
                std::snprintf(why, sizeof(why), "status: want %03x got %03x (in %03x)", want.status, got.status, task.in.status);
            if (why[0] == '\0' && want.pc != got.pc)
                std::snprintf(why, sizeof(why), "pc: want %x got %x", want.pc, got.pc);
            if (why[0] == '\0' && m_verifyGif.bytes != task.gif.bytes)
                std::snprintf(why, sizeof(why), "gif packets differ (%zu vs %zu bytes)", m_verifyGif.bytes.size(),
                              task.gif.bytes.size());
            if (why[0] != '\0')
            {
                ++m_verifyBad;
                if (m_verifyBad <= 20u)
                    std::fprintf(stderr, "[vu1:spec] verify mismatch, program pc 0x%x: %s\n", task.args[0], why);
            }
            if ((m_verifyRuns % 20000u) == 0u)
                std::fprintf(stderr, "[vu1:spec] verify: %llu runs, %llu mismatches\n",
                             static_cast<unsigned long long>(m_verifyRuns), static_cast<unsigned long long>(m_verifyBad));
        }

        void printStats()
        {
            if (!m_stats || ((m_counts.programs + m_counts.lost) % 50000u) != 0u)
                return;
            const double total = static_cast<double>(std::max<uint64_t>(m_counts.programs, 1u));
            std::fprintf(stderr,
                         "[vu1:spec] %llu programs: committed %.1f%%, conflicts mem %.1f%% reg %.1f%% status %.1f%%, "
                         "unfinished %.1f%%, predicted serial %.1f%%, caught queued %.1f%%, inlined %.1f%%, stage waits %llu, lost %llu\n",
                         static_cast<unsigned long long>(m_counts.programs), 100.0 * m_counts.committed / total,
                         100.0 * m_counts.conflictMem / total, 100.0 * m_counts.conflictReg / total,
                         100.0 * m_counts.conflictStatus / total, 100.0 * m_counts.unfinished / total,
                         100.0 * m_counts.predicted / total, 100.0 * m_counts.caught / total, 100.0 * m_counts.inlined / total,
                         static_cast<unsigned long long>(m_counts.waits), static_cast<unsigned long long>(m_counts.lost));
            std::vector<std::pair<uint64_t, uint64_t>> why(m_why.begin(), m_why.end());
            std::sort(why.begin(), why.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
            std::fprintf(stderr, "  register conflicts (program:slot:live-in at):");
            for (size_t i = 0u; i < why.size() && i < 10u; ++i)
                std::fprintf(stderr, " %llx:%llu:%llx=%llu", static_cast<unsigned long long>(why[i].first >> 48),
                             static_cast<unsigned long long>((why[i].first >> 32) & 0xFFFFu),
                             static_cast<unsigned long long>(why[i].first & 0xFFFFFFFFu), static_cast<unsigned long long>(why[i].second));
            std::fprintf(stderr, "\n");
            if (const char *dump = std::getenv("PS2X_VU_SPEC_DUMP"))
            {
                const uint32_t from = static_cast<uint32_t>(std::strtoul(dump, nullptr, 16)) & ~7u;
                const uint8_t *code = m_memory.getVU1Code();
                for (uint32_t pc = from; pc < from + 0x300u && pc + 8u <= PS2_VU1_CODE_SIZE; pc += 8u)
                {
                    uint32_t lower = 0u;
                    uint32_t upper = 0u;
                    std::memcpy(&lower, code + pc, 4u);
                    std::memcpy(&upper, code + pc + 4u, 4u);
                    std::fprintf(stderr, "  %04x: %08x %08x\n", pc, upper, lower);
                }
            }
            std::fprintf(stderr, "  register conflicts:");
            for (uint32_t slot = 0u; slot < vu1spec::kSlots; ++slot)
            {
                if (m_counts.regCause[slot] != 0u)
                    std::fprintf(stderr, " %u=%llu", slot, static_cast<unsigned long long>(m_counts.regCause[slot]));
            }
            std::fprintf(stderr, "\n");
        }

        uint32_t m_probe = 0u;
        std::unordered_map<uint64_t, uint64_t> m_why; // (program pc, slot, where it became live-in) -> conflicts
    };

    Speculator::Speculator(PS2Memory &memory, Replay replay, Finished finished, ThreadInit threadInit, unsigned workers)
        : m_impl(std::make_unique<Impl>(memory, std::move(replay), std::move(finished), std::move(threadInit), workers))
    {
    }

    Speculator::~Speculator() = default;

    void Speculator::push(Ops &&ops)
    {
        m_impl->push(std::move(ops));
    }
}
