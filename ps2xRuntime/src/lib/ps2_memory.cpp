#include "runtime/ps2_memory.h"
#include "runtime/ps2_remix.h"
#include "runtime/ps2_address.h"
#include "runtime/gs/gs_frontend.h"
#include "ps2_log.h"
#include "ps2_vu1_stage.h"
#include "ps2_profiler.h"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <thread>
#include <cstdlib>
#include <iterator>
#include <cstring>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace
{
    std::atomic<uint32_t> g_nextVif1Origin{0};
    std::vector<uint32_t> g_vif1Origins;

    thread_local bool t_onTransferWorker = false;
    // GS packets the transfer worker has produced but not yet handed to the
    // GS stage. Handing over once per job, not per XGKICK, keeps the worker
    // from waking the stage thousands of times a frame.
    thread_local bool t_batchGsPackets = false;
    thread_local std::vector<GifArbiterPacket> t_gsLocal;
    constexpr size_t kGsLocalFlush = 256u;
    // Many packets in one buffer: a length in 16 bytes, then the packet. A frame
    // has thousands of small ones, and a vector for each was slow to hand over.
    constexpr GifPathId kGsPackedPath = static_cast<GifPathId>(0xFEu);
    constexpr size_t kGsPackedBytes = 64u * 1024u;
    thread_local size_t t_gsPacked = 0u; // packets in t_gsLocal that came this way
    std::mutex g_gsPackedMutex;
    std::vector<std::vector<uint8_t>> g_gsPackedFree; // used buffers, kept apart from the small ones
    std::function<void(std::vector<GifArbiterPacket> &&)> g_gsStagePush;

    // VIF1 -> VU1 stage (see ps2_vu1_stage.h). PS2X_VU_THREAD=0 keeps VU1 on
    // the transfer worker.
    const bool g_vu1StageEnabled = []()
    {
        const char *value = std::getenv("PS2X_VU_THREAD");
        return !(value != nullptr && value[0] == '0');
    }();
    // Programs recorded before the worker hands them over. Small enough that
    // the stage starts while the worker is still decoding the batch.
    constexpr uint32_t kVu1StagePrograms = 8u;
    constexpr size_t kVu1StageBytes = 512u << 10;
    std::mutex g_vu1StageMutex;
    std::condition_variable g_vu1StageWake;
    std::deque<vu1stage::Ops> g_vu1StageJobs;

    // Buffers of finished DMA chains, for the next chains. A frame's chains
    // are megabytes; growing each from empty copied them twice over and
    // touched fresh pages every time.
    std::mutex g_chainPoolMutex;
    std::vector<std::vector<uint8_t>> g_chainPool;

    // large: the biggest one (render chains, textures), else the smallest.
    std::vector<uint8_t> takeChainBuffer(bool large)
    {
        std::vector<uint8_t> buffer;
        {
            std::lock_guard<std::mutex> lock(g_chainPoolMutex);
            if (!g_chainPool.empty())
            {
                const auto less = [](const std::vector<uint8_t> &a, const std::vector<uint8_t> &b)
                { return a.capacity() < b.capacity(); };
                const auto best = large ? std::max_element(g_chainPool.begin(), g_chainPool.end(), less)
                                        : std::min_element(g_chainPool.begin(), g_chainPool.end(), less);
                buffer = std::move(*best);
                if (&*best != &g_chainPool.back())
                    *best = std::move(g_chainPool.back());
                g_chainPool.pop_back();
            }
        }
        if (large && buffer.capacity() < (512u << 10))
            buffer.reserve(2u << 20);
        return buffer;
    }

    template <typename Transfers>
    void giveChainBuffers(Transfers &transfers)
    {
        for (auto &transfer : transfers)
        {
            // Small ones cost nothing to allocate; huge ones are not kept.
            const size_t capacity = transfer.chainData.capacity();
            if (capacity < 4096u || capacity > (8u << 20))
                continue;
            transfer.chainData.clear();
            std::lock_guard<std::mutex> lock(g_chainPoolMutex);
            if (g_chainPool.size() < 32u)
            {
                g_chainPool.push_back(std::move(transfer.chainData));
                continue;
            }
            // Full: keep the bigger one.
            const auto smallest = std::min_element(g_chainPool.begin(), g_chainPool.end(),
                                                   [](const std::vector<uint8_t> &a, const std::vector<uint8_t> &b)
                                                   { return a.capacity() < b.capacity(); });
            if (smallest->capacity() < capacity)
                smallest->swap(transfer.chainData);
        }
    }

    // VIF0 chains are a few hundred bytes, run at once on the EE thread, and
    // come by the hundred per frame (collision tests): one buffer of their own.
    std::vector<uint8_t> g_vif0Chain; // EE thread only

    template <typename Transfers>
    void giveVif0Buffers(Transfers &transfers)
    {
        for (auto &transfer : transfers)
        {
            if (transfer.chainData.capacity() <= g_vif0Chain.capacity())
                continue;
            transfer.chainData.clear();
            g_vif0Chain.swap(transfer.chainData);
        }
    }

    // Entries in m_completedDmacCauses: the EE looks for them at every
    // dispatch and nearly always finds none, so it should not take the lock.
    std::atomic<uint32_t> g_completedDmacCount{0u};
    std::vector<vu1stage::Ops> g_vu1StageFree;
    bool g_vu1StageWaiting = false;
    bool g_vu1StageStop = false;
    std::thread g_vu1StageThread;
    // Queues the worker's recorded ops; counts them as outstanding transfers.
    std::function<void(vu1stage::Ops &&)> g_vu1StagePush;
    vu1stage::Ops g_vu1WorkerOps;
    // Speculative parallel VU1 (ps2_vu1_spec.cpp); null when PS2X_VU_SPEC=0.
    std::unique_ptr<vu1stage::Speculator> g_vu1Speculator;

    // The worker's ops go to the stage, and it records into a recycled buffer.
    void handOverVu1Ops()
    {
        vu1stage::Ops &ops = g_vu1WorkerOps;
        ops.closeWrites();
        if (ops.empty())
            return;
        g_vu1StagePush(std::move(ops));
        ops = vu1stage::Ops{};
        std::lock_guard<std::mutex> lock(g_vu1StageMutex);
        if (!g_vu1StageFree.empty())
        {
            ops = std::move(g_vu1StageFree.back());
            g_vu1StageFree.pop_back();
        }
        ops.clear();
    }

    uint32_t takeVif1Origin()
    {
        const uint32_t origin = g_nextVif1Origin.exchange(0, std::memory_order_relaxed);
        g_vif1Origins.push_back(origin);
        return origin;
    }
}

void ps2NoteVif1Origin(uint32_t ra)
{
    g_nextVif1Origin.store(ra, std::memory_order_relaxed);
}

extern int g_gsDirectDraw;
extern int g_gsVifTris;
extern void ps2DumpHierMeshStats(uint32_t bytes);
extern void ps2ResetHierMeshStats();

namespace
{
    inline void inRange(uint32_t offset, size_t bytes, size_t regionSize, const char *op, uint32_t address)
    {
        if (static_cast<uint64_t>(offset) + static_cast<uint64_t>(bytes) > static_cast<uint64_t>(regionSize))
        {
            throw std::runtime_error(std::string(op) + " out-of-bounds at address: 0x" + std::to_string(address));
        }
    }

    template <typename T>
    inline T loadScalar(const uint8_t *base, uint32_t offset, size_t regionSize, const char *op, uint32_t address)
    {
        inRange(offset, sizeof(T), regionSize, op, address);
        T value{};
        std::memcpy(&value, base + offset, sizeof(T));
        return value;
    }

    template <typename T>
    inline void storeScalar(uint8_t *base, uint32_t offset, size_t regionSize, T value, const char *op, uint32_t address)
    {
        inRange(offset, sizeof(T), regionSize, op, address);
        std::memcpy(base + offset, &value, sizeof(T));
    }

    inline bool isGsPrivReg(uint32_t addr)
    {
        return Ps2AddressInRange(addr, PS2_GS_PRIV_REG_BASE, PS2_GS_PRIV_REG_SIZE);
    }

    inline bool isIoRegister(uint32_t addr)
    {
        return Ps2AddressInRange(addr, PS2_IO_BASE, PS2_IO_SIZE);
    }

    inline uint64_t *gsRegPtr(GSRegisters &gs, uint32_t addr)
    {
        // Support both 64-bit base offsets and +4 dword aliases.
        uint32_t off = (addr - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        switch (off)
        {
        case 0x0000:
            return &gs.pmode;
        case 0x0010:
            return &gs.smode1;
        case 0x0020:
            return &gs.smode2;
        case 0x0030:
            return &gs.srfsh;
        case 0x0040:
            return &gs.synch1;
        case 0x0050:
            return &gs.synch2;
        case 0x0060:
            return &gs.syncv;
        case 0x0070:
            return &gs.dispfb1;
        case 0x0080:
            return &gs.display1;
        case 0x0090:
            return &gs.dispfb2;
        case 0x00A0:
            return &gs.display2;
        case 0x00B0:
            return &gs.extbuf;
        case 0x00C0:
            return &gs.extdata;
        case 0x00D0:
            return &gs.extwrite;
        case 0x00E0:
            return &gs.bgcolor;
        // CSR (offset 0x1000) is intentionally not handled here: it is
        // std::atomic<uint64_t> and no longer converts to uint64_t*. Callers must
        // check for offset 0x1000 themselves and go through writeCsrHalf/
        // writeCsrFull/gs.csr.load() instead of gsRegPtr().
        case 0x1010:
            return &gs.imr;
        case 0x1040:
            return &gs.busdir;
        case 0x1080:
            return &gs.siglblid;
        default:
            return nullptr;
        }
    }

    constexpr uint32_t kGsCsrRegOffset = 0x1000u;

    // Atomically apply a 32-bit write to one half (off=0 low dword, off=4 high
    // dword) of the GS CSR register. Bits 0..1 of the low dword (SIGNAL/FINISH) are
    // write-one-to-clear; everything else is a plain merge. Uses compare_exchange
    // so the whole read-modify-write is a single atomic step -- this register is
    // also touched by the vsync worker (FIELD bit) and the GIF (SIGNAL/FINISH) on
    // other threads, so a load-then-store here would race with them.
    inline void writeCsrHalf(std::atomic<uint64_t> &csr, uint32_t off, uint32_t value)
    {
        constexpr uint32_t kW1cMask = 0x3u;
        uint64_t expected = csr.load();
        uint64_t desired;
        do
        {
            if (off == 0u)
            {
                uint32_t oldLow = static_cast<uint32_t>(expected & 0xFFFFFFFFull);
                uint32_t mergedLow = (oldLow & kW1cMask) | (value & ~kW1cMask);
                desired = (expected & 0xFFFFFFFF00000000ull) | static_cast<uint64_t>(mergedLow);
                desired &= ~static_cast<uint64_t>(value & kW1cMask);
            }
            else
            {
                uint64_t mask = 0xFFFFFFFFull << (off * 8u);
                desired = (expected & ~mask) | (static_cast<uint64_t>(value) << (off * 8u));
            }
        } while (!csr.compare_exchange_weak(expected, desired));
    }

    // Same as writeCsrHalf but for a full 64-bit CSR write (bits 0..1 are still
    // write-one-to-clear against the current value).
    inline void writeCsrFull(std::atomic<uint64_t> &csr, uint64_t value)
    {
        constexpr uint64_t kW1cMask = 0x3ull;
        uint64_t expected = csr.load();
        uint64_t desired;
        do
        {
            desired = (expected & kW1cMask) | (value & ~kW1cMask);
            desired &= ~(value & kW1cMask);
        } while (!csr.compare_exchange_weak(expected, desired));
    }

    constexpr std::array<uint32_t, 4> kEeTimerBases = {
        0x10000000u,
        0x10000800u,
        0x10001000u,
        0x10001800u,
    };
    constexpr uint32_t kEeTimerCountOffset = 0x00u;
    constexpr uint32_t kEeTimerModeOffset = 0x10u;
    constexpr uint32_t kEeTimerCompareOffset = 0x20u;
    constexpr uint32_t kEeTimerHoldOffset = 0x30u;
    constexpr uint32_t kEeTimerModeClksMask = 0x3u;
    constexpr uint32_t kEeTimerModeConfigMask = 0x3FFu;
    constexpr uint32_t kEeTimerModeStatusMask = 0xC00u;
    constexpr uint32_t kEeTimerModeZret = 1u << 6;
    constexpr uint32_t kEeTimerModeCue = 1u << 7;
    constexpr uint32_t kEeTimerModeCmpe = 1u << 8;
    constexpr uint32_t kEeTimerModeOvfe = 1u << 9;
    constexpr uint32_t kEeTimerModeEquf = 1u << 10;
    constexpr uint32_t kEeTimerModeOvff = 1u << 11;
    constexpr uint64_t kEeClockHz = 294912000ull;
    constexpr std::array<uint64_t, 4> kEeTimerClockHz = {
        147456000ull,
        9216000ull,
        576000ull,
        15734ull,
    };

    inline bool decodeEeTimerRegister(uint32_t address, size_t &timerIndex, uint32_t &offset)
    {
        for (size_t index = 0; index < kEeTimerBases.size(); ++index)
        {
            const uint32_t candidateOffset = address - kEeTimerBases[index];
            if (candidateOffset == kEeTimerCountOffset ||
                candidateOffset == kEeTimerModeOffset ||
                candidateOffset == kEeTimerCompareOffset ||
                (index < 2u && candidateOffset == kEeTimerHoldOffset))
            {
                timerIndex = index;
                offset = candidateOffset;
                return true;
            }
        }
        return false;
    }

    constexpr uint64_t ticksUntilMatch(uint32_t count, uint32_t target)
    {
        const uint32_t distance = (target - count) & 0xFFFFu;
        return distance == 0u ? 0x10000ull : static_cast<uint64_t>(distance);
    }

    struct DmaTagView
    {
        uint16_t qwc = 0;
        uint8_t id = 0;
        bool irq = false;
        uint32_t addr = 0;
        uint32_t upper = 0;
    };

    inline DmaTagView decodeDmaTag(uint64_t tag)
    {
        DmaTagView out{};
        out.qwc = static_cast<uint16_t>(tag & 0xFFFFu);
        out.id = static_cast<uint8_t>((tag >> 28u) & 0x7u);
        out.irq = ((tag >> 31u) & 0x1ull) != 0ull;
        out.addr = static_cast<uint32_t>((tag >> 32u) & 0x7FFFFFFFu);
        out.upper = static_cast<uint32_t>((tag >> 16u) & 0xFFFFu);
        return out;
    }

    inline uint32_t gifTagNloop(uint64_t tagLo)
    {
        return static_cast<uint32_t>(tagLo & 0x7FFFu);
    }

    inline uint8_t gifTagFlg(uint64_t tagLo)
    {
        return static_cast<uint8_t>((tagLo >> 58u) & 0x3u);
    }

    inline uint32_t gifTagNreg(uint64_t tagLo)
    {
        uint32_t nreg = static_cast<uint32_t>((tagLo >> 60u) & 0xFu);
        return nreg == 0u ? 16u : nreg;
    }

}

// Helpers for GS VRAM addressing (PSMCT32 path).
static inline uint32_t gs_vram_offset(uint32_t basePage, uint32_t x, uint32_t y, uint32_t fbw)
{
    // basePage is in 2048-byte units; fbw is in blocks of 64 pixels.
    uint32_t strideBytes = fbw * 64 * 4;
    return basePage * 2048 + y * strideBytes + x * 4;
}

PS2Memory::PS2Memory()
    : m_rdram(nullptr), m_scratchpad(nullptr), iop_ram(nullptr), m_seenGifCopy(false), m_gsVRAM(nullptr)
{
    ps2SetScratchpadHostPtr(nullptr);
    // GIF/VIF1 DMA data (VIF1 unpack, VU1, XGKICK, GS) runs on worker
    // threads by default; PS2X_ASYNC_XFER=0 keeps it on the EE thread.
    const char *async = std::getenv("PS2X_ASYNC_XFER");
    m_xferAsync = !(async && async[0] == '0');
    if (!m_xferAsync)
        std::cout << "[xfer] PS2X_ASYNC_XFER=0: GIF/VIF1 DMA data runs on the EE thread" << std::endl;
}

PS2Memory::~PS2Memory()
{
    {
        std::lock_guard<std::mutex> lock(m_xferMutex);
        m_xferStop = true;
    }
    m_xferWake.notify_all();
    if (m_xferThread.joinable())
        m_xferThread.join();
    {
        std::lock_guard<std::mutex> lock(g_vu1StageMutex);
        g_vu1StageStop = true;
    }
    g_vu1StageWake.notify_all();
    if (g_vu1StageThread.joinable())
        g_vu1StageThread.join();
    g_vu1Speculator.reset();
    m_gsStageWake.notify_all();
    if (m_gsStageThread.joinable())
        m_gsStageThread.join();

    if (m_rdram)
    {
        delete[] m_rdram;
        m_rdram = nullptr;
    }

    if (m_scratchpad)
    {
        ps2SetScratchpadHostPtr(nullptr);
        delete[] m_scratchpad;
        m_scratchpad = nullptr;
    }

    if (m_gsVRAM)
    {
        delete[] m_gsVRAM;
        m_gsVRAM = nullptr;
    }

    if (m_vu1Code)
    {
        delete[] m_vu1Code;
        m_vu1Code = nullptr;
    }
    if (m_vu1Data)
    {
        delete[] m_vu1Data;
        m_vu1Data = nullptr;
    }
    if (m_vu0Code)
    {
        delete[] m_vu0Code;
        m_vu0Code = nullptr;
    }
    if (m_vu0Data)
    {
        delete[] m_vu0Data;
        m_vu0Data = nullptr;
    }

    if (iop_ram)
    {
        delete[] iop_ram;
        iop_ram = nullptr;
    }
}

bool PS2Memory::initialize(size_t ramSize)
{
    auto cleanup = [this]()
    {
        delete[] m_rdram;
        delete[] m_scratchpad;
        delete[] iop_ram;
        delete[] m_gsVRAM;
        delete[] m_vu0Code;
        delete[] m_vu0Data;
        delete[] m_vu1Code;
        delete[] m_vu1Data;
        m_rdram = nullptr;
        m_scratchpad = nullptr;
        ps2SetScratchpadHostPtr(nullptr);
        iop_ram = nullptr;
        m_gsVRAM = nullptr;
        m_vu0Code = nullptr;
        m_vu0Data = nullptr;
        m_vu1Code = nullptr;
        m_vu1Data = nullptr;
    };

    cleanup();
    m_seenGifCopy = false;
    m_dmaStartCount.store(0, std::memory_order_relaxed);
    m_gifCopyCount.store(0, std::memory_order_relaxed);
    m_gsWriteCount.store(0, std::memory_order_relaxed);
    m_vifWriteCount.store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(m_completedDmacMutex);
        m_completedDmacCauses.clear();
        g_completedDmacCount.store(0u, std::memory_order_release);
    }
    m_codeRegions.clear();
    m_path3Masked = false;
    m_path3MaskedFifo.clear();
    m_vif1PendingPath2ImageQwc = 0u;
    m_vif1PendingDirectQwc = 0u;
    m_vif1PendingDirectHl = false;
    m_vif1PendingPath2DirectHl = false;
    resetEeTimers();

    try
    {
        // Allocate main RAM
        m_rdram = new uint8_t[ramSize];
        std::memset(m_rdram, 0, ramSize);

        // Allocate scratchpad
        m_scratchpad = new uint8_t[PS2_SCRATCHPAD_SIZE];
        std::memset(m_scratchpad, 0, PS2_SCRATCHPAD_SIZE);
        ps2SetScratchpadHostPtr(m_scratchpad);

        // Initialize EE TLB entries (R5900 has 48 entries).
        m_tlbEntries.assign(48, TLBEntry{0, 0, 0, false});

        // Allocate IOP RAM
        iop_ram = new uint8_t[2 * 1024 * 1024]; // 2MB

        // Initialize IOP RAM with zeros
        std::memset(iop_ram, 0, 2 * 1024 * 1024);

        // Initialize I/O registers
        m_ioRegisters.clear();

        // Initialize GS registers
        memset(&gs_regs, 0, sizeof(gs_regs));
        // memset zero-fills std::atomic<uint64_t>::csr's bytes, which is not itself
        // a guaranteed-valid atomic store; make the zero-initialization explicit.
        gs_regs.csr.store(0);
        gs_regs.dispfb1 = (0ULL << 0) | (10ULL << 9) | (0ULL << 15) | (0ULL << 32) | (0ULL << 43);
        gs_regs.display1 = (0ULL << 0) | (0ULL << 12) | (0ULL << 23) | (0ULL << 27) | (639ULL << 32) | (447ULL << 44);
        gs_regs.dispfb2 = gs_regs.dispfb1;
        gs_regs.display2 = gs_regs.display1;

        // Allocate GS VRAM (4MB)
        m_gsVRAM = new uint8_t[PS2_GS_VRAM_SIZE];
        std::memset(m_gsVRAM, 0, PS2_GS_VRAM_SIZE);

        m_vu0Code = new uint8_t[PS2_VU0_CODE_SIZE];
        m_vu0Data = new uint8_t[PS2_VU0_DATA_SIZE];
        std::memset(m_vu0Code, 0, PS2_VU0_CODE_SIZE);
        std::memset(m_vu0Data, 0, PS2_VU0_DATA_SIZE);

        m_vu1Code = new uint8_t[PS2_VU1_CODE_SIZE];
        m_vu1Data = new uint8_t[PS2_VU1_DATA_SIZE];
        std::memset(m_vu1Code, 0, PS2_VU1_CODE_SIZE);
        std::memset(m_vu1Data, 0, PS2_VU1_DATA_SIZE);
        markVU0CodeModified();
        markVU1CodeModified();

        // Initialize VIF registers
        memset(&vif0_regs, 0, sizeof(vif0_regs));
        memset(&vif1_regs, 0, sizeof(vif1_regs));

        // Initialize DMA registers
        memset(dma_regs, 0, sizeof(dma_regs));

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Error initializing PS2 memory: " << e.what() << std::endl;
        cleanup();
        return false;
    }
}

void PS2Memory::resetEeTimers() noexcept
{
    m_eeTimers = {};
    m_eeTimerPending = 0u;
    m_eeTimerBudget = 0u;
    m_eeTimerLatched = 0u;
}

// Called at every scheduler checkpoint (a few dozen cycles). The cycles are
// only applied once they could reach a timer event; the tick arithmetic is
// exact for any batch size, so the result is the same.
uint32_t PS2Memory::advanceEeTimers(uint64_t eeCycles) noexcept
{
    m_eeTimerPending += eeCycles;
    const uint32_t latched = m_eeTimerLatched;
    m_eeTimerLatched = 0u;
    if (m_eeTimerPending < m_eeTimerBudget)
        return latched;
    return latched | flushEeTimers();
}

uint32_t PS2Memory::flushEeTimers() noexcept
{
    const uint64_t eeCycles = m_eeTimerPending;
    m_eeTimerPending = 0u;
    m_eeTimerBudget = 0u; // recomputed below
    if (eeCycles == 0u)
    {
        return 0u;
    }

    constexpr uint32_t kGifStat = 0x10003020u;
    constexpr uint32_t kGifFqcMask = 0x1F000000u;
    auto gifStatIt = m_ioRegisters.find(kGifStat);
    if (gifStatIt != m_ioRegisters.end())
        gifStatIt->second &= ~kGifFqcMask;

    uint32_t interruptMask = 0u;
    for (size_t index = 0; index < m_eeTimers.size(); ++index)
    {
        EeTimer &timer = m_eeTimers[index];
        if ((timer.mode & kEeTimerModeCue) == 0u)
        {
            continue;
        }

        const uint32_t clockSel = timer.mode & kEeTimerModeClksMask;
        const uint64_t clockHz = kEeTimerClockHz[clockSel];
        uint64_t ticks;
        // BUSCLK/2, BUSCLK/16 and BUSCLK/256 divide the EE clock by 2, 32 and
        // 512. Checkpoint steps are a few dozen cycles, so the remainder needs
        // at most one carry instead of a 64-bit divide. HBLANK stays on the
        // divide; 15734 Hz is not an integer divisor.
        if (clockSel < 3u && eeCycles < kEeClockHz)
        {
            const uint32_t shift = 1u + clockSel * 4u;
            uint64_t extra = (eeCycles & ((1ull << shift) - 1ull)) * clockHz + timer.clockRemainder;
            uint64_t carry = 0u;
            if (extra >= kEeClockHz)
            {
                extra -= kEeClockHz;
                carry = 1u;
            }
            ticks = (eeCycles >> shift) + carry;
            timer.clockRemainder = extra;
        }
        else
        {
            const uint64_t wholeSeconds = eeCycles / kEeClockHz;
            const uint64_t remainingCycles = eeCycles % kEeClockHz;
            const uint64_t scaled = remainingCycles * clockHz + timer.clockRemainder;
            ticks = wholeSeconds * clockHz + scaled / kEeClockHz;
            timer.clockRemainder = scaled % kEeClockHz;
        }
        if (ticks == 0u)
        {
            continue;
        }

        const uint32_t oldCount = timer.count & 0xFFFFu;
        const uint32_t compare = timer.compare & 0xFFFFu;
        const uint64_t compareDistance = ticksUntilMatch(oldCount, compare);
        const uint64_t overflowDistance = 0x10000ull - oldCount;
        const bool zeroReturn = (timer.mode & kEeTimerModeZret) != 0u;
        const bool compareReached = ticks >= compareDistance;
        bool overflowReached = false;

        if (zeroReturn)
        {
            overflowReached = ticks >= overflowDistance && overflowDistance <= compareDistance;
            if (compareReached)
            {
                const uint64_t remaining = ticks - compareDistance;
                timer.count = compare == 0u
                                  ? static_cast<uint32_t>(remaining & 0xFFFFu)
                                  : static_cast<uint32_t>(remaining % compare);
            }
            else
            {
                timer.count = static_cast<uint32_t>((oldCount + ticks) & 0xFFFFu);
            }
        }
        else
        {
            overflowReached = ticks >= overflowDistance;
            timer.count = static_cast<uint32_t>((oldCount + ticks) & 0xFFFFu);
        }

        if (compareReached && (timer.mode & kEeTimerModeCmpe) != 0u && (timer.mode & kEeTimerModeEquf) == 0u)
        {
            timer.mode |= kEeTimerModeEquf;
            interruptMask |= 1u << index;
        }
        if (overflowReached && (timer.mode & kEeTimerModeOvfe) != 0u && (timer.mode & kEeTimerModeOvff) == 0u)
        {
            timer.mode |= kEeTimerModeOvff;
            interruptMask |= 1u << index;
        }
    }
    // Counts must stay exact for reads, so this only bounds the batch by the
    // next interrupt-capable event; timer register accesses flush first.
    m_eeTimerBudget = cyclesUntilNextEeTimerInterrupt();
    return interruptMask;
}

uint64_t PS2Memory::cyclesUntilNextEeTimerInterrupt() const noexcept
{
    uint64_t nearest = std::numeric_limits<uint64_t>::max();
    for (const EeTimer &timer : m_eeTimers)
    {
        if ((timer.mode & kEeTimerModeCue) == 0u)
        {
            continue;
        }

        const uint32_t count = timer.count & 0xFFFFu;
        const uint32_t compare = timer.compare & 0xFFFFu;
        const uint64_t compareDistance = ticksUntilMatch(count, compare);
        const uint64_t overflowDistance = 0x10000ull - count;
        uint64_t eventTicks = std::numeric_limits<uint64_t>::max();

        if ((timer.mode & kEeTimerModeCmpe) != 0u &&
            (timer.mode & kEeTimerModeEquf) == 0u)
        {
            eventTicks = compareDistance;
        }
        const bool overflowCanOccur = (timer.mode & kEeTimerModeZret) == 0u ||
                                      overflowDistance <= compareDistance;
        if (overflowCanOccur &&
            (timer.mode & kEeTimerModeOvfe) != 0u &&
            (timer.mode & kEeTimerModeOvff) == 0u)
        {
            eventTicks = std::min(eventTicks, overflowDistance);
        }
        if (eventTicks == std::numeric_limits<uint64_t>::max())
        {
            continue;
        }

        const uint64_t clockHz = kEeTimerClockHz[timer.mode & kEeTimerModeClksMask];
        const uint64_t numerator = eventTicks * kEeClockHz - timer.clockRemainder;
        const uint64_t cycles = (numerator + clockHz - 1u) / clockHz;
        nearest = std::min(nearest, std::max<uint64_t>(1u, cycles));
    }
    if (nearest == std::numeric_limits<uint64_t>::max())
        return nearest;
    return nearest > m_eeTimerPending ? nearest - m_eeTimerPending : 1u;
}

bool PS2Memory::isScratchpad(uint32_t address) const
{
    return ps2IsScratchpadAddress(address);
}

uint8_t *PS2Memory::mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit)
{
    return const_cast<uint8_t *>(static_cast<const PS2Memory *>(this)->mapVuMemory(physAddr, size, offset, limit));
}

const uint8_t *PS2Memory::mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit) const
{
    auto mapRange = [&](uint32_t base, uint32_t rangeSize, const uint8_t *ptr) -> const uint8_t *
    {
        if (!ptr || physAddr < base)
        {
            return nullptr;
        }
        const uint32_t local = physAddr - base;
        if (local >= rangeSize || size > (rangeSize - local))
        {
            return nullptr;
        }
        offset = local;
        limit = rangeSize;
        return ptr;
    };

    if (const uint8_t *ptr = mapRange(PS2_VU0_CODE_BASE, PS2_VU0_CODE_SIZE, m_vu0Code))
    {
        return ptr;
    }
    if (const uint8_t *ptr = mapRange(PS2_VU0_DATA_BASE, PS2_VU0_DATA_SIZE, m_vu0Data))
    {
        return ptr;
    }
    if (const uint8_t *ptr = mapRange(PS2_VU1_CODE_BASE, PS2_VU1_CODE_SIZE, m_vu1Code))
    {
        return ptr;
    }
    return mapRange(PS2_VU1_DATA_BASE, PS2_VU1_DATA_SIZE, m_vu1Data);
}

uint32_t PS2Memory::translateAddress(uint32_t virtualAddress)
{
    if (isScratchpad(virtualAddress))
    {
        return ps2ScratchpadOffset(virtualAddress);
    }

    // EE uncached aliases of main RAM (per PS2 memory map):
    //   0x20000000-0x3FFFFFFF -> 32MB mirror of RDRAM
    // This includes the accelerated window rooted at 0x30100000.
    if (Ps2IsUncachedRamMirrorAddress(virtualAddress))
    {
        return virtualAddress & PS2_RAM_MASK;
    }

    // KSEG0/KSEG1 direct-mapped window.
    if (Ps2IsKseg01Address(virtualAddress))
    {
        return Ps2DirectMappedPhysicalAddress(virtualAddress);
    }

    // In this runtime, low segments are treated as physical-style addresses already.
    if (virtualAddress < 0x80000000)
    {
        return virtualAddress;
    }

    // KSEG2/KSEG3 are TLB mapped.
    if (Ps2IsKseg23Address(virtualAddress))
    {
        for (const auto &entry : m_tlbEntries)
        {
            if (entry.valid)
            {
                // PageMask uses bits [24:13]. Build an address-level mask (plus 4KB base page bits).
                const uint32_t mask = entry.mask & 0x01FFE000u;
                const uint32_t compareMask = ~(mask | 0xFFFu);
                if ((virtualAddress & compareMask) == (entry.vpn & compareMask))
                {
                    // TLB hit
                    const uint32_t pageOffsetMask = mask | 0xFFFu;
                    const uint32_t physBase = entry.pfn << 12;
                    return physBase | (virtualAddress & pageOffsetMask);
                }
            }
        }
        throw std::runtime_error("TLB miss for address: 0x" + std::to_string(virtualAddress));
    }

    return virtualAddress;
}

bool PS2Memory::tlbRead(uint32_t index, uint32_t &vpn, uint32_t &pfn, uint32_t &mask, bool &valid) const
{
    if (index >= m_tlbEntries.size())
    {
        return false;
    }

    const TLBEntry &entry = m_tlbEntries[index];
    vpn = entry.vpn;
    pfn = entry.pfn;
    mask = entry.mask;
    valid = entry.valid;
    return true;
}

bool PS2Memory::tlbWrite(uint32_t index, uint32_t vpn, uint32_t pfn, uint32_t mask, bool valid)
{
    if (index >= m_tlbEntries.size())
    {
        return false;
    }

    TLBEntry &entry = m_tlbEntries[index];
    entry.vpn = vpn & 0xFFFFF000u;
    entry.pfn = pfn & 0x000FFFFFu;
    entry.mask = mask & 0x01FFE000u;
    entry.valid = valid;
    return true;
}

int32_t PS2Memory::tlbProbe(uint32_t vpn) const
{
    const uint32_t normalizedVpn = vpn & 0xFFFFF000u;
    for (uint32_t i = 0; i < static_cast<uint32_t>(m_tlbEntries.size()); ++i)
    {
        const TLBEntry &entry = m_tlbEntries[i];
        if (!entry.valid)
        {
            continue;
        }

        const uint32_t mask = entry.mask & 0x01FFE000u;
        const uint32_t compareMask = ~(mask | 0xFFFu);
        if ((normalizedVpn & compareMask) == (entry.vpn & compareMask))
        {
            return static_cast<int32_t>(i);
        }
    }

    return -1;
}

// Frame pipelining (async transfers only; PS2X_GS_PIPELINE=1, which main.cpp
// sets for Kri unless the environment says otherwise).
// Kri ends each frame by reading GS CSR for its FIELD bit (EndFrame2's tail,
// entry 0x356728) and then writing the display registers. Waiting there for
// the GIF/VIF1 workers kept the EE from building the next frame while the
// last one was drawn. Now:
// - that one CSR read does not wait (main.cpp marks it with
//   ps2xSetCsrFieldRead). FIELD comes from the vsync side. Other CSR reads
//   (FINISH polls around texture uploads) still wait.
// - display register writes (PMODE..BGCOLOR, the buffer flip) are queued
//   behind the submitted work and applied by the GS stage in order, so the
//   presenter only sees the new buffer once its draws are queued. Reads of
//   these registers still wait, and see every queued write applied.
namespace
{
    constexpr uint32_t kGsPrivWriteMarker = 0xFFFFFFF0u; // PendingTransfer::srcAddr
    constexpr GifPathId kGsPrivWritePath = static_cast<GifPathId>(0x7F);
    thread_local bool t_csrFieldRead = false;

    bool gsPipelineEnabled()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_GS_PIPELINE");
            return value && value[0] == '1';
        }();
        return enabled;
    }

    struct GsPrivWrite
    {
        uint32_t address;
        uint32_t size; // 4 or 8 bytes
        uint64_t value;
        bool frameEnd = false; // first DISPFB1 write after VIF1 work: the flip
    };

    // The EE may be this many finished frames ahead of the GS while it builds
    // the next one. Without a bound the queue grew for as long as the GS was
    // the slower side (over a minute of lag in the ruins).
    uint32_t gsPipelineDepth()
    {
        static const uint32_t depth = []
        {
            const char *value = std::getenv("PS2X_GS_PIPELINE_DEPTH");
            const int n = value ? std::atoi(value) : 1;
            return static_cast<uint32_t>(n < 1 ? 1 : (n > 3 ? 3 : n));
        }();
        return depth;
    }
    bool g_frameHasVif1 = false;                  // EE thread only
    uint32_t g_framesQueued = 0u;                 // EE thread only
    std::atomic<uint32_t> g_framesApplied{0u};    // GS stage
}

void ps2xSetCsrFieldRead(bool active)
{
    t_csrFieldRead = active;
}

bool PS2Memory::csrReadSkipsDrain(uint32_t address) const
{
    return t_csrFieldRead && m_xferAsync && gsPipelineEnabled() && (address & 0x1FFFFFF8u) == 0x12001000u;
}

void ps2xGsLatchPresent(uint32_t fbp); // gs_frontend.cpp

void PS2Memory::applyGsPrivWrite(uint32_t address, uint32_t size, uint64_t value)
{
    uint64_t *reg = gsRegPtr(gs_regs, address);
    if (!reg)
        return;
    if (size == 8u)
    {
        *reg = value;
    }
    else
    {
        const uint32_t off = address & 7u;
        const uint64_t mask = 0xFFFFFFFFULL << (off * 8u);
        *reg = (*reg & ~mask) | ((value & 0xFFFFFFFFULL) << (off * 8u));
    }
    // DISPFB1: the buffer it names is finished once the GS gets here.
    if ((address & 0x1FFFFFF8u) == 0x12000070u)
        ps2xGsLatchPresent(static_cast<uint32_t>(*reg & 0x1FFu));
}

bool PS2Memory::queueGifPacket(const uint8_t *data, uint32_t sizeBytes)
{
    if (!data || sizeBytes < 16u || !m_xferAsync || t_onTransferWorker || !m_gifArbiter)
        return false;
    {
        std::lock_guard<std::mutex> lock(m_xferMutex);
        if (m_xferOutstanding.load(std::memory_order_acquire) == 0u || !m_xferThread.joinable())
            return false;
        PendingTransfer packet;
        packet.chainData.assign(data, data + sizeBytes);
        TransferJob job;
        job.gif.push_back(std::move(packet));
        m_xferJobs.push_back(std::move(job));
        m_xferOutstanding.fetch_add(1u, std::memory_order_acq_rel);
    }
    m_xferWake.notify_one();
    return true;
}

// Queues a display register write behind the outstanding worker jobs; false
// means the caller applies it now (sync transfers, idle workers, CSR...).
bool PS2Memory::queueGsPrivWrite(uint32_t address, uint32_t size, uint64_t value)
{
    if (!isGsPrivReg(address)) // most writes
        return false;
    if (!m_xferAsync || !gsPipelineEnabled() || t_onTransferWorker || !m_gifArbiter)
        return false;
    if (((address - PS2_GS_PRIV_REG_BASE) & ~0x7u) >= kGsCsrRegOffset ||
        gsRegPtr(gs_regs, address) == nullptr)
        return false;
    bool waitForGs = false;
    {
        std::unique_lock<std::mutex> lock(m_xferMutex);
        if (m_xferOutstanding.load(std::memory_order_acquire) == 0u || !m_xferThread.joinable())
        {
            // Nothing in flight: apply it here, still through applyGsPrivWrite
            // so a DISPFB1 write latches the presented buffer.
            lock.unlock();
            const bool frameEnd = g_frameHasVif1 && (address & 0x1FFFFFF8u) == 0x12000070u;
            g_frameHasVif1 = false;
            applyGsPrivWrite(address, size, value);
            if (frameEnd)
            {
                ps2x::remix::frameBuilt(UINT64_MAX);
                ps2x::remix::frameDrawn(UINT64_MAX);
            }
            return true;
        }
        const bool frameEnd = g_frameHasVif1 && (address & 0x1FFFFFF8u) == 0x12000070u;
        if (frameEnd)
        {
            g_frameHasVif1 = false;
            ps2x::remix::frameBuilt(g_framesQueued);
            ++g_framesQueued;
        }
        waitForGs = frameEnd;
        const GsPrivWrite write{address, size, value, frameEnd};
        PendingTransfer marker;
        marker.srcAddr = kGsPrivWriteMarker;
        marker.chainData.resize(sizeof(write));
        std::memcpy(marker.chainData.data(), &write, sizeof(write));
        TransferJob job;
        job.gif.push_back(std::move(marker));
        m_xferJobs.push_back(std::move(job));
        m_xferOutstanding.fetch_add(1u, std::memory_order_acq_rel);
    }
    m_xferWake.notify_one();
    if (waitForGs)
    {
        std::unique_lock<std::mutex> lock(m_xferMutex);
        m_xferIdle.wait(lock, []
                        { return g_framesQueued - g_framesApplied.load(std::memory_order_acquire) <= gsPipelineDepth(); });
    }
    return true;
}

uint8_t PS2Memory::read8(uint32_t address)
{
    syncTransfersFor(address);
    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return m_scratchpad[physAddr];
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return m_rdram[physAddr];
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint8_t), vuOffset, vuLimit))
    {
        (void)vuLimit;
        return vuMem[vuOffset];
    }
    else if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t value = readIORegister(regAddr);
        uint32_t shift = (physAddr & 3) * 8;
        return static_cast<uint8_t>((value >> shift) & 0xFF);
    }

    return 0;
}

uint16_t PS2Memory::read16(uint32_t address)
{
    syncTransfersFor(address);
    if (address & 1)
    {
        throw std::runtime_error("Unaligned 16-bit read at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint16_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read16 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint16_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read16 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint16_t), vuOffset, vuLimit))
    {
        return loadScalar<uint16_t>(vuMem, vuOffset, vuLimit, "read16 vu", address);
    }
    else if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t value = readIORegister(regAddr);
        uint32_t shift = (physAddr & 2) * 8;
        return static_cast<uint16_t>((value >> shift) & 0xFFFF);
    }

    return 0;
}

uint32_t PS2Memory::read32(uint32_t address)
{
    if (!csrReadSkipsDrain(address))
        syncTransfersFor(address);
    if (address & 3)
    {
        throw std::runtime_error("Unaligned 32-bit read at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        uint32_t off = address & 7;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            uint64_t val = gs_regs.csr.load();
            return (uint32_t)(val >> (off * 8));
        }
        uint64_t *reg = gsRegPtr(gs_regs, address);
        if (!reg)
            return 0;
        uint64_t val = *reg;
        return (uint32_t)(val >> (off * 8));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint32_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read32 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint32_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read32 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint32_t), vuOffset, vuLimit))
    {
        return loadScalar<uint32_t>(vuMem, vuOffset, vuLimit, "read32 vu", address);
    }
    else if (isIoRegister(physAddr))
    {
        return readIORegister(physAddr);
    }

    return 0;
}

uint64_t PS2Memory::read64(uint32_t address)
{
    if (!csrReadSkipsDrain(address))
        syncTransfersFor(address);
    if (address & 7)
    {
        throw std::runtime_error("Unaligned 64-bit read at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            return gs_regs.csr.load();
        }
        uint64_t *reg = gsRegPtr(gs_regs, address);
        return reg ? *reg : 0;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint64_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read64 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint64_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read64 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint64_t), vuOffset, vuLimit))
    {
        return loadScalar<uint64_t>(vuMem, vuOffset, vuLimit, "read64 vu", address);
    }

    // 64-bit IO read: compose from the two adjacent 32-bit IO register slots
    // to avoid any side-effects from read32 handlers.
    if (isIoRegister(address))
    {
        uint32_t lo = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        uint32_t hi = m_ioRegisters.count(address + 4) ? m_ioRegisters[address + 4] : 0u;
        return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
    }
    return (uint64_t)read32(address) | ((uint64_t)read32(address + 4) << 32);
}

__m128i PS2Memory::read128(uint32_t address)
{
    syncTransfersFor(address);
    if (address & 15)
    {
        throw std::runtime_error("Unaligned 128-bit read at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        inRange(physAddr, sizeof(__m128i), PS2_SCRATCHPAD_SIZE, "read128 scratchpad", address);
        return _mm_loadu_si128(reinterpret_cast<__m128i *>(&m_scratchpad[physAddr]));
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        inRange(physAddr, sizeof(__m128i), PS2_RAM_SIZE, "read128 rdram", address);
        return _mm_loadu_si128(reinterpret_cast<__m128i *>(&m_rdram[physAddr]));
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(__m128i), vuOffset, vuLimit))
    {
        inRange(vuOffset, sizeof(__m128i), vuLimit, "read128 vu", address);
        return _mm_loadu_si128(reinterpret_cast<const __m128i *>(vuMem + vuOffset));
    }

    // 128-bit reads are primarily for quad-word loads in the EE, which are only valid for RAM areas
    // Return zeroes for unsupported areas
    return _mm_setzero_si128();
}

void PS2Memory::write8(uint32_t address, uint8_t value)
{
    syncTransfersFor(address);
    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        m_scratchpad[physAddr] = value;
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        m_rdram[physAddr] = value;
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint8_t), vuOffset, vuLimit))
        {
            (void)vuLimit;
            vuMem[vuOffset] = value;
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        // IO registers - handle byte writes by modifying the appropriate byte in the word
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t shift = (physAddr & 3) * 8;
        uint32_t mask = ~(0xFF << shift);
        uint32_t newValue = (m_ioRegisters[regAddr] & mask) | ((uint32_t)value << shift);
        writeIORegister(regAddr, newValue);
    }
}

void PS2Memory::write16(uint32_t address, uint16_t value)
{
    syncTransfersFor(address);
    if (address & 1)
    {
        throw std::runtime_error("Unaligned 16-bit write at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint16_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write16 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        storeScalar<uint16_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write16 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint16_t), vuOffset, vuLimit))
        {
            storeScalar<uint16_t>(vuMem, vuOffset, vuLimit, value, "write16 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t shift = (physAddr & 2) * 8;
        uint32_t mask = ~(0xFFFF << shift);
        uint32_t newValue = (m_ioRegisters[regAddr] & mask) | ((uint32_t)value << shift);
        writeIORegister(regAddr, newValue);
    }
}

void PS2Memory::write32(uint32_t address, uint32_t value)
{
    if (queueGsPrivWrite(address, 4u, value))
        return;
    syncTransfersFor(address);
    if (address & 3)
    {
        throw std::runtime_error("Unaligned 32-bit write at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        uint32_t off = address & 7;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            // CSR: bits 0..1 of the low dword are write-one-to-clear status bits.
            // Done as a single atomic RMW -- see writeCsrHalf's comment.
            writeCsrHalf(gs_regs.csr, off, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            uint64_t mask = 0xFFFFFFFFULL << (off * 8);
            uint64_t newVal = (*reg & ~mask) | ((uint64_t)value << (off * 8));
            *reg = newVal;
        }
        return;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint32_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write32 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        // Check if this might be code modification
        markModified(address, 4);

        storeScalar<uint32_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write32 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint32_t), vuOffset, vuLimit))
        {
            storeScalar<uint32_t>(vuMem, vuOffset, vuLimit, value, "write32 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        writeIORegister(physAddr, value);
    }
}

void PS2Memory::write64(uint32_t address, uint64_t value)
{
    if (queueGsPrivWrite(address, 8u, value))
        return;
    syncTransfersFor(address);
    if (address & 7)
    {
        throw std::runtime_error("Unaligned 64-bit write at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            // CSR: bits 0..1 are write-one-to-clear status bits. Done as a single
            // atomic RMW -- see writeCsrFull's comment.
            writeCsrFull(gs_regs.csr, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            *reg = value;
        }
        return;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint64_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write64 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        markModified(address, 8);
        storeScalar<uint64_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write64 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint64_t), vuOffset, vuLimit))
        {
            storeScalar<uint64_t>(vuMem, vuOffset, vuLimit, value, "write64 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        write32(address, (uint32_t)value);
        write32(address + 4, (uint32_t)(value >> 32));
    }
}

void PS2Memory::write128(uint32_t address, __m128i value)
{
    syncTransfersFor(address);
    if (address & 15)
    {
        throw std::runtime_error("Unaligned 128-bit write at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (!scratch && physAddr == 0x10004000u) // VIF0_FIFO
    {
        alignas(16) uint8_t fifoData[16];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(fifoData), value);
        processVIF0Data(fifoData, sizeof(fifoData));
        return;
    }
    if (!scratch && physAddr == 0x10005000u) // VIF1_FIFO
    {
        alignas(16) uint8_t fifoData[16];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(fifoData), value);
        processVIF1Data(fifoData, sizeof(fifoData));
        return;
    }

    if (scratch)
    {
        inRange(physAddr, sizeof(__m128i), PS2_SCRATCHPAD_SIZE, "write128 scratchpad", address);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&m_scratchpad[physAddr]), value);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        markModified(address, 16);
        inRange(physAddr, sizeof(__m128i), PS2_RAM_SIZE, "write128 rdram", address);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&m_rdram[physAddr]), value);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(__m128i), vuOffset, vuLimit))
        {
            inRange(vuOffset, sizeof(__m128i), vuLimit, "write128 vu", address);
            _mm_storeu_si128(reinterpret_cast<__m128i *>(vuMem + vuOffset), value);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        // Non-RAM 128-bit stores are modeled as two 64-bit stores.
        uint64_t lo = _mm_extract_epi64(value, 0);
        uint64_t hi = _mm_extract_epi64(value, 1);

        write64(address, lo);
        write64(address + 8, hi);
    }
}

bool PS2Memory::writeIORegister(uint32_t address, uint32_t value)
{
    size_t timerIndex = 0u;
    uint32_t timerOffset = 0u;
    if (decodeEeTimerRegister(address, timerIndex, timerOffset))
    {
        m_eeTimerLatched |= flushEeTimers();
        m_eeTimerBudget = 0u; // the write can change the next event
        EeTimer &timer = m_eeTimers[timerIndex];
        switch (timerOffset)
        {
        case kEeTimerCountOffset:
            timer.count = value & 0xFFFFu;
            timer.clockRemainder = 0u;
            break;
        case kEeTimerModeOffset:
        {
            const uint32_t previousMode = timer.mode;
            const uint32_t status = (previousMode & kEeTimerModeStatusMask) & ~(value & kEeTimerModeStatusMask);
            timer.mode = (value & kEeTimerModeConfigMask) | status;
            if (((previousMode ^ timer.mode) & (kEeTimerModeClksMask | kEeTimerModeCue)) != 0u)
            {
                timer.clockRemainder = 0u;
            }
            break;
        }
        case kEeTimerCompareOffset:
            timer.compare = value & 0xFFFFu;
            break;
        case kEeTimerHoldOffset:
            timer.hold = value & 0xFFFFu;
            break;
        default:
            return false;
        }
        return true;
    }

    if (isGsPrivReg(address))
    {
        // NB: unreachable from write8/16/32/64 today since those all funnel IO
        // register writes through addresses in PS2_IO_BASE's range, which is
        // disjoint from PS2_GS_PRIV_REG_BASE; kept correct for direct callers.
        m_ioRegisters[address] = value;
        const uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            writeCsrHalf(gs_regs.csr, off, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            const uint64_t mask = 0xFFFFFFFFull << (off * 8u);
            *reg = (*reg & ~mask) | (static_cast<uint64_t>(value) << (off * 8u));
        }
        m_gsWriteCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (address >= 0x10002000 && address <= 0x10002030)
    {
        if (address == 0x10002010)
        {
            m_ioRegisters[address] = value & ~(1u << 31);
            if (value & (1u << 30))
            {
                m_ioRegisters[0x10002000] = 0;
                m_ioRegisters[0x10002020] = 0;
                m_ioRegisters[0x10002030] = 0;
            }
        }
        else
        {
            m_ioRegisters[address] = value;
        }
        return true;
    }

    if (address == 0x1000E010u)
    {
        const uint32_t current = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        uint32_t status = current & 0x3FFu;
        uint32_t mask = (current >> 16) & 0x3FFu;

        // D_STAT low bits are W1C status, high bits [16..25] toggle masks on write-one.
        status &= ~(value & 0x3FFu);
        mask ^= ((value >> 16) & 0x3FFu);

        uint32_t next = (current & ~((0x3FFu) | (0x3FFu << 16) | (1u << 31)));
        next |= status | (mask << 16);
        if ((status & mask) != 0u)
            next |= (1u << 31);
        m_ioRegisters[address] = next;
        return true;
    }

    m_ioRegisters[address] = value;

    if (address >= 0x10003C00u && address < 0x10003E00u)
    {
        m_vifWriteCount.fetch_add(1, std::memory_order_relaxed);

        switch (address)
        {
        case 0x10003C10u:     // VIF1_FBRST
            if (value & 0x1u) // RST
            {
                const bool wasPath3Masked = m_path3Masked;
                std::memset(&vif1_regs, 0, sizeof(vif1_regs));
                m_vif1PendingPath2ImageQwc = 0u;
                m_vif1PendingDirectQwc = 0u;
                m_vif1PendingDirectHl = false;
                m_vif1PendingPath2DirectHl = false;
                m_path3Masked = false;
                if (wasPath3Masked)
                    flushMaskedPath3Packets();
            }
            if (value & 0x8u) // STC
            {
                vif1_regs.stat &= ~((1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 12) | (1u << 13));
            }
            break;
        case 0x10003C30u:
            vif1_regs.mark = value & 0xFFFFu;
            vif1_regs.stat &= ~(1u << 6); // clear MRK flag on CPU write
            break;
        case 0x10003C40u:
            vif1_regs.cycle = value & 0xFFFFu;
            break;
        case 0x10003C50u:
            vif1_regs.mode = value & 0x3u;
            break;
        case 0x10003C60u:
            vif1_regs.num = value & 0xFFu;
            break;
        case 0x10003C70u:
            vif1_regs.mask = value;
            break;
        case 0x10003C80u:
            vif1_regs.code = value;
            break;
        case 0x10003C90u:
            vif1_regs.itops = value & 0x3FFu;
            break;
        case 0x10003CA0u:
            vif1_regs.base = value & 0x3FFu;
            break;
        case 0x10003CB0u:
            vif1_regs.ofst = value & 0x3FFu;
            break;
        case 0x10003CC0u:
            vif1_regs.tops = value & 0x3FFu;
            break;
        case 0x10003CD0u:
            vif1_regs.itop = value & 0x3FFu;
            break;
        case 0x10003CE0u:
            vif1_regs.top = value & 0x3FFu;
            break;
        default:
            break;
        }

        return true;
    }

    if (address >= 0x10003800u && address < 0x10003A00u)
    {
        m_vifWriteCount.fetch_add(1, std::memory_order_relaxed);
        if (address == 0x10003830u) // VIF0_MARK
        {
            vif0_regs.mark = value & 0xFFFFu;
            vif0_regs.stat &= ~(1u << 6);
        }
        return true;
    }

    if (address >= 0x10008000 && address < 0x1000F000)
    {
        if ((address & 0xFF) == 0x00 && (value & 0x100))
        {
            const auto dctrlIt = m_ioRegisters.find(0x1000E000u);
            const bool dmacEnabled = (dctrlIt == m_ioRegisters.end()) || ((dctrlIt->second & 0x1u) != 0u);
            if (!dmacEnabled)
            {
                return true;
            }

            const uint32_t channelBase = address & 0xFFFFFF00;
            const uint32_t madr = m_ioRegisters[channelBase + 0x10];
            const uint32_t qwc = m_ioRegisters[channelBase + 0x20];
            m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);

            if (tryProcessScratchpadDma(channelBase, value))
            {
                return true;
            }

            if ((channelBase == 0x1000A000u || channelBase == 0x10009000u || channelBase == 0x10008000u) && (m_gsVRAM || channelBase == 0x10008000u))
            {
                auto enqueueTransfer = [&](uint32_t srcAddr, uint32_t qwCount)
                {
                    if (qwCount == 0)
                        return;
                    const bool scratch = isScratchpad(srcAddr);
                    PendingTransfer pt;
                    pt.fromScratchpad = scratch;
                    pt.srcAddr = srcAddr;
                    pt.qwc = qwCount;
                    if (channelBase == 0x1000A000u)
                        m_pendingGifTransfers.push_back(pt);
                    else if (channelBase == 0x10009000u)
                    {
                        m_pendingVif1Transfers.push_back(pt);
                        takeVif1Origin();
                    }
                    else if (channelBase == 0x10008000u)
                        m_pendingVif0Transfers.push_back(pt);
                };

                auto pendingForChannel = [&]() -> size_t
                {
                    if (channelBase == 0x1000A000u)
                        return m_pendingGifTransfers.size();
                    if (channelBase == 0x10009000u)
                        return m_pendingVif1Transfers.size();
                    return m_pendingVif0Transfers.size();
                };
                const size_t pendingBefore = pendingForChannel();

                uint32_t chcr = value;
                uint32_t mode = (chcr >> 2) & 0x3;

                if (mode == 0 && qwc > 0)
                {
                    enqueueTransfer(madr, qwc);
                }
                else if (mode == 1)
                {
                    uint32_t tagAddr = m_ioRegisters[channelBase + 0x30];
                    uint32_t asr0 = m_ioRegisters[channelBase + 0x40];
                    uint32_t asr1 = m_ioRegisters[channelBase + 0x50];
                    uint32_t asp = (chcr >> 4) & 0x3u;
                    const bool tieEnabled = (chcr & (1u << 7)) != 0u;
                    // Only a guard against self-looping chains: a whole frame's render
                    // chain can hold many thousands of CALL/RET tags.
                    const int kMaxChainTags = 1 << 21;
                    std::vector<uint8_t> chainBuf = channelBase == 0x10008000u ? std::exchange(g_vif0Chain, {})
                                                                               : takeChainBuffer(true);

                    auto appendData = [&](uint32_t srcAddr, uint32_t qwCount)
                    {
                        const uint64_t bytes64 = static_cast<uint64_t>(qwCount) * 16ull;
                        uint32_t bytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
                        const bool scratch = isScratchpad(srcAddr);
                        uint32_t src = 0;
                        src = translateAddress(srcAddr);
                        const uint8_t *base2;
                        uint32_t maxSz2;
                        if (scratch)
                        {
                            base2 = m_scratchpad;
                            maxSz2 = PS2_SCRATCHPAD_SIZE;
                        }
                        else
                        {
                            base2 = m_rdram;
                            maxSz2 = PS2_RAM_SIZE;
                        }

                        while (bytes > 0)
                        {
                            if (src >= maxSz2)
                                src = 0;
                            uint32_t chunk = bytes;
                            if (src + chunk > maxSz2)
                                chunk = maxSz2 - src;
                            if (chunk == 0)
                                break;
                            chainBuf.insert(chainBuf.end(), base2 + src, base2 + src + chunk);
                            bytes -= chunk;
                            src += chunk;
                        }
                    };

                    auto appendVifTagData = [&](uint32_t localTagAddr)
                    {
                        uint32_t tagPhys = 0u;
                        const bool tagScratch = isScratchpad(localTagAddr);
                        tagPhys = translateAddress(localTagAddr);

                        const uint8_t *localBase = tagScratch ? m_scratchpad : m_rdram;
                        const uint32_t localMax = tagScratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
                        if (tagPhys + 16u > localMax)
                            return;

                        // CHCR.TTE sends the DMAtag's upper 64 bits to the channel before
                        // the tag payload. VIF chains use those bytes for two VIFcodes.
                        chainBuf.insert(chainBuf.end(), localBase + tagPhys + 8u, localBase + tagPhys + 16u);
                    };

                    const bool isVifChannel =
                        channelBase == 0x10009000u || channelBase == 0x10008000u;
                    const bool transferTagData = isVifChannel && (chcr & 0x40u) != 0u;

                    int tagsProcessed = 0;
                    uint32_t lastTagUpper = (chcr >> 16) & 0xFFFFu;

                    while (tagsProcessed < kMaxChainTags)
                    {
                        const uint32_t currentTagAddr = tagAddr;
                        const bool tagInSPR = isScratchpad(tagAddr);
                        uint32_t physTag = 0;
                        try
                        {
                            physTag = translateAddress(tagAddr);
                        }
                        catch (...)
                        {
                            break;
                        }
                        const uint8_t *tagBase;
                        uint32_t tagMax;
                        if (tagInSPR)
                        {
                            tagBase = m_scratchpad;
                            tagMax = PS2_SCRATCHPAD_SIZE;
                        }
                        else
                        {
                            tagBase = m_rdram;
                            tagMax = PS2_RAM_SIZE;
                        }
                        if (physTag + 16 > tagMax)
                            break;

                        const uint8_t *tp = tagBase + physTag;
                        uint64_t tag = loadScalar<uint64_t>(tp, 0, 16, "dma chain tag", tagAddr);
                        uint16_t tagQwc = static_cast<uint16_t>(tag & 0xFFFF);
                        uint32_t id = static_cast<uint32_t>((tag >> 28) & 0x7);
                        const bool irq = ((tag >> 31) & 0x1ull) != 0ull;
                        uint32_t addr = static_cast<uint32_t>((tag >> 32) & 0x7FFFFFFF);
                        lastTagUpper = static_cast<uint32_t>((tag >> 16) & 0xFFFFu);
                        ++tagsProcessed;

                        uint32_t dataAddr = 0;
                        bool hasPayload = (tagQwc > 0);
                        bool endChain = false;

                        switch (id)
                        {
                        case 0:
                            dataAddr = addr;
                            tagAddr = tagAddr + 16;
                            endChain = true;
                            break;
                        case 1:
                            dataAddr = tagAddr + 16;
                            tagAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                            break;
                        case 2:
                            dataAddr = tagAddr + 16;
                            tagAddr = addr;
                            break;
                        case 3:
                        case 4:
                            dataAddr = addr;
                            tagAddr = tagAddr + 16;
                            break;
                        case 5:
                            dataAddr = tagAddr + 16;
                            {
                                const uint32_t retAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                                if (asp == 0u)
                                {
                                    asr0 = retAddr;
                                    asp = 1u;
                                }
                                else if (asp == 1u)
                                {
                                    asr1 = retAddr;
                                    asp = 2u;
                                }
                            }
                            tagAddr = addr;
                            break;
                        case 6:
                            dataAddr = tagAddr + 16;
                            if (asp == 2u)
                            {
                                tagAddr = asr1;
                                asp = 1u;
                            }
                            else if (asp == 1u)
                            {
                                tagAddr = asr0;
                                asp = 0u;
                            }
                            else
                            {
                                endChain = true;
                            }
                            break;
                        case 7:
                            dataAddr = tagAddr + 16;
                            endChain = true;
                            break;
                        default:
                            hasPayload = false;
                            endChain = true;
                            break;
                        }

                        if (transferTagData)
                            appendVifTagData(currentTagAddr);

                        if (hasPayload)
                            appendData(dataAddr, tagQwc);
                        if (irq && tieEnabled)
                            endChain = true;
                        if (endChain)
                            break;
                    }

                    m_ioRegisters[channelBase + 0x30] = tagAddr;
                    m_ioRegisters[channelBase + 0x40] = asr0;
                    m_ioRegisters[channelBase + 0x50] = asr1;
                    chcr = (chcr & ~(0x3u << 4)) | ((asp & 0x3u) << 4);
                    chcr = (chcr & 0x0000FFFFu) | (lastTagUpper << 16);
                    m_ioRegisters[channelBase + 0x00] = chcr;

                    if (!chainBuf.empty())
                    {
                        PendingTransfer pt;
                        pt.fromScratchpad = false;
                        pt.srcAddr = 0;
                        pt.qwc = 0;
                        pt.chainData = std::move(chainBuf);
                        if (channelBase == 0x1000A000)
                        {
                            m_pendingGifTransfers.push_back(std::move(pt));
                        }
                        else if (channelBase == 0x10009000u)
                        {
                            m_pendingVif1Transfers.push_back(std::move(pt));
                            takeVif1Origin();
                        }
                        else if (channelBase == 0x10008000u)
                        {
                            m_pendingVif0Transfers.push_back(std::move(pt));
                        }
                    }
                    // else if (channelBase == 0x10009000u)
                    // {

                    // }
                }
                else if (qwc > 0)
                {
                    enqueueTransfer(madr, qwc);
                }

                // A chain that carried no data still ends and raises its channel
                // interrupt; games that wait on that interrupt would otherwise hang.
                if (mode == 1 && pendingForChannel() == pendingBefore)
                {
                    const uint32_t channelIndex = channelBase == 0x1000A000u   ? 2u
                                                  : channelBase == 0x10009000u ? 1u
                                                                               : 0u;
                    m_ioRegisters[channelBase + 0x00u] &= ~0x100u;
                    m_ioRegisters[channelBase + 0x20u] = 0u;
                    uint32_t dstat = m_ioRegisters[0x1000E010u] | (1u << channelIndex);
                    if (((dstat & 0x3FFu) & ((dstat >> 16) & 0x3FFu)) != 0u)
                        dstat |= 1u << 31;
                    m_ioRegisters[0x1000E010u] = dstat;
                    queueCompletedDmacCause(channelIndex);
                }

                const bool autoProcessTransfers =
                    (channelBase == 0x1000A000u) ? (m_gifPacketCallback || m_gifArbiter != nullptr) : true;
                if (autoProcessTransfers)
                {
                    processPendingTransfers();
                }
            }
        }
        return true;
    }

    if (address >= 0x10000000 && address < 0x10010000)
    {
        if (address >= 0x10000200 && address < 0x10000300)
        {
            return true;
        }
        if (address >= 0x10000000 && address < 0x10000100)
        {
            return true;
        }
    }

    return false;
}

bool PS2Memory::tryProcessScratchpadDma(uint32_t channelBase, uint32_t chcr)
{
    static constexpr uint32_t kSprFromChannel = 0x1000D000u;
    static constexpr uint32_t kSprToChannel = 0x1000D400u;
    if (channelBase != kSprFromChannel && channelBase != kSprToChannel)
        return false;

    const uint32_t mode = (chcr >> 2u) & 0x3u;
    if (mode != 0u)
        return false;

    const uint32_t qwc = m_ioRegisters[channelBase + 0x20u] & 0xFFFFu;
    const uint32_t byteCount = qwc * 16u;
    const uint32_t originalMadr = m_ioRegisters[channelBase + 0x10u] & 0x7FFFFFF0u;
    const uint32_t originalSadr = m_ioRegisters[channelBase + 0x80u] & 0x3FF0u;

    uint32_t mainOffset = 0u;
    try
    {
        mainOffset = translateAddress(originalMadr);
    }
    catch (const std::exception &)
    {
        return false;
    }

    if (mainOffset > PS2_RAM_SIZE || byteCount > PS2_RAM_SIZE - mainOffset)
        return false;

    const bool fromScratchpad = channelBase == kSprFromChannel;
    uint32_t scratchOffset = originalSadr;
    uint32_t bytesLeft = byteCount;
    uint32_t copied = 0u;
    while (bytesLeft != 0u)
    {
        const uint32_t scratchChunk = PS2_SCRATCHPAD_SIZE - scratchOffset;
        const uint32_t chunk = std::min(bytesLeft, scratchChunk);
        if (fromScratchpad)
        {
            std::memcpy(m_rdram + mainOffset + copied, m_scratchpad + scratchOffset, chunk);
            markModified(mainOffset + copied, chunk);
        }
        else
        {
            std::memcpy(m_scratchpad + scratchOffset, m_rdram + mainOffset + copied, chunk);
        }

        copied += chunk;
        bytesLeft -= chunk;
        scratchOffset = (scratchOffset + chunk) & (PS2_SCRATCHPAD_SIZE - 1u);
    }

    m_ioRegisters[channelBase + 0x10u] = (originalMadr + byteCount) & 0x7FFFFFF0u;
    m_ioRegisters[channelBase + 0x20u] = 0u;
    m_ioRegisters[channelBase + 0x80u] = (originalSadr + byteCount) & 0x3FF0u;
    completeDmacChannel(channelBase, fromScratchpad ? 8u : 9u);
    return true;
}

void PS2Memory::completeDmacChannel(uint32_t channelBase, uint32_t cause)
{
    static constexpr uint32_t kDStat = 0x1000E010u;
    m_ioRegisters[channelBase] &= ~0x100u;

    uint32_t dstat = m_ioRegisters.count(kDStat) ? m_ioRegisters[kDStat] : 0u;
    dstat |= 1u << cause;
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= 1u << 31u;
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[kDStat] = dstat;
    queueCompletedDmacCause(cause);
}

void PS2Memory::processPendingTransfers()
{
    const bool hadGif = !m_pendingGifTransfers.empty();
    uint32_t observedGifQwc = 0u;
    for (const auto &transfer : m_pendingGifTransfers)
    {
        const uint64_t transferQwc = !transfer.chainData.empty()
                                         ? (transfer.chainData.size() / 16u)
                                         : transfer.qwc;
        observedGifQwc = static_cast<uint32_t>(std::min<uint64_t>(16u, static_cast<uint64_t>(observedGifQwc) + transferQwc));
    }
    if (observedGifQwc != 0u)
    {
        constexpr uint32_t kGifStat = 0x10003020u;
        constexpr uint32_t kGifFqcMask = 0x1F000000u;
        uint32_t &gifStat = m_ioRegisters[kGifStat];
        gifStat = (gifStat & ~kGifFqcMask) | (observedGifQwc << 24u);
        m_eeTimerBudget = 0u; // the next timer advance clears FQC again
    }

    const bool hadVif0 = !m_pendingVif0Transfers.empty();
    const bool hadVif1 = !m_pendingVif1Transfers.empty();
    // VIF0 drives VU0, which the EE also uses through COP2, so a batch with
    // VIF0 data stays on this thread after the queue has drained.
    if (m_xferAsync && !hadVif0 && (hadGif || hadVif1))
    {
        TransferJob job;
        for (auto &transfer : m_pendingGifTransfers)
            snapshotTransfer(transfer);
        for (auto &transfer : m_pendingVif1Transfers)
            snapshotTransfer(transfer);
        g_frameHasVif1 = g_frameHasVif1 || hadVif1;
        job.gif.swap(m_pendingGifTransfers);
        job.vif1.swap(m_pendingVif1Transfers);
        job.vif1Origins.swap(g_vif1Origins);
        {
            std::lock_guard<std::mutex> lock(m_xferMutex);
            if (!m_xferThread.joinable())
            {
                if (m_gifArbiter)
                {
                    // Called with m_xferMutex unlocked: from the worker, or
                    // from the EE after drainTransfers().
                    g_gsStagePush = [this](std::vector<GifArbiterPacket> &&batch)
                    {
                        {
                            std::lock_guard<std::mutex> stageLock(m_xferMutex);
                            // The stage has not taken the last batch yet, so it
                            // will see these too; skip the wake-up.
                            if (!m_gsStageJobs.empty())
                            {
                                auto &back = m_gsStageJobs.back();
                                back.insert(back.end(), std::make_move_iterator(batch.begin()),
                                            std::make_move_iterator(batch.end()));
                                return;
                            }
                            m_gsStageJobs.push_back(std::move(batch));
                            m_xferOutstanding.fetch_add(1u, std::memory_order_acq_rel);
                        }
                        m_gsStageWake.notify_one();
                    };
                    m_gifArbiter->setBatchSink([](std::vector<GifArbiterPacket> &&batch)
                                               {
                                                   if (!t_batchGsPackets)
                                                   {
                                                       g_gsStagePush(std::move(batch));
                                                       return;
                                                   }
                                                   t_gsLocal.insert(t_gsLocal.end(), std::make_move_iterator(batch.begin()),
                                                                    std::make_move_iterator(batch.end()));
                                                   if (t_gsLocal.size() >= kGsLocalFlush)
                                                   {
                                                       g_gsStagePush(std::move(t_gsLocal));
                                                       t_gsLocal.clear();
                                                       t_gsLocal.reserve(kGsLocalFlush);
                                                   }
                                               });
                    m_gsStageThread = std::thread([this] { gsStageLoop(); });
                }
                if (g_vu1StageEnabled && m_gifArbiter)
                {
                    // Applies one recorded VU1 effect (see ps2_vu1_stage.h).
                    auto replay = [this](uint8_t op, const uint8_t *payload, uint32_t size)
                    {
                    switch (op)
                    {
                    case vu1stage::kWrites:
                        vu1stage::forEachWriteRun(payload, size, [this](uint32_t first, uint32_t count, uint16_t byteMask, const uint8_t *data)
                        {
                            constexpr uint32_t kQwords = PS2_VU1_DATA_SIZE / 16u;
                            const uint32_t start = first & (kQwords - 1u);
                            for (uint32_t k = 0u; k < count; ++k)
                                vu1dep::vifWrite(first + k);
                            if (byteMask == 0xFFFFu && start + count <= kQwords)
                            {
                                std::memcpy(m_vu1Data + start * 16u, data, static_cast<size_t>(count) * 16u);
                                return;
                            }
                            for (uint32_t k = 0u; k < count; ++k)
                            {
                                uint8_t *dst = m_vu1Data + ((start + k) & (kQwords - 1u)) * 16u;
                                const uint8_t *src = data + k * 16u;
                                for (uint32_t b = 0u; b < 16u; ++b)
                                {
                                    if ((byteMask >> b) & 1u)
                                        dst[b] = src[b];
                                }
                            }
                        });
                        break;
                    case vu1stage::kMpg:
                    {
                        uint32_t dest = 0u;
                        std::memcpy(&dest, payload, 4u);
                        const uint32_t bytes = size - 4u;
                        if (dest < PS2_VU1_CODE_SIZE && dest + bytes <= PS2_VU1_CODE_SIZE)
                        {
                            std::memcpy(m_vu1Code + dest, payload + 4u, bytes);
                            markVU1CodeModified();
                        }
                        break;
                    }
                    case vu1stage::kMscal:
                    {
                        uint32_t args[3] = {};
                        std::memcpy(args, payload, sizeof(args));
                        if (m_vu1MscalCallback)
                            m_vu1MscalCallback(args[0], args[1], args[2]);
                        break;
                    }
                    case vu1stage::kMscnt:
                    {
                        uint32_t args[2] = {};
                        std::memcpy(args, payload, sizeof(args));
                        if (m_vu1MscntCallback)
                            m_vu1MscntCallback(args[0], args[1]);
                        break;
                    }
                    case vu1stage::kGif:
                        submitGifPacket(static_cast<GifPathId>(payload[0]), payload + 4u, size - 4u, payload[1] != 0u,
                                        payload[2] != 0u);
                        break;
                    case vu1stage::kDrain:
                        if (m_gifArbiter)
                            m_gifArbiter->drain();
                        break;
                    case vu1stage::kMskPath3:
                    {
                        const bool wasMasked = m_path3Masked;
                        m_path3Masked = payload[0] != 0u;
                        if (wasMasked && !m_path3Masked)
                            flushMaskedPath3Packets();
                        break;
                    }
                    default:
                        break;
                    }
                    };
                    // A job's effects have all been applied.
                    auto finished = [this](vu1stage::Ops &&ops)
                    {
                        if (!t_gsLocal.empty())
                        {
                            g_gsStagePush(std::move(t_gsLocal));
                            t_gsLocal.clear();
                        }
                        {
                            std::lock_guard<std::mutex> lock(g_vu1StageMutex);
                            ops.clear();
                            if (g_vu1StageFree.size() < 8u)
                                g_vu1StageFree.push_back(std::move(ops));
                        }
                        {
                            std::lock_guard<std::mutex> lock(m_xferMutex);
                            if (m_xferOutstanding.fetch_sub(1u, std::memory_order_acq_rel) != 1u)
                                return; // nobody waits for less than all of it
                        }
                        m_xferIdle.notify_all();
                    };
                    if (const unsigned workers = vu1stage::speculationWorkers(); workers > 0u)
                    {
                        g_vu1Speculator = std::make_unique<vu1stage::Speculator>(
                            *this, replay, finished,
                            []
                            {
                                t_onTransferWorker = true;
                                t_batchGsPackets = true;
                            },
                            workers);
                        g_vu1StagePush = [this](vu1stage::Ops &&ops)
                        {
                            m_xferOutstanding.fetch_add(1u, std::memory_order_acq_rel);
                            g_vu1Speculator->push(std::move(ops));
                        };
                    }
                    else
                    {
                    g_vu1StagePush = [this](vu1stage::Ops &&ops)
                    {
                        bool wake = false;
                        {
                            std::lock_guard<std::mutex> lock(g_vu1StageMutex);
                            g_vu1StageJobs.push_back(std::move(ops));
                            m_xferOutstanding.fetch_add(1u, std::memory_order_acq_rel);
                            wake = g_vu1StageWaiting;
                        }
                        if (wake)
                            g_vu1StageWake.notify_one();
                    };
                    // Replays the worker's recorded VU1 effects in order (see ps2_vu1_stage.h).
                    g_vu1StageThread = std::thread([replay, finished]
                    {
                        t_onTransferWorker = true;
                        t_batchGsPackets = true;
                        ps2xperf::registerThread(ps2xperf::kVu1);
                        for (;;)
                        {
                            vu1stage::Ops ops;
                            {
                                std::unique_lock<std::mutex> lock(g_vu1StageMutex);
                                g_vu1StageWaiting = true;
                                g_vu1StageWake.wait(lock, [] { return g_vu1StageStop || !g_vu1StageJobs.empty(); });
                                g_vu1StageWaiting = false;
                                if (g_vu1StageJobs.empty())
                                    return;
                                ops = std::move(g_vu1StageJobs.front());
                                g_vu1StageJobs.pop_front();
                            }
                            try
                            {
                                const uint8_t *at = ops.bytes.data();
                                const uint8_t *const end = at + ops.bytes.size();
                                while (at + 8u <= end)
                                {
                                    uint32_t size = 0u;
                                    std::memcpy(&size, at + 4u, 4u);
                                    replay(at[0], at + 8u, size);
                                    at += 8u + size;
                                }
                            }
                            catch (const std::exception &error)
                            {
                                std::cerr << "[xfer] vu1 stage: " << error.what() << std::endl;
                            }
                            finished(std::move(ops));
                        }
                    });
                    }
                }
                m_xferThread = std::thread([this] { transferWorkerLoop(); });
            }
            m_xferJobs.push_back(std::move(job));
            m_xferOutstanding.fetch_add(1u, std::memory_order_acq_rel);
        }
        m_xferWake.notify_one();
    }
    else if (m_xferAsync && !hadGif && !hadVif1)
    {
        // VIF0/VU0 shares nothing with the queued GIF/VIF1 work, so these
        // batches (collision tests, mostly) don't wait for the worker.
        std::vector<PendingTransfer> none;
        runTransferData(none, m_pendingVif0Transfers, none, g_vif1Origins);
        giveVif0Buffers(m_pendingVif0Transfers);
    }
    else
    {
        drainTransfers();
        runTransferData(m_pendingGifTransfers, m_pendingVif0Transfers, m_pendingVif1Transfers, g_vif1Origins);
        giveChainBuffers(m_pendingGifTransfers);
        giveVif0Buffers(m_pendingVif0Transfers);
        giveChainBuffers(m_pendingVif1Transfers);
    }
    m_pendingGifTransfers.clear();
    m_pendingVif0Transfers.clear();
    m_pendingVif1Transfers.clear();
    g_vif1Origins.clear();
    static constexpr uint32_t GIF_CHANNEL = 0x1000A000;
    static constexpr uint32_t VIF0_CHANNEL = 0x10008000;
    static constexpr uint32_t VIF1_CHANNEL = 0x10009000;
    static constexpr uint32_t D_STAT = 0x1000E010u;

    auto raiseDStatChannel = [&](uint32_t channelBit)
    {
        uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
        dstat |= (1u << channelBit);

        const uint32_t status = dstat & 0x3FFu;
        const uint32_t mask = (dstat >> 16) & 0x3FFu;
        if ((status & mask) != 0u)
            dstat |= (1u << 31);
        else
            dstat &= ~(1u << 31);

        m_ioRegisters[D_STAT] = dstat;
    };

    if (hadGif)
    {
        raiseDStatChannel(2u); // GIF channel
        queueCompletedDmacCause(2u);
        m_ioRegisters[GIF_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[GIF_CHANNEL + 0x20] = 0;
    }
    if (hadVif0)
    {
        raiseDStatChannel(0u); // VIF0 channel
        queueCompletedDmacCause(0u);
        m_ioRegisters[VIF0_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[VIF0_CHANNEL + 0x20] = 0;
    }
    if (hadVif1)
    {
        raiseDStatChannel(1u); // VIF1 channel
        queueCompletedDmacCause(1u);
        m_ioRegisters[VIF1_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[VIF1_CHANNEL + 0x20] = 0;
    }
}

void PS2Memory::runTransferData(std::vector<PendingTransfer> &gif, std::vector<PendingTransfer> &vif0,
                                std::vector<PendingTransfer> &vif1, const std::vector<uint32_t> &vif1Origins)
{
    for (size_t idx = 0; idx < gif.size(); ++idx)
    {
        auto &p = gif[idx];
        if (p.srcAddr == kGsPrivWriteMarker)
        {
            // Through the GIF path so the VU1 stage keeps it in order.
            submitGifPacket(kGsPrivWritePath, p.chainData.data(), static_cast<uint32_t>(p.chainData.size()), false);
            continue;
        }
        if (!p.chainData.empty())
        {
            m_seenGifCopy = true;
            m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
            submitGifPacket(GifPathId::Path3, p.chainData.data(), static_cast<uint32_t>(p.chainData.size()), false);
        }
        else if (p.qwc > 0)
        {
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            uint32_t srcPhys = 0;
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft >= 16)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    m_seenGifCopy = true;
                    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
                    submitGifPacket(GifPathId::Path3, m_scratchpad + srcPhys, chunk, false);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft >= 16)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    m_seenGifCopy = true;
                    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
                    submitGifPacket(GifPathId::Path3, m_rdram + srcPhys, chunk, false);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    

        for (auto &p : vif0)
    {
        if (!p.chainData.empty())
        {
            processVIF0Data(p.chainData.data(), static_cast<uint32_t>(p.chainData.size()));
        }
        else if (p.qwc > 0)
        {
            uint32_t srcPhys = 0;
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF0Data(m_scratchpad + srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF0Data(srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    

        {
        static int vifLogs = 0;
        const size_t n = vif1.size();
        for (size_t i = 0; i < n && vifLogs < 12; ++i)
        {
            ++vifLogs;
            const uint32_t origin = i < vif1Origins.size() ? vif1Origins[i] : 0u;
            std::cout << "[kri] vif1 ra " << std::hex << origin
                      << " bytes " << std::dec << vif1[i].chainData.size()
                      << " qwc " << vif1[i].qwc
                      << std::endl;
        }
    }
    for (size_t vifIndex = 0; vifIndex < vif1.size(); ++vifIndex)
    {
        auto &p = vif1[vifIndex];
        const uint32_t origin = vifIndex < vif1Origins.size() ? vif1Origins[vifIndex] : 0u;
        const bool character = origin == 0x2f8f58u;
        if (character)
        {
            ++g_gsDirectDraw;
            ++g_gsVifTris;
            ps2ResetHierMeshStats();
            static int hierLogs = 0;
            if (hierLogs++ == 0)
                std::cout << "[kri] layer 3: hier triangles" << std::endl;
        }
        if (!p.chainData.empty())
        {
            processVIF1Data(p.chainData.data(), static_cast<uint32_t>(p.chainData.size()));
        }
        else if (p.qwc > 0)
        {
            uint32_t srcPhys = 0;
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                if (character)
                {
                    --g_gsVifTris;
                    --g_gsDirectDraw;
                }
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF1Data(m_scratchpad + srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF1Data(srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
        if (character)
        {
            ps2DumpHierMeshStats(static_cast<uint32_t>(p.chainData.size()));
            --g_gsVifTris;
            --g_gsDirectDraw;
        }
    }
    
    

    // The worker owns the arbiter while async; a VIF0-only batch leaves it alone.
    // While recording, the VU1 stage owns it and drains at this point.
    if (vu1stage::Ops *record = vu1stage::t_record)
        record->put(vu1stage::kDrain, nullptr, 0u);
    else if (m_gifArbiter && !(m_xferAsync && gif.empty() && vif1.empty()))
        m_gifArbiter->drain();

}

// A queued transfer reads guest memory later, so take the bytes now.
void PS2Memory::snapshotTransfer(PendingTransfer &transfer)
{
    if (!transfer.chainData.empty() || transfer.qwc == 0u)
        return;
    uint32_t srcPhys = 0u;
    try
    {
        srcPhys = translateAddress(transfer.srcAddr);
    }
    catch (const std::exception &)
    {
        transfer.qwc = 0u;
        return;
    }
    const uint8_t *base = transfer.fromScratchpad ? m_scratchpad : m_rdram;
    const uint32_t size = transfer.fromScratchpad ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
    const uint64_t bytes = std::min<uint64_t>(static_cast<uint64_t>(transfer.qwc) * 16ull, size);
    transfer.chainData = takeChainBuffer(false);
    transfer.chainData.resize(static_cast<size_t>(bytes));
    for (uint64_t done = 0u; done < bytes;)
    {
        srcPhys %= size;
        const uint64_t chunk = std::min<uint64_t>(bytes - done, size - srcPhys);
        std::memcpy(transfer.chainData.data() + done, base + srcPhys, static_cast<size_t>(chunk));
        done += chunk;
        srcPhys += static_cast<uint32_t>(chunk);
    }
}

namespace vu1stage
{
    thread_local Ops *t_record = nullptr;

    void noteProgram()
    {
        if (t_record != nullptr && (t_record->programs >= kVu1StagePrograms || t_record->bytes.size() >= kVu1StageBytes))
            handOverVu1Ops();
    }
}

void PS2Memory::drainTransfers()
{
    if (t_onTransferWorker || m_xferOutstanding.load(std::memory_order_acquire) == 0u)
        return;
    std::unique_lock<std::mutex> lock(m_xferMutex);
    m_xferIdle.wait(lock, [this] { return m_xferOutstanding.load(std::memory_order_acquire) == 0u; });
}

void PS2Memory::transferWorkerLoop()
{
    ps2xperf::registerThread(ps2xperf::kVif);
    t_onTransferWorker = true;
    t_batchGsPackets = true;
    for (;;)
    {
        TransferJob job;
        {
            std::unique_lock<std::mutex> lock(m_xferMutex);
            m_xferWake.wait(lock, [this] { return m_xferStop || !m_xferJobs.empty(); });
            if (m_xferJobs.empty())
                return;
            job = std::move(m_xferJobs.front());
            m_xferJobs.pop_front();
        }
        try
        {
            std::vector<PendingTransfer> noVif0;
            if (g_vu1StagePush)
                vu1stage::t_record = &g_vu1WorkerOps;
            runTransferData(job.gif, noVif0, job.vif1, job.vif1Origins);
            giveChainBuffers(job.gif);
            giveChainBuffers(job.vif1);
        }
        catch (const std::exception &error)
        {
            std::cerr << "[xfer] worker: " << error.what() << std::endl;
        }
        if (vu1stage::t_record)
        {
            handOverVu1Ops();
            vu1stage::t_record = nullptr;
        }
        // Before this job stops counting as outstanding, so a drain also
        // covers its GS packets.
        if (!t_gsLocal.empty())
        {
            g_gsStagePush(std::move(t_gsLocal));
            t_gsLocal.clear();
        }
        {
            std::lock_guard<std::mutex> lock(m_xferMutex);
            if (m_xferOutstanding.fetch_sub(1u, std::memory_order_acq_rel) != 1u)
                continue;
        }
        m_xferIdle.notify_all();
    }
}

void PS2Memory::gsStageLoop()
{
    t_onTransferWorker = true;
    ps2xperf::registerThread(ps2xperf::kGsParse);
    for (;;)
    {
        std::vector<GifArbiterPacket> batch;
        {
            std::unique_lock<std::mutex> lock(m_xferMutex);
            m_gsStageWake.wait(lock, [this] { return m_xferStop || !m_gsStageJobs.empty(); });
            if (m_gsStageJobs.empty())
                return;
            batch = std::move(m_gsStageJobs.front());
            m_gsStageJobs.pop_front();
        }
        bool frameEnded = false;
        try
        {
            for (GifArbiterPacket &packet : batch)
            {
                if (packet.pathId == kGsPackedPath)
                {
                    for (size_t at = 0u; at < packet.data.size();)
                    {
                        uint32_t size = 0u;
                        std::memcpy(&size, packet.data.data() + at, sizeof(size));
                        m_gifArbiter->process(packet.data.data() + at + 16u, size);
                        at += 16u + ((size + 15u) & ~15u);
                    }
                    std::lock_guard<std::mutex> lock(g_gsPackedMutex);
                    if (g_gsPackedFree.size() < 64u)
                        g_gsPackedFree.push_back(std::move(packet.data));
                    continue;
                }
                if (packet.pathId == kGsPrivWritePath)
                {
                    GsPrivWrite write{};
                    std::memcpy(&write, packet.data.data(), std::min(sizeof(write), packet.data.size()));
                    applyGsPrivWrite(write.address, write.size, write.value);
                    if (write.frameEnd)
                    {
                        ps2x::remix::frameDrawn(g_framesApplied.load(std::memory_order_relaxed));
                        g_framesApplied.fetch_add(1u, std::memory_order_release);
                        frameEnded = true;
                    }
                    continue;
                }
                if (!packet.data.empty())
                    m_gifArbiter->process(packet.data.data(), static_cast<uint32_t>(packet.data.size()));
            }
        }
        catch (const std::exception &error)
        {
            std::cerr << "[xfer] gs stage: " << error.what() << std::endl;
        }
        GifArbiter::recycle(batch);
        bool last = false;
        {
            std::lock_guard<std::mutex> lock(m_xferMutex);
            last = m_xferOutstanding.fetch_sub(1u, std::memory_order_acq_rel) == 1u;
        }
        if (last || frameEnded)
            m_xferIdle.notify_all();
    }
}

void PS2Memory::queueCompletedDmacCause(uint32_t cause)
{
    std::lock_guard<std::mutex> lock(m_completedDmacMutex);
    m_completedDmacCauses.push_back(cause);
    g_completedDmacCount.store(static_cast<uint32_t>(m_completedDmacCauses.size()), std::memory_order_release);
}

std::vector<uint32_t> PS2Memory::consumeCompletedDmacCauses()
{
    if (g_completedDmacCount.load(std::memory_order_acquire) == 0u)
        return {};
    std::lock_guard<std::mutex> lock(m_completedDmacMutex);
    std::vector<uint32_t> causes;
    causes.swap(m_completedDmacCauses);
    g_completedDmacCount.store(0u, std::memory_order_release);
    return causes;
}

void PS2Memory::flushMaskedPath3Packets(bool drainImmediately)
{
    drainTransfers();
    if (m_path3Masked || m_path3MaskedFifo.empty())
        return;

    auto emit = [&](const uint8_t *packetData, uint32_t packetSize)
    {
        if (m_gifArbiter)
            m_gifArbiter->submit(GifPathId::Path3, packetData, packetSize, false);
        else if (m_gifPacketCallback)
            m_gifPacketCallback(packetData, packetSize);
    };

    for (const auto &packet : m_path3MaskedFifo)
    {
        if (packet.size() >= 16u)
            emit(packet.data(), static_cast<uint32_t>(packet.size()));
    }
    m_path3MaskedFifo.clear();

    if (m_gifArbiter && drainImmediately)
        m_gifArbiter->drain();
}

namespace
{
    void packGsPacket(const uint8_t *data, uint32_t sizeBytes)
    {
        if (t_gsLocal.empty())
            t_gsPacked = 0u;
        const size_t padded = (static_cast<size_t>(sizeBytes) + 15u) & ~size_t{15u};
        if (t_gsLocal.empty() || t_gsLocal.back().pathId != kGsPackedPath ||
            t_gsLocal.back().data.size() + 16u + padded > kGsPackedBytes)
        {
            GifArbiterPacket &fresh = t_gsLocal.emplace_back();
            fresh.pathId = kGsPackedPath;
            {
                std::lock_guard<std::mutex> lock(g_gsPackedMutex);
                if (!g_gsPackedFree.empty())
                {
                    fresh.data = std::move(g_gsPackedFree.back());
                    g_gsPackedFree.pop_back();
                }
            }
            fresh.data.clear();
            fresh.data.reserve(std::max(kGsPackedBytes, 16u + padded));
        }
        std::vector<uint8_t> &out = t_gsLocal.back().data;
        uint8_t head[16]{};
        std::memcpy(head, &sizeBytes, sizeof(sizeBytes));
        out.insert(out.end(), head, head + sizeof(head));
        out.insert(out.end(), data, data + sizeBytes);
        if (padded != sizeBytes)
            out.resize(out.size() + (padded - sizeBytes));
        if (++t_gsPacked >= kGsLocalFlush || t_gsLocal.size() >= kGsLocalFlush)
        {
            g_gsStagePush(std::move(t_gsLocal));
            t_gsLocal.clear();
            t_gsPacked = 0u;
        }
    }
}

void PS2Memory::submitGifPacket(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool drainImmediately, bool path2DirectHl)
{
    drainTransfers();
    if (!data || sizeBytes < 16)
        return;

    if (vu1stage::Ops *record = vu1stage::t_record)
    {
        const uint8_t header[4] = {static_cast<uint8_t>(pathId), drainImmediately ? uint8_t{1} : uint8_t{0},
                                   path2DirectHl ? uint8_t{1} : uint8_t{0}, 0u};
        const size_t at = record->begin(vu1stage::kGif);
        record->append(header, sizeof(header));
        record->append(data, sizeBytes);
        record->end(at);
        return;
    }

    if (pathId == kGsPrivWritePath)
    {
        // Everything the arbiter holds goes first, then the register write.
        if (m_gifArbiter)
            m_gifArbiter->drain();
        std::vector<GifArbiterPacket> marker(1);
        marker[0].pathId = kGsPrivWritePath;
        marker[0].data.assign(data, data + sizeBytes);
        if (t_batchGsPackets)
            t_gsLocal.insert(t_gsLocal.end(), std::make_move_iterator(marker.begin()), std::make_move_iterator(marker.end()));
        else if (g_gsStagePush)
            g_gsStagePush(std::move(marker));
        return;
    }

    if (pathId == GifPathId::Path3)
    {
        if (m_path3Masked)
        {
            m_path3MaskedFifo.emplace_back(data, data + sizeBytes);
            return;
        }
        flushMaskedPath3Packets(false);
    }

    // On a worker thread with nothing held back there is nothing to arbitrate.
    if (t_batchGsPackets && drainImmediately && m_gifArbiter && m_gifArbiter->empty())
    {
        packGsPacket(data, sizeBytes);
        return;
    }

    if (m_gifArbiter)
        m_gifArbiter->submit(pathId, data, sizeBytes, path2DirectHl);
    else if (m_gifPacketCallback)
        m_gifPacketCallback(data, sizeBytes);

    if (m_gifArbiter && drainImmediately)
        m_gifArbiter->drain();
}

void PS2Memory::processGIFPacket(uint32_t srcPhysAddr, uint32_t qwCount)
{
    if (!m_rdram || qwCount == 0)
        return;
    const uint64_t bytes64 = static_cast<uint64_t>(qwCount) * 16ull;
    uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
    uint32_t bytesLeft = sizeBytes;
    while (bytesLeft >= 16)
    {
        if (srcPhysAddr >= PS2_RAM_SIZE)
            srcPhysAddr = 0;
        uint32_t chunk = bytesLeft;
        if (srcPhysAddr + chunk > PS2_RAM_SIZE)
            chunk = PS2_RAM_SIZE - srcPhysAddr;
        if (chunk == 0)
            break;

        m_seenGifCopy = true;
        m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
        submitGifPacket(GifPathId::Path3, m_rdram + srcPhysAddr, chunk);

        bytesLeft -= chunk;
        srcPhysAddr += chunk;
    }
}

void PS2Memory::processGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    if (m_gifArbiter)
        submitGifPacket(GifPathId::Path3, data, sizeBytes);
    else if (m_gifPacketCallback && data && sizeBytes >= 16)
        m_gifPacketCallback(data, sizeBytes);
}

bool PS2Memory::tryProcessNativeGifImageUploadChain(GS &gs, uint32_t tadr, uint32_t chcr)
{
    static constexpr uint32_t GIF_CHANNEL = 0x1000A000u;
    static constexpr uint32_t D_STAT = 0x1000E010u;
    static constexpr uint32_t D_CTRL = 0x1000E000u;

    if (!m_rdram || !m_gsVRAM || m_path3Masked)
        return false;
    // This uploads from the EE thread. With work still queued (frame
    // pipelining keeps the EE a frame ahead) that would put the image in
    // front of draws the GS stage has not handed on yet.
    if (m_xferOutstanding.load(std::memory_order_acquire) != 0u)
        return false;
    if (m_gifArbiter && !m_gifArbiter->empty())
        return false;
    if ((chcr & 0x100u) == 0u || ((chcr >> 2u) & 0x3u) != 1u)
        return false;
    if ((chcr & (1u << 7u)) != 0u || ((chcr >> 4u) & 0x3u) != 0u)
        return false;

    const auto dctrlIt = m_ioRegisters.find(D_CTRL);
    if (dctrlIt != m_ioRegisters.end() && ((dctrlIt->second & 0x1u) == 0u))
        return false;

    auto resolveContiguous = [&](uint32_t guestAddr, uint32_t bytes, const uint8_t *&out) -> bool
    {
        try
        {
            const bool scratch = isScratchpad(guestAddr);
            const uint32_t phys = translateAddress(guestAddr);
            const uint8_t *base = scratch ? m_scratchpad : m_rdram;
            const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
            if (!base || phys > limit || bytes > limit - phys)
                return false;
            out = base + phys;
            return true;
        }
        catch (const std::exception &)
        {
            return false;
        }
    };

    auto loadDmaTagAt = [&](uint32_t guestAddr, DmaTagView &out) -> bool
    {
        const uint8_t *ptr = nullptr;
        if (!resolveContiguous(guestAddr, 16u, ptr))
            return false;
        out = decodeDmaTag(loadScalar<uint64_t>(ptr, 0u, 16u, "native gif dma tag", guestAddr));
        return true;
    };

    auto decodeSetupPayload = [&](const uint8_t *payload, uint64_t (&regs)[4]) -> bool
    {
        const uint64_t tagLo = loadScalar<uint64_t>(payload, 0u, 80u, "native gif setup tag", 0u);
        const uint64_t tagHi = loadScalar<uint64_t>(payload, 8u, 80u, "native gif setup regs", 0u);
        if (gifTagNloop(tagLo) != 4u ||
            gifTagFlg(tagLo) != GIF_FMT_PACKED ||
            gifTagNreg(tagLo) != 1u ||
            (tagHi & 0xFull) != 0x0Eull)
        {
            return false;
        }

        static constexpr uint8_t kExpectedRegs[4] = {
            GS_REG_BITBLTBUF,
            GS_REG_TRXPOS,
            GS_REG_TRXREG,
            GS_REG_TRXDIR,
        };

        uint32_t offset = 16u;
        for (uint32_t i = 0; i < 4u; ++i)
        {
            regs[i] = loadScalar<uint64_t>(payload, offset, 80u, "native gif setup value", 0u);
            const uint64_t reg = loadScalar<uint64_t>(payload, offset + 8u, 80u, "native gif setup register", 0u);
            if ((reg & 0xFFu) != kExpectedRegs[i])
                return false;
            offset += 16u;
        }

        const uint32_t trxdirMode = static_cast<uint32_t>(regs[3] & 0x3ull);
        const uint32_t rrw = static_cast<uint32_t>(regs[2] & 0xFFFull);
        const uint32_t rrh = static_cast<uint32_t>((regs[2] >> 32u) & 0xFFFull);
        return trxdirMode == 0u && rrw != 0u && rrh != 0u;
    };

    DmaTagView setupTag{};
    if (!loadDmaTagAt(tadr, setupTag) ||
        setupTag.id != 1u ||
        setupTag.qwc != 5u ||
        setupTag.irq)
    {
        return false;
    }

    const uint8_t *setupPayload = nullptr;
    const uint32_t setupPayloadAddr = tadr + 16u;
    if (!resolveContiguous(setupPayloadAddr, 5u * 16u, setupPayload))
        return false;

    uint64_t setupRegs[4] = {};
    if (!decodeSetupPayload(setupPayload, setupRegs))
        return false;

    uint32_t imageTagDmaAddr = setupPayloadAddr + 5u * 16u;
    DmaTagView imageTagDma{};
    if (!loadDmaTagAt(imageTagDmaAddr, imageTagDma) ||
        imageTagDma.id != 1u ||
        imageTagDma.qwc != 1u ||
        imageTagDma.irq)
    {
        return false;
    }

    const uint8_t *imageGifTag = nullptr;
    if (!resolveContiguous(imageTagDmaAddr + 16u, 16u, imageGifTag))
        return false;

    const uint64_t imageTagLo = loadScalar<uint64_t>(imageGifTag, 0u, 16u, "native gif image tag", imageTagDmaAddr + 16u);
    if (gifTagFlg(imageTagLo) != GIF_FMT_IMAGE)
        return false;

    const uint32_t imageQwc = gifTagNloop(imageTagLo);
    if (imageQwc == 0u)
        return false;

    const uint64_t imageBytes64 = static_cast<uint64_t>(imageQwc) * 16ull;
    if (imageBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t imageBytes = static_cast<uint32_t>(imageBytes64);

    const uint32_t payloadTagAddr = imageTagDmaAddr + 32u;
    DmaTagView payloadTag{};
    if (!loadDmaTagAt(payloadTagAddr, payloadTag) ||
        payloadTag.qwc != imageQwc ||
        payloadTag.irq)
    {
        return false;
    }

    uint32_t imageDataAddr = 0u;
    uint32_t finalTadr = payloadTagAddr;
    uint32_t lastTagUpper = payloadTag.upper;
    if (payloadTag.id == 3u || payloadTag.id == 4u)
    {
        imageDataAddr = payloadTag.addr;
        const uint32_t terminalTagAddr = payloadTagAddr + 16u;
        DmaTagView terminalTag{};
        if (!loadDmaTagAt(terminalTagAddr, terminalTag) ||
            terminalTag.qwc != 0u ||
            terminalTag.irq ||
            (terminalTag.id != 0u && terminalTag.id != 7u))
        {
            return false;
        }
        finalTadr = (terminalTag.id == 0u) ? (terminalTagAddr + 16u) : terminalTagAddr;
        lastTagUpper = terminalTag.upper;
    }
    else if (payloadTag.id == 7u)
    {
        imageDataAddr = payloadTagAddr + 16u;
        finalTadr = payloadTagAddr;
    }
    else
    {
        return false;
    }

    const uint8_t *imageData = nullptr;
    if (!resolveContiguous(imageDataAddr, imageBytes, imageData))
        return false;

    m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
    m_seenGifCopy = true;
    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
    gs.uploadImageNative(setupRegs[0], setupRegs[1], setupRegs[2], setupRegs[3], imageData, imageBytes);

    m_ioRegisters[GIF_CHANNEL + 0x30u] = finalTadr;
    m_ioRegisters[GIF_CHANNEL + 0x40u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x50u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x00u] = ((chcr & 0x0000FFFFu) | (lastTagUpper << 16u)) & ~0x100u;
    m_ioRegisters[GIF_CHANNEL + 0x20u] = 0u;

    uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
    dstat |= (1u << 2u);
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= (1u << 31u);
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[D_STAT] = dstat;
    queueCompletedDmacCause(2u);
    return true;
}

bool PS2Memory::tryProcessNativeGifPackedChain(GS &gs, uint32_t tadr, uint32_t chcr)
{
    drainTransfers();
    static constexpr uint32_t GIF_CHANNEL = 0x1000A000u;
    static constexpr uint32_t D_STAT = 0x1000E010u;
    static constexpr uint32_t D_CTRL = 0x1000E000u;

    if (!m_rdram || !m_gsVRAM || m_path3Masked)
        return false;
    if (m_gifArbiter && !m_gifArbiter->empty())
        return false;
    if ((chcr & 0x100u) == 0u || ((chcr >> 2u) & 0x3u) != 1u)
        return false;
    if ((chcr & (1u << 7u)) != 0u || ((chcr >> 4u) & 0x3u) != 0u)
        return false;

    const auto dctrlIt = m_ioRegisters.find(D_CTRL);
    if (dctrlIt != m_ioRegisters.end() && ((dctrlIt->second & 0x1u) == 0u))
        return false;

    auto resolveContiguous = [&](uint32_t guestAddr, uint32_t bytes, const uint8_t *&out) -> bool
    {
        try
        {
            const bool scratch = isScratchpad(guestAddr);
            const uint32_t phys = translateAddress(guestAddr);
            const uint8_t *base = scratch ? m_scratchpad : m_rdram;
            const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
            if (!base || phys > limit || bytes > limit - phys)
                return false;
            out = base + phys;
            return true;
        }
        catch (const std::exception &)
        {
            return false;
        }
    };

    const uint8_t *tagPtr = nullptr;
    if (!resolveContiguous(tadr, 16u, tagPtr))
        return false;

    const DmaTagView tag = decodeDmaTag(loadScalar<uint64_t>(tagPtr, 0u, 16u, "native packed gif dma tag", tadr));
    if (tag.id != 7u || tag.qwc == 0u || tag.irq)
        return false;

    const uint64_t payloadBytes64 = static_cast<uint64_t>(tag.qwc) * 16ull;
    if (payloadBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t payloadBytes = static_cast<uint32_t>(payloadBytes64);

    const uint8_t *payload = nullptr;
    if (!resolveContiguous(tadr + 16u, payloadBytes, payload))
        return false;
    if (!gs.processNativePackedGIFPacket(payload, payloadBytes))
        return false;

    m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
    m_seenGifCopy = true;
    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);

    m_ioRegisters[GIF_CHANNEL + 0x30u] = tadr;
    m_ioRegisters[GIF_CHANNEL + 0x40u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x50u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x00u] = ((chcr & 0x0000FFFFu) | (tag.upper << 16u)) & ~0x100u;
    m_ioRegisters[GIF_CHANNEL + 0x20u] = 0u;

    uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
    dstat |= (1u << 2u);
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= (1u << 31u);
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[D_STAT] = dstat;
    queueCompletedDmacCause(2u);
    return true;
}

int PS2Memory::pollDmaRegisters()
{
    return 0;
}

uint32_t PS2Memory::readIORegister(uint32_t address)
{
    size_t timerIndex = 0u;
    uint32_t timerOffset = 0u;
    if (decodeEeTimerRegister(address, timerIndex, timerOffset))
    {
        m_eeTimerLatched |= flushEeTimers();
        const EeTimer &timer = m_eeTimers[timerIndex];
        switch (timerOffset)
        {
        case kEeTimerCountOffset:
            return timer.count & 0xFFFFu;
        case kEeTimerModeOffset:
            return timer.mode & (kEeTimerModeConfigMask | kEeTimerModeStatusMask);
        case kEeTimerCompareOffset:
            return timer.compare & 0xFFFFu;
        case kEeTimerHoldOffset:
            return timer.hold & 0xFFFFu;
        default:
            return 0u;
        }
    }

    if (isGsPrivReg(address))
    {
        // NB: unreachable from read8/16/32/64 today, same reasoning as the write
        // path above; kept correct for direct callers.
        const uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            return static_cast<uint32_t>((gs_regs.csr.load() >> (off * 8u)) & 0xFFFFFFFFull);
        }
        if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            return static_cast<uint32_t>((*reg >> (off * 8u)) & 0xFFFFFFFFull);
        }
        return 0u;
    }

    if (address >= 0x10002000 && address <= 0x10002030)
    {
        uint32_t val = 0;
        switch (address)
        {
        case 0x10002000:
            val = m_ioRegisters[address];
            break;
        case 0x10002010:
            val = m_ioRegisters[address] & ~(1u << 31);
            break;
        case 0x10002020:
        case 0x10002030:
            val = m_ioRegisters[address];
            break;
        default:
            val = 0;
            break;
        }
        return val;
    }

    // MARK is updated by the VIF MARK command; games poll it to know a packet drained.
    if (address == 0x10003830u)
        return vif0_regs.mark & 0xFFFFu;
    if (address == 0x10003C30u)
        return vif1_regs.mark & 0xFFFFu;

    if (address == 0x10003020u) // GIF_STAT
    {
        uint32_t stat = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        const uint32_t mode = m_ioRegisters.count(0x10003010u) ? m_ioRegisters[0x10003010u] : 0u;
        const uint32_t ctrl = m_ioRegisters.count(0x10003000u) ? m_ioRegisters[0x10003000u] : 0u;

        // M3R and IMT mirror GIF_MODE, PSE mirrors GIF_CTRL, and M3P is the
        // effective PATH3 mask controlled by the VIF1 MSKPATH3 command.
        stat = (stat & ~0xFu) |
               (mode & 0x1u) |
               (m_path3Masked ? 0x2u : 0u) |
               (mode & 0x4u) |
               (ctrl & 0x8u);
        return stat;
    }

    if (address >= 0x10000000 && address < 0x10010000)
    {
        if (address >= 0x10008000 && address < 0x1000F000)
        {
            if ((address & 0xFF) == 0x00)
            {
                uint32_t channelStatus = m_ioRegisters[address] & ~0x100u;
                m_ioRegisters[address] = channelStatus;
                return channelStatus;
            }
        }

        if (address >= 0x10000200 && address < 0x10000300)
        {
            return 0;
        }

        if (address >= 0x1000F200 && address <= 0x1000F260)
        {
            if (address == 0x1000F230)
            {
                return 0x60000;
            }
            if (address == 0x1000F240)
            {
                return 0xF0000002;
            }
            return 0;
        }
    }

    auto it = m_ioRegisters.find(address);
    if (it != m_ioRegisters.end())
    {
        return it->second;
    }

    return 0;
}

void PS2Memory::registerCodeRegion(uint32_t start, uint32_t end)
{
    if (end <= start)
    {
        std::cerr << "Ignoring invalid code region: start=0x" << std::hex << start
                  << " end=0x" << end << std::dec << std::endl;
        return;
    }

    if ((end - start) > PS2_RAM_SIZE)
    {
        std::cerr << "Ignoring oversized code region: start=0x" << std::hex << start
                  << " end=0x" << end << std::dec << std::endl;
        return;
    }

    for (const auto &existing : m_codeRegions)
    {
        if (existing.start == start && existing.end == end)
        {
            return;
        }
    }

    CodeRegion region;
    region.start = start;
    region.end = end;

    size_t sizeInWords = (end - start + 3u) / 4u;
    region.modified.resize(sizeInWords, false);

    m_codeRegions.push_back(region);
    RUNTIME_LOG("Registered code region: " << std::hex << start << " - " << end << std::dec);
}

bool PS2Memory::isAddressInRegion(uint32_t address, const CodeRegion &region)
{
    return (address >= region.start && address < region.end);
}

bool PS2Memory::isCodeAddress(uint32_t address) const
{
    for (const auto &region : m_codeRegions)
    {
        if (address >= region.start && address < region.end)
        {
            return true;
        }
    }
    return false;
}

void PS2Memory::markModified(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size())
            {
                region.modified[bitIndex] = true;
                RUNTIME_LOG("Marked code at " << std::hex << addr << std::dec << " as modified");
            }
        }
    }
}

bool PS2Memory::isCodeModified(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return false;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (const auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size() && region.modified[bitIndex])
            {
                return true; // Found modified code
            }
        }
    }

    return false; // No modifications found
}

void PS2Memory::clearModifiedFlag(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size())
            {
                region.modified[bitIndex] = false;
            }
        }
    }
}
