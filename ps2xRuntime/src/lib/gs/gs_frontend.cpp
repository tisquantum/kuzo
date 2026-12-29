#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_threaded_backend.h"
#include "ps2_log.h"
#include "runtime/ps2_memory.h"
#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <string>
#include <sstream>

namespace
{
// PS2X_GS_CAPTURE=<tick>[:<frames>] records every external GS input from the
// first input at or after that vsync tick, for <frames> vsyncs (default 3),
// into ps2_debug_dumps/gs_capture_<tick>/. vram.bin is local memory when the
// capture starts (GPU targets synced); events.bin is the input stream. The
// runner replays it with PS2X_GS_REPLAY=<dir> (see main.cpp).
enum GsCaptureKind : uint8_t
{
    kGsCapGif = 1,
    kGsCapPacked = 2,
    kGsCapImage = 3,
    kGsCapReg = 4,
    kGsCapVsync = 5,
    kGsCapClear = 6,
};

struct GsCapture
{
    std::mutex mu;
    bool enabled = false;
    bool active = false;
    bool done = false;
    uint64_t start = 0u;
    uint64_t frames = 3u;
    uint64_t lastTick = 0u;
    uint64_t seen = 0u;
    uint64_t events = 0u;
    std::ofstream out;
    std::filesystem::path dir;
};

GsCapture &gsCapture()
{
    static GsCapture capture;
    static const bool parsed = []()
    {
        if (const char *value = std::getenv("PS2X_GS_CAPTURE"); value && value[0] != '\0')
        {
            capture.enabled = true;
            capture.start = std::strtoull(value, nullptr, 10);
            if (const char *colon = std::strchr(value, ':'))
                capture.frames = std::max<uint64_t>(1u, std::strtoull(colon + 1, nullptr, 10));
        }
        return true;
    }();
    (void)parsed;
    return capture;
}

thread_local int t_gsCaptureDepth = 0;

// Widescreen HUD (gsSetHudSqueeze): a game that renders a wider view keeps
// its screen-space overlay at 4:3 in the middle of the screen. Screen-space
// sprites are told apart by depth: textured sprites at the far plane of a
// 16-bit Z buffer, narrower than half the frame (full-screen fades and
// backdrops stay as they are).
std::atomic<float> g_gsHudSqueeze{1.0f};

void squeezeHud(GSPrimitiveBatch &batch)
{
    const float factor = g_gsHudSqueeze.load(std::memory_order_relaxed);
    if (factor >= 1.0f || batch.state.prim.type != GS_PRIM_SPRITE || !batch.state.prim.tme || batch.vertexCount < 2u)
        return;
    const GSVertex &a = batch.vertices[0];
    const GSVertex &b = batch.vertices[1];
    if (a.z < 65535.0 || b.z < 65535.0)
        return;
    const GSContext &ctx = batch.state.context;
    const float frameWidth = static_cast<float>(ctx.frame.fbw * 64u);
    if (std::fabs(static_cast<float>(b.x) - static_cast<float>(a.x)) > frameWidth * 0.5f)
        return;
    const float centre = static_cast<float>(ctx.xyoffset.ofx >> 4) + frameWidth * 0.5f;
    for (uint8_t i = 0; i < 2u; ++i)
    {
        GSVertex &v = batch.vertices[i];
        v.x = static_cast<decltype(v.x)>(centre + (static_cast<float>(v.x) - centre) * factor);
    }
}

// Last value written to each GS register, so a capture can start with the
// state the game set before it (ZBUF, FRAME, TEST... are often set once).
struct GsCaptureShadow
{
    uint64_t value[256]{};
    bool seen[256]{};
};

GsCaptureShadow &gsCaptureShadow()
{
    static GsCaptureShadow shadow;
    return shadow;
}

// Vertex kicks, transfer starts and event registers are not state to replay.
bool gsCapturePreludeReg(uint8_t reg)
{
    return reg != 0x04u && reg != 0x05u && reg != 0x0Cu && reg != 0x0Du && reg != 0x53u && reg != 0x54u &&
           reg != 0x60u && reg != 0x61u && reg != 0x62u;
}

// Counts nesting so only the outermost GS call is recorded.
struct GsCaptureScope
{
    GsCaptureScope() { ++t_gsCaptureDepth; }
    ~GsCaptureScope() { --t_gsCaptureDepth; }
    GsCaptureScope(const GsCaptureScope &) = delete;
    GsCaptureScope &operator=(const GsCaptureScope &) = delete;
};

void gsCapturePut(std::ofstream &out, const void *data, size_t size)
{
    out.write(static_cast<const char *>(data), static_cast<std::streamsize>(size));
}

void gsCaptureVsync(GsCapture &capture, uint64_t tick, const GSRegisters &regs)
{
    const uint8_t kind = kGsCapVsync;
    const uint64_t fields[8] = {tick, regs.pmode, regs.smode2, regs.dispfb1, regs.display1,
                                regs.dispfb2, regs.display2, regs.bgcolor};
    gsCapturePut(capture.out, &kind, 1u);
    gsCapturePut(capture.out, fields, sizeof(fields));
}

// Records one input event. head is a fixed header, data an optional payload
// written after its 32-bit size.
template <typename Snapshot>
void gsCaptureRecord(GSRegisters *regs, Snapshot &&snapshotVram, uint8_t kind, const void *head, size_t headSize,
                     const uint8_t *data, uint32_t dataSize)
{
    GsCapture &capture = gsCapture();
    if (!capture.enabled || capture.done || regs == nullptr || t_gsCaptureDepth != 1)
        return;
    const uint64_t tick = regs->vsyncTick.load(std::memory_order_acquire);
    std::lock_guard<std::mutex> lock(capture.mu);
    if (capture.done)
        return;
    if (!capture.active)
    {
        if (tick < capture.start)
            return;
        std::vector<uint8_t> vram;
        snapshotVram(vram);
        try
        {
            capture.dir = std::filesystem::current_path() / "ps2_debug_dumps" / ("gs_capture_" + std::to_string(tick));
            std::filesystem::create_directories(capture.dir);
            std::ofstream(capture.dir / "vram.bin", std::ios::binary)
                .write(reinterpret_cast<const char *>(vram.data()), static_cast<std::streamsize>(vram.size()));
            capture.out.open(capture.dir / "events.bin", std::ios::binary);
        }
        catch (const std::exception &ex)
        {
            std::cerr << "[gs:capture] failed: " << ex.what() << std::endl;
            capture.done = true;
            return;
        }
        capture.active = true;
        capture.lastTick = tick;
        gsCaptureVsync(capture, tick, *regs);
        const GsCaptureShadow &shadow = gsCaptureShadow();
        for (uint32_t reg = 0u; reg < 256u; ++reg)
        {
            if (!shadow.seen[reg] || !gsCapturePreludeReg(static_cast<uint8_t>(reg)))
                continue;
            const uint8_t prelude[10] = {kGsCapReg, static_cast<uint8_t>(reg)};
            uint8_t event[10];
            std::memcpy(event, prelude, 2u);
            std::memcpy(event + 2, &shadow.value[reg], sizeof(uint64_t));
            gsCapturePut(capture.out, event, sizeof(event));
            ++capture.events;
        }
        std::cerr << "[gs:capture] started at tick " << tick << " in " << capture.dir.string() << std::endl;
    }
    else if (tick != capture.lastTick)
    {
        capture.lastTick = tick;
        gsCaptureVsync(capture, tick, *regs);
        if (++capture.seen >= capture.frames)
        {
            capture.out.close();
            capture.active = false;
            capture.done = true;
            std::cerr << "[gs:capture] wrote " << capture.events << " events, " << capture.seen << " frames" << std::endl;
            return;
        }
    }
    gsCapturePut(capture.out, &kind, 1u);
    if (headSize != 0u)
        gsCapturePut(capture.out, head, headSize);
    if (kind != kGsCapReg && kind != kGsCapClear)
    {
        gsCapturePut(capture.out, &dataSize, sizeof(dataSize));
        if (dataSize != 0u)
            gsCapturePut(capture.out, data, dataSize);
    }
    ++capture.events;
}
} // namespace

int g_gsDirectDraw = 0;
int g_gsVifTris = 0;

namespace
{
struct HierMeshStats
{
    int draws = 0;
    int tme = 0;
    int fst = 0;
    int strips = 0;
    int longEdges = 0;
    float minX = 1.0e9f;
    float maxX = -1.0e9f;
    float minY = 1.0e9f;
    float maxY = -1.0e9f;
    float minS = 1.0e9f;
    float maxS = -1.0e9f;
    float minT = 1.0e9f;
    float maxT = -1.0e9f;
    float minSx = 1.0e9f;
    float maxSx = -1.0e9f;
    float minSy = 1.0e9f;
    float maxSy = -1.0e9f;
    float minQ = 1.0e9f;
    float maxQ = -1.0e9f;
    float minZ = 1.0e30f;
    float maxZ = -1.0e30f;
    int verts = 0;
    int outside = 0;
    int binX[8] = {};
    int binY[8] = {};
    int binZ[8] = {};
    float zAtYMin[8] = {1e30f, 1e30f, 1e30f, 1e30f, 1e30f, 1e30f, 1e30f, 1e30f};
    float zAtYMax[8] = {-1e30f, -1e30f, -1e30f, -1e30f, -1e30f, -1e30f, -1e30f, -1e30f};
} g_hierMesh;
bool g_hierCollect = true;
}

void ps2ResetHierMeshStats()
{
    g_hierMesh = {};
    g_hierMesh.minX = 1.0e9f;
    g_hierMesh.maxX = -1.0e9f;
    g_hierMesh.minY = 1.0e9f;
    g_hierMesh.maxY = -1.0e9f;
    g_hierMesh.minS = 1.0e9f;
    g_hierMesh.maxS = -1.0e9f;
    g_hierMesh.minT = 1.0e9f;
    g_hierMesh.maxT = -1.0e9f;
    g_hierMesh.minSx = 1.0e9f;
    g_hierMesh.maxSx = -1.0e9f;
    g_hierMesh.minSy = 1.0e9f;
    g_hierMesh.maxSy = -1.0e9f;
    g_hierMesh.minQ = 1.0e9f;
    g_hierMesh.maxQ = -1.0e9f;
    g_hierMesh.minZ = 1.0e30f;
    g_hierMesh.maxZ = -1.0e30f;
}

void ps2DumpHierMeshStats(uint32_t bytes)
{
    static int dumped = 0;
    const int n = dumped++;
    if (n >= 24)
    {
        g_hierCollect = false;
        return;
    }
    const HierMeshStats &h = g_hierMesh;
    std::cout << "[kri] hier mesh n " << n << " bytes " << bytes << " draws " << h.draws << " verts " << h.verts
              << " outside " << h.outside << " long " << h.longEdges
              << " screen " << h.minSx << "," << h.minSy << " .. " << h.maxSx << "," << h.maxSy
              << " z " << h.minZ << ".." << h.maxZ
              << " xbins";
    for (int i = 0; i < 8; ++i)
        std::cout << " " << h.binX[i];
    std::cout << " ybins";
    for (int i = 0; i < 8; ++i)
        std::cout << " " << h.binY[i];
    std::cout << " zbins";
    for (int i = 0; i < 8; ++i)
        std::cout << " " << h.binZ[i];
    std::cout << " zat";
    for (int i = 0; i < 8; ++i)
        std::cout << " " << h.zAtYMin[i] << ".." << h.zAtYMax[i];
    std::cout << std::endl;
}
static constexpr uint32_t kNoFbp = 0xFFFFFFFFu;
// The game can leave DISPFB on the buffer it is still drawing; present the
// last scene buffer that a later frame moved away from instead.
static std::atomic<uint32_t> g_gsSceneFbp{kNoFbp};
static std::atomic<uint32_t> g_gsFinishedFbp{kNoFbp};

namespace
{
    static constexpr uint32_t kHostFrameWidth = 640u;

    // Backend queue waits must not run while the GS register lock is held.
    // The window thread needs that lock to publish a frame; holding it across
    // the wait is what makes NOW LOADING show as Not Responding.
    struct StateLockPause
    {
        std::recursive_mutex &mutex;
        explicit StateLockPause(std::recursive_mutex &mutex) : mutex(mutex) { mutex.unlock(); }
        ~StateLockPause() { mutex.lock(); }
    };

    enum class GsTraceKind : uint8_t
    {
        Transfer,
        Image,
        Draw,
        Display,
    };

    struct GsTraceEvent
    {
        uint64_t tick = 0u;
        GsTraceKind kind = GsTraceKind::Transfer;
        GSBitBltBuf bitbltbuf{};
        GSTrxPos trxpos{};
        GSTrxReg trxreg{};
        uint32_t trxdir = 0u;
        uint32_t imageBytes = 0u;
        uint32_t imageWords = 0u;
        uint32_t imageUpperZeroWords = 0u;
        GSPrimReg prim{};
        GSFrameReg frame{};
        GSZbufReg zbuf{};
        GSTex0Reg tex0{};
        uint64_t alpha = 0u;
        uint64_t test = 0u;
        uint64_t clamp = 0u;
        uint8_t vertexCount = 0u;
        std::array<GSVertex, 3> vertices{};
        uint16_t ofx = 0u;
        uint16_t ofy = 0u;
        uint64_t pmode = 0u;
        uint64_t smode2 = 0u;
        uint64_t dispfb1 = 0u;
        uint64_t display1 = 0u;
        uint64_t dispfb2 = 0u;
        uint64_t display2 = 0u;
    };

    // Opt-in with PS2X_GS_TRACE=1; F9 in the runner writes the ring and VRAM.
    struct GsTraceRing
    {
        static constexpr size_t kCapacity = 1u << 16;
        bool enabled = false;
        std::vector<GsTraceEvent> events;
        size_t next = 0u;
        size_t count = 0u;
        GsTraceEvent lastDisplay{};
        bool hasLastDisplay = false;

        GsTraceRing()
        {
            const char *value = std::getenv("PS2X_GS_TRACE");
            enabled = value && value[0] != '\0' && value[0] != '0';
            if (enabled)
                events.resize(kCapacity);
        }

        void push(const GsTraceEvent &event)
        {
            events[next] = event;
            next = (next + 1u) % kCapacity;
            count = std::min(count + 1u, kCapacity);
        }
    };

    GsTraceRing &gsTraceRing()
    {
        static GsTraceRing ring;
        return ring;
    }

    std::atomic<bool> s_gsTraceDumpRequested{false};
    std::atomic<uint64_t> s_gsDrawCount{0};

    void writeGsTraceEvent(std::ostream &out, const GsTraceEvent &e)
    {
        out << e.tick << '\t';
        switch (e.kind)
        {
        case GsTraceKind::Transfer:
            out << "XFER dir=" << e.trxdir
                << " sbp=" << e.bitbltbuf.sbp << " sbw=" << static_cast<uint32_t>(e.bitbltbuf.sbw)
                << " spsm=0x" << std::hex << static_cast<uint32_t>(e.bitbltbuf.spsm) << std::dec
                << " dbp=" << e.bitbltbuf.dbp << " dbw=" << static_cast<uint32_t>(e.bitbltbuf.dbw)
                << " dpsm=0x" << std::hex << static_cast<uint32_t>(e.bitbltbuf.dpsm) << std::dec
                << " ss=" << e.trxpos.ssax << "," << e.trxpos.ssay
                << " ds=" << e.trxpos.dsax << "," << e.trxpos.dsay
                << " posdir=" << static_cast<uint32_t>(e.trxpos.dir)
                << " rr=" << e.trxreg.rrw << "x" << e.trxreg.rrh;
            break;
        case GsTraceKind::Image:
            out << "IMAGE bytes=" << e.imageBytes
                << " words=" << e.imageWords
                << " upperZeroWords=" << e.imageUpperZeroWords
                << " dbp=" << e.bitbltbuf.dbp
                << " dpsm=0x" << std::hex << static_cast<uint32_t>(e.bitbltbuf.dpsm) << std::dec;
            break;
        case GsTraceKind::Draw:
            out << "DRAW prim=" << static_cast<uint32_t>(e.prim.type)
                << " tme=" << e.prim.tme << " abe=" << e.prim.abe << " fst=" << e.prim.fst
                << " iip=" << e.prim.iip << " ctxt=" << e.prim.ctxt
                << " frame=" << e.frame.fbp << "/" << e.frame.fbw << "/0x" << std::hex << static_cast<uint32_t>(e.frame.psm)
                << " fbmsk=0x" << e.frame.fbmsk << std::dec
                << " zbuf=" << e.zbuf.zbp << "/0x" << std::hex << static_cast<uint32_t>(e.zbuf.psm) << std::dec << "/m" << e.zbuf.zmask
                << " tex0=" << e.tex0.tbp0 << "/" << static_cast<uint32_t>(e.tex0.tbw)
                << "/0x" << std::hex << static_cast<uint32_t>(e.tex0.psm) << std::dec
                << "/" << (1u << e.tex0.tw) << "x" << (1u << e.tex0.th)
                << " tcc=" << static_cast<uint32_t>(e.tex0.tcc) << " tfx=" << static_cast<uint32_t>(e.tex0.tfx)
                << " cbp=" << e.tex0.cbp << " cpsm=0x" << std::hex << static_cast<uint32_t>(e.tex0.cpsm) << std::dec
                << " csm=" << static_cast<uint32_t>(e.tex0.csm) << " csa=" << static_cast<uint32_t>(e.tex0.csa)
                << " alpha=0x" << std::hex << e.alpha << " test=0x" << e.test << " clamp=0x" << e.clamp << std::dec
                << " ofs=" << (e.ofx >> 4) << "," << (e.ofy >> 4);
            for (uint8_t i = 0; i < e.vertexCount && i < e.vertices.size(); ++i)
            {
                const GSVertex &v = e.vertices[i];
                out << " v" << static_cast<uint32_t>(i) << "=(" << v.x << "," << v.y
                    << " z=0x" << std::hex << static_cast<uint64_t>(v.z) << std::dec
                    << " uv=" << v.u << "," << v.v
                    << " st=" << v.s << "," << v.t << "," << v.q
                    << " rgba=" << static_cast<uint32_t>(v.r) << "," << static_cast<uint32_t>(v.g) << ","
                    << static_cast<uint32_t>(v.b) << "," << static_cast<uint32_t>(v.a) << ")";
            }
            break;
        case GsTraceKind::Display:
            out << std::hex << "DISPLAY pmode=0x" << e.pmode << " smode2=0x" << e.smode2
                << " dispfb1=0x" << e.dispfb1 << " display1=0x" << e.display1
                << " dispfb2=0x" << e.dispfb2 << " display2=0x" << e.display2 << std::dec;
            break;
        }
        out << '\n';
    }
}

void ps2xRequestGsTraceDump()
{
    s_gsTraceDumpRequested.store(true, std::memory_order_release);
}

uint64_t ps2xGsDrawCount()
{
    return s_gsDrawCount.load(std::memory_order_relaxed);
}

namespace
{
    std::unique_ptr<GSRasterBackend> makeDefaultBackend()
    {
        auto cpu = std::make_unique<GSCpuBackend>();
        if (!GSThreadedBackend::EnabledByEnvironment())
            return cpu;
        return std::make_unique<GSThreadedBackend>(std::move(cpu));
    }

    GSPrimReg decodePrimRegister(uint64_t value)
    {
        GSPrimReg prim{};
        prim.type = static_cast<GSPrimType>(value & 0x7u);
        prim.iip = ((value >> 3) & 1u) != 0u;
        prim.tme = ((value >> 4) & 1u) != 0u;
        prim.fge = ((value >> 5) & 1u) != 0u;
        prim.abe = ((value >> 6) & 1u) != 0u;
        prim.aa1 = ((value >> 7) & 1u) != 0u;
        prim.fst = ((value >> 8) & 1u) != 0u;
        prim.ctxt = ((value >> 9) & 1u) != 0u;
        prim.fix = ((value >> 10) & 1u) != 0u;
        return prim;
    }

    static inline uint64_t loadLE64(const uint8_t *p)
    {
        uint64_t v;
        std::memcpy(&v, p, 8);
        return v;
    }

    struct PackedGifPacketTag
    {
        uint64_t lo = 0u;
        uint64_t hi = 0u;
        uint32_t payloadOffset = 0u;
        uint32_t nloop = 0u;
        uint32_t nreg = 0u;
        uint8_t regs[16]{};
    };

    template <typename Visitor>
    bool visitPackedGifPacket(const uint8_t *data, uint32_t sizeBytes, Visitor &&visitor)
    {
        uint32_t offset = 0u;
        while (offset + 16u <= sizeBytes)
        {
            PackedGifPacketTag tag{};
            tag.lo = loadLE64(data + offset);
            tag.hi = loadLE64(data + offset + 8u);

            const uint8_t flg = static_cast<uint8_t>((tag.lo >> 58u) & 0x3u);
            if (flg != GIF_FMT_PACKED)
                return false;

            tag.nloop = static_cast<uint32_t>(tag.lo & 0x7FFFu);
            tag.nreg = static_cast<uint32_t>((tag.lo >> 60u) & 0xFu);
            if (tag.nreg == 0u)
                tag.nreg = 16u;

            const uint64_t payloadBytes64 =
                static_cast<uint64_t>(tag.nloop) * static_cast<uint64_t>(tag.nreg) * 16ull;
            if (payloadBytes64 > 0xFFFFFFFFull)
                return false;

            offset += 16u;
            const uint32_t payloadBytes = static_cast<uint32_t>(payloadBytes64);
            if (payloadBytes > sizeBytes - offset)
                return false;

            tag.payloadOffset = offset;
            for (uint32_t i = 0u; i < tag.nreg; ++i)
                tag.regs[i] = static_cast<uint8_t>((tag.hi >> (i * 4u)) & 0xFu);

            if (!visitor(tag))
                return false;

            offset += payloadBytes;
        }

        return offset == sizeBytes;
    }

    bool validatePackedGifPacket(const uint8_t *data, uint32_t sizeBytes)
    {
        return visitPackedGifPacket(data, sizeBytes, [](const PackedGifPacketTag &)
                                    { return true; });
    }

    std::atomic<uint32_t> s_debugGifPacketCount{0};
    std::atomic<uint32_t> s_debugGsRegisterCount{0};
    std::atomic<uint32_t> s_debugGsPackedVertexCount{0};
    std::atomic<uint32_t> s_debugGsVertexKickCount{0};
    std::atomic<uint32_t> s_debugCopyRegCount{0};
    std::atomic<uint32_t> s_debugTexaWriteCount{0};
    std::atomic<uint32_t> s_debugCvFontUploadCount{0};
    std::atomic<uint32_t> s_debugLocalCopyCount{0};
}


GS::GS()
    : m_backend(makeDefaultBackend())
{
    reset();
}

namespace
{
    GS *g_latchGs = nullptr;
}

// ps2_memory.cpp's GS stage, after it applies a queued DISPFB1 write.
void ps2xGsLatchPresent(uint32_t fbp)
{
    if (g_latchGs)
        g_latchGs->latchPresent(fbp);
}

void GS::latchPresent(uint32_t fbp)
{
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    if (m_backend)
        m_backend->LatchPresent(fbp);
}

void GS::init(uint8_t *vram, uint32_t vramSize, GSRegisters *privRegs)
{
    g_latchGs = this;
    m_localMemoryStorage = vram;
    m_localMemorySize = vramSize;
    m_privRegs = privRegs;
    if (!m_backend)
        m_backend = makeDefaultBackend();
    m_backend->Initialize(vram, vramSize);
    reset();
}

void GS::reset()
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    std::memset(m_ctx, 0, sizeof(m_ctx));
    m_prim = {};
    m_primRegister = {};
    m_prmodeRegister = {};
    m_curR = 0x80;
    m_curG = 0x80;
    m_curB = 0x80;
    m_curA = 0x80;
    m_curQ = 1.0f;
    m_curS = 0.0f;
    m_curT = 0.0f;
    m_curU = 0;
    m_curV = 0;
    m_curFog = 0;
    m_fogR = 0;
    m_fogG = 0;
    m_fogB = 0;
    m_prmodecont = true;
    m_pabe = false;
    m_scanmsk = 0u;
    m_dimx = 0u;
    m_dthe = 0u;
    m_colclamp = 0u;
    m_texa = {0u, false, 0u};
    m_texclut = {0u, 0u, 0u};
    m_bitbltbuf = {};
    m_trxpos = {};
    m_trxreg = {};
    m_trxdir = 3;
    m_vtxCount = 0;
    m_vtxIndex = 0;
    m_preferredDisplaySourceFrame = {};
    m_preferredDisplayDestFbp = 0;
    m_hasPreferredDisplaySource = false;
    if (m_backend)
    {
        m_backend->Flush();
        m_backend->Sync(GSSyncReason::Reset);
        m_backend->Reset();
    }
    {
        std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
        m_hostPresentationFrame.clear();
        m_hostPresentationWidth = 0u;
        m_hostPresentationHeight = 0u;
        m_hostPresentationDisplayFbp = 0u;
        m_hostPresentationSourceFbp = 0u;
        m_hostPresentationUsedPreferred = false;
        m_hasHostPresentationFrame = false;
    }

    m_debugHistoryWrite = 0;
    m_debugHistoryCount = 0;
    m_debugNextSeq = 1;
    m_debugFrameIndex = 0;
    m_debugLastVsyncTick = UINT64_MAX;

    for (int i = 0; i < 2; ++i)
    {
        m_ctx[i].frame.fbw = 10;
        m_ctx[i].scissor = {0, 639, 0, 447};
        m_ctx[i].xyoffset = {0, 0};
    }
}

GSContext &GS::activeContext()
{
    return m_ctx[m_prim.ctxt ? 1 : 0];
}

void GS::snapshotVRAM()
{
    // Presentation/debug snapshots run outside m_stateMutex so the EE can keep
    // feeding the GS while a backend performs host-side conversion. Keep the
    // selected backend alive and unswappable for the duration of the call.
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    if (!m_backend)
        return;
    std::vector<uint8_t> snapshot;
    m_backend->Sync(GSSyncReason::DebugReadback);
    m_backend->SnapshotVram(snapshot);
    std::lock_guard<std::mutex> lock(m_snapshotMutex);
    m_displaySnapshot.swap(snapshot);
}

const uint8_t *GS::lockDisplaySnapshot(uint32_t &outSize)
{
    m_snapshotMutex.lock();
    if (m_displaySnapshot.empty())
    {
        outSize = 0;
        return nullptr;
    }

    outSize = static_cast<uint32_t>(m_displaySnapshot.size());
    return m_displaySnapshot.data();
}

GSDebugSnapshot GS::getDebugSnapshot() const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);

    GSDebugSnapshot snapshot{};
    snapshot.ctx[0] = m_ctx[0];
    snapshot.ctx[1] = m_ctx[1];
    snapshot.prim = m_prim;
    snapshot.texa = m_texa;
    snapshot.texclut = m_texclut;
    snapshot.scanmsk = m_scanmsk;
    snapshot.dimx = m_dimx;
    snapshot.dthe = m_dthe;
    snapshot.colclamp = m_colclamp;
    snapshot.bitbltbuf = m_bitbltbuf;
    snapshot.trxpos = m_trxpos;
    snapshot.trxreg = m_trxreg;
    const GSTransferSnapshot transfer = m_backend ? m_backend->GetTransferSnapshot() : GSTransferSnapshot{};
    snapshot.trxdir = transfer.direction;
    snapshot.transferX = transfer.x;
    snapshot.transferY = transfer.y;
    snapshot.transferTotalPixels = transfer.totalPixels;
    snapshot.transferCopiedPixels = transfer.copiedPixels;
    snapshot.lastDisplayBaseBytes = m_lastDisplayBaseBytes;
    snapshot.preferredDisplaySourceFrame = m_preferredDisplaySourceFrame;
    snapshot.preferredDisplayDestFbp = m_preferredDisplayDestFbp;
    snapshot.hasPreferredDisplaySource = m_hasPreferredDisplaySource;
    {
        std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
        snapshot.hostPresentationWidth = m_hostPresentationWidth;
        snapshot.hostPresentationHeight = m_hostPresentationHeight;
        snapshot.hostPresentationDisplayFbp = m_hostPresentationDisplayFbp;
        snapshot.hostPresentationSourceFbp = m_hostPresentationSourceFbp;
        snapshot.hostPresentationUsedPreferred = m_hostPresentationUsedPreferred;
        snapshot.hasHostPresentationFrame = m_hasHostPresentationFrame;
    }
    snapshot.localToHostPendingBytes = transfer.localToHostPendingBytes;
    return snapshot;
}

std::vector<GSDebugHistoryEntry> GS::getDebugHistory() const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);

    std::vector<GSDebugHistoryEntry> out;
    out.reserve(m_debugHistoryCount);
    const size_t first = (m_debugHistoryWrite + kDebugHistoryCapacity - m_debugHistoryCount) % kDebugHistoryCapacity;
    for (size_t i = 0; i < m_debugHistoryCount; ++i)
    {
        out.push_back(m_debugHistory[(first + i) % kDebugHistoryCapacity]);
    }
    return out;
}

void GS::clearDebugHistory()
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    m_debugHistoryWrite = 0;
    m_debugHistoryCount = 0;
    m_debugNextSeq = 1;
    m_debugFrameIndex = 0;
    m_debugLastVsyncTick = UINT64_MAX;
}

bool GS::isDebugHistoryPaused() const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_debugHistoryPaused;
}

void GS::setDebugHistoryPaused(bool paused)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    m_debugHistoryPaused = paused;
}

GSDebugHistoryEntry GS::makeDebugEventUnlocked(GSDebugEventKind kind) const
{
    GSDebugHistoryEntry entry{};
    entry.kind = kind;
    entry.prim = m_prim;
    const uint32_t ci = m_prim.ctxt ? 1u : 0u;
    entry.frame = m_ctx[ci].frame;
    entry.zbuf = m_ctx[ci].zbuf;
    entry.tex0 = m_ctx[ci].tex0;
    entry.scissor = m_ctx[ci].scissor;
    entry.test = m_ctx[ci].test;
    entry.alpha = m_ctx[ci].alpha;
    entry.bitbltbuf = m_bitbltbuf;
    entry.trxpos = m_trxpos;
    entry.trxreg = m_trxreg;
    const GSTransferSnapshot transfer = m_backend ? m_backend->GetTransferSnapshot() : GSTransferSnapshot{};
    entry.trxdir = transfer.direction;
    entry.transferPixels = transfer.totalPixels;
    return entry;
}

void GS::recordDebugEventUnlocked(GSDebugHistoryEntry entry)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    const uint64_t tick = m_privRegs ? m_privRegs->vsyncTick.load(std::memory_order_acquire) : 0u;
    if (m_debugLastVsyncTick == UINT64_MAX)
    {
        m_debugLastVsyncTick = tick;
    }
    else if (tick != m_debugLastVsyncTick)
    {
        ++m_debugFrameIndex;
        m_debugLastVsyncTick = tick;
    }

    entry.seq = m_debugNextSeq++;
    entry.vsyncTick = tick;
    entry.frameIndex = m_debugFrameIndex;

    m_debugHistory[m_debugHistoryWrite] = entry;
    m_debugHistoryWrite = (m_debugHistoryWrite + 1u) % kDebugHistoryCapacity;
    if (m_debugHistoryCount < kDebugHistoryCapacity)
    {
        ++m_debugHistoryCount;
    }
}

void GS::recordGifTagDebugEventUnlocked(uint32_t sizeBytes, uint32_t nloop, uint8_t flg, uint32_t nreg)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::GifTag);
    entry.gifSizeBytes = sizeBytes;
    entry.gifNloop = nloop;
    entry.gifFlg = flg;
    entry.gifNreg = static_cast<uint8_t>(std::min<uint32_t>(nreg, 16u));
    recordDebugEventUnlocked(entry);
}

void GS::recordRegisterDebugEventUnlocked(uint8_t regAddr, uint64_t value)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    switch (regAddr)
    {
    case GS_REG_PRIM:
    case GS_REG_TEX0_1:
    case GS_REG_TEX0_2:
    case GS_REG_TEX2_1:
    case GS_REG_TEX2_2:
    case GS_REG_TEXA:
    case GS_REG_TEXCLUT:
    case GS_REG_FRAME_1:
    case GS_REG_FRAME_2:
    case GS_REG_ZBUF_1:
    case GS_REG_ZBUF_2:
    case GS_REG_ALPHA_1:
    case GS_REG_ALPHA_2:
    case GS_REG_TEST_1:
    case GS_REG_TEST_2:
    case GS_REG_SCISSOR_1:
    case GS_REG_SCISSOR_2:
    case GS_REG_XYOFFSET_1:
    case GS_REG_XYOFFSET_2:
    case GS_REG_BITBLTBUF:
    case GS_REG_TRXPOS:
    case GS_REG_TRXREG:
    case GS_REG_TRXDIR:
        break;
    default:
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Register);
    entry.reg = regAddr;
    entry.regValue = value;
    recordDebugEventUnlocked(entry);
}

void GS::recordDrawDebugEventUnlocked(int vertexCount)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    if (vertexCount <= 0)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Draw);
    entry.vertexCount = static_cast<uint32_t>(vertexCount);

    const int count = std::min(vertexCount, kMaxVerts);
    entry.xMin = entry.xMax = m_vtxQueue[0].x;
    entry.yMin = entry.yMax = m_vtxQueue[0].y;
    entry.zMin = entry.zMax = m_vtxQueue[0].z;
    entry.aMin = entry.aMax = m_vtxQueue[0].a;

    for (int i = 1; i < count; ++i)
    {
        const GSVertex &v = m_vtxQueue[i];
        entry.xMin = std::min(entry.xMin, v.x);
        entry.xMax = std::max(entry.xMax, v.x);
        entry.yMin = std::min(entry.yMin, v.y);
        entry.yMax = std::max(entry.yMax, v.y);
        entry.zMin = std::min(entry.zMin, v.z);
        entry.zMax = std::max(entry.zMax, v.z);
        entry.aMin = std::min(entry.aMin, v.a);
        entry.aMax = std::max(entry.aMax, v.a);
    }

    recordDebugEventUnlocked(entry);
}

void GS::recordTransferDebugEventUnlocked()
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Transfer);
    entry.transferPixels = m_backend ? m_backend->GetTransferSnapshot().totalPixels : 0u;
    recordDebugEventUnlocked(entry);
}

void GS::recordPresentDebugEventUnlocked(uint32_t displayFbp, uint32_t sourceFbp, uint32_t width, uint32_t height, bool usedPreferred)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Present);
    entry.displayFbp = displayFbp;
    entry.sourceFbp = sourceFbp;
    entry.width = width;
    entry.height = height;
    entry.usedPreferred = usedPreferred;
    recordDebugEventUnlocked(entry);
}

bool GS::getPreferredDisplaySource(GSFrameReg &outSource, uint32_t &outDestFbp) const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (!m_hasPreferredDisplaySource)
    {
        outSource = {};
        outDestFbp = 0u;
        return false;
    }

    outSource = m_preferredDisplaySourceFrame;
    outDestFbp = m_preferredDisplayDestFbp;
    return true;
}

void GS::unlockDisplaySnapshot()
{
    m_snapshotMutex.unlock();
}

uint32_t GS::getLastDisplayBaseBytes() const
{
    return m_lastDisplayBaseBytes;
}

void GS::refreshDisplaySnapshot()
{
    snapshotVRAM();
}

GSPresentationRequest GS::buildPresentationRequestUnlocked() const
{
    GSPresentationRequest request{};
    if (!m_privRegs)
        return request;
    request.pmode = m_privRegs->pmode;
    request.smode2 = m_privRegs->smode2;
    request.dispfb1 = m_privRegs->dispfb1;
    request.display1 = m_privRegs->display1;
    request.dispfb2 = m_privRegs->dispfb2;
    request.display2 = m_privRegs->display2;
    request.bgcolor = m_privRegs->bgcolor;
    request.vsyncTick = m_privRegs->vsyncTick.load(std::memory_order_acquire);
    request.contextFrames[0] = m_ctx[0].frame;
    request.contextFrames[1] = m_ctx[1].frame;
    request.preferredSource = m_preferredDisplaySourceFrame;
    request.preferredDestFbp = m_preferredDisplayDestFbp;
    request.hasPreferredSource = m_hasPreferredDisplaySource;
    return request;
}

void GS::latchHostPresentationFrame()
{
    static GSPresentationRequest cached{};
    static bool haveCached = false;
    GSPresentationRequest request{};
    bool haveRequest = false;
    {
        std::unique_lock<std::recursive_mutex> lock(m_stateMutex, std::try_to_lock);
        if (!lock.owns_lock())
        {
            if (!haveCached)
                return;
            request = cached;
            haveRequest = true;
        }
        else if (!m_backend || !m_privRegs)
        {
            std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
            m_hostPresentationFrame.clear();
            m_hasHostPresentationFrame = false;
            m_hostPresentationWidth = m_hostPresentationHeight = 0u;
            return;
        }
        else
        {
        request = buildPresentationRequestUnlocked();
        cached = request;
        haveCached = true;
        haveRequest = true;

        GsTraceRing &ring = gsTraceRing();
        if (ring.enabled)
        {
            GsTraceEvent event{};
            event.tick = request.vsyncTick;
            event.kind = GsTraceKind::Display;
            event.pmode = request.pmode;
            event.smode2 = request.smode2;
            event.dispfb1 = request.dispfb1;
            event.display1 = request.display1;
            event.dispfb2 = request.dispfb2;
            event.display2 = request.display2;
            const GsTraceEvent &last = ring.lastDisplay;
            if (!ring.hasLastDisplay || last.pmode != event.pmode || last.smode2 != event.smode2 ||
                last.dispfb1 != event.dispfb1 || last.display1 != event.display1 ||
                last.dispfb2 != event.dispfb2 || last.display2 != event.display2)
            {
                ring.push(event);
                ring.lastDisplay = event;
                ring.hasLastDisplay = true;
            }
        }

        static const uint64_t s_autoDumpEvery = []() -> uint64_t
        {
            const char *value = std::getenv("PS2X_GS_DUMP_EVERY");
            return value ? std::strtoull(value, nullptr, 10) : 0u;
        }();
        static uint64_t s_nextAutoDumpTick = 0u;
        if (s_autoDumpEvery != 0u && request.vsyncTick >= s_nextAutoDumpTick)
        {
            s_nextAutoDumpTick = request.vsyncTick + s_autoDumpEvery;
            s_gsTraceDumpRequested.store(true, std::memory_order_release);
        }

        if (s_gsTraceDumpRequested.exchange(false, std::memory_order_acq_rel))
        {
            std::vector<uint8_t> vram;
            {
                std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
                if (m_backend)
                    m_backend->SnapshotVram(vram);
            }
            try
            {
                const std::filesystem::path dir = std::filesystem::current_path() / "ps2_debug_dumps" /
                                                  ("gs_tick_" + std::to_string(request.vsyncTick));
                std::filesystem::create_directories(dir);
                std::ofstream(dir / "vram.bin", std::ios::binary)
                    .write(reinterpret_cast<const char *>(vram.data()), static_cast<std::streamsize>(vram.size()));

                std::ofstream regs(dir / "regs.txt");
                regs << std::hex
                     << "PMODE 0x" << request.pmode << "\nSMODE2 0x" << request.smode2
                     << "\nDISPFB1 0x" << request.dispfb1 << "\nDISPLAY1 0x" << request.display1
                     << "\nDISPFB2 0x" << request.dispfb2 << "\nDISPLAY2 0x" << request.display2
                     << "\nBGCOLOR 0x" << request.bgcolor << std::dec
                     << "\nTICK " << request.vsyncTick << "\n";
                for (int i = 0; i < 2; ++i)
                {
                    const GSContext &c = m_ctx[i];
                    regs << "CTX" << i << " FRAME " << c.frame.fbp << "/" << c.frame.fbw << "/0x" << std::hex
                         << static_cast<uint32_t>(c.frame.psm) << std::dec
                         << " ZBUF " << c.zbuf.zbp << "/0x" << std::hex << static_cast<uint32_t>(c.zbuf.psm) << std::dec
                         << " TEX0 " << c.tex0.tbp0 << "/" << static_cast<uint32_t>(c.tex0.tbw) << "/0x" << std::hex
                         << static_cast<uint32_t>(c.tex0.psm) << std::dec << "\n";
                }

                std::ofstream trace(dir / "trace.txt");
                if (!ring.enabled)
                    trace << "trace disabled: set PS2X_GS_TRACE=1 before starting the runner\n";
                const size_t start = (ring.next + GsTraceRing::kCapacity - ring.count) % GsTraceRing::kCapacity;
                for (size_t i = 0; i < ring.count; ++i)
                    writeGsTraceEvent(trace, ring.events[(start + i) % GsTraceRing::kCapacity]);
                std::cerr << "[gs:dump] wrote " << dir.string() << std::endl;
            }
            catch (const std::exception &ex)
            {
                std::cerr << "[gs:dump] failed: " << ex.what() << std::endl;
            }
        }
        }
    }

    if (!haveRequest)
        return;

#if defined(_WIN32) || defined(PS2X_X11)
    // PS2X_GS_GPU_PRESENT=0 keeps GPU drawing but presents through the
    // backend's full display path (PMODE merge, both read circuits).
    static const bool s_gpuPresent = []()
    {
        const char *value = std::getenv("PS2X_GS_GPU_PRESENT");
        return !(value && value[0] == '0');
    }();
    GsGpuRaster *presentGpu = s_gpuPresent ? GsGpuPublished() : nullptr;
    if (GsGpuRaster *gpu = presentGpu)
    {
        const uint32_t dw = static_cast<uint32_t>((request.display1 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((request.display1 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((request.display1 >> 23) & 0x0Fu);
        uint32_t width = magh < 16u ? (dw + 1u) / (magh + 1u) : 0u;
        uint32_t height = dh + 1u;
        if (width < 64u || height < 64u)
        {
            width = 640u;
            height = 448u;
        }
        static uint32_t lockedW = 0u;
        if (lockedW == 0u)
        {
            for (const GSContext &ctx : m_ctx)
            {
                const uint32_t frameW = ctx.frame.fbw * 64u;
                const uint32_t scissorW = ctx.scissor.x1 > ctx.scissor.x0
                                              ? static_cast<uint32_t>(ctx.scissor.x1 - ctx.scissor.x0) + 1u
                                              : 0u;
                if (ctx.frame.fbw == 8u && scissorW >= 400u && frameW >= scissorW)
                    lockedW = scissorW;
            }
        }
        if (lockedW >= 256u && lockedW < width)
            width = lockedW;
        uint32_t fbp = static_cast<uint32_t>(request.dispfb1 & 0x1FFu);
        if (const uint32_t finished = g_gsFinishedFbp.load(std::memory_order_relaxed); finished != kNoFbp)
            fbp = finished;
        // Both read circuits on the same buffer, blended at a fixed ALP: the
        // usual anti-flicker setup (Kri: circuit 2 one line lower, ~50%).
        GsGpuRaster::PresentMerge merge{};
        {
            const uint64_t pmode = request.pmode;
            const bool en1 = (pmode & 1u) != 0u;
            const bool en2 = (pmode & 2u) != 0u;
            const bool fixedAlpha = (pmode & 0x20u) != 0u;
            const bool background = (pmode & 0x80u) != 0u;
            const uint64_t sameMask = 0x1FFull | (0x3Full << 9) | (0x1Full << 15) | (0x7FFull << 32);
            if (en1 && en2 && fixedAlpha && !background &&
                (request.dispfb1 & sameMask) == (request.dispfb2 & sameMask))
            {
                const int dby1 = static_cast<int>((request.dispfb1 >> 43) & 0x7FFu);
                const int dby2 = static_cast<int>((request.dispfb2 >> 43) & 0x7FFu);
                merge.offsetY = dby2 - dby1;
                merge.alpha = static_cast<float>((pmode >> 8) & 0xFFu) / 255.0f;
            }
        }
        gpu->SetPresentMerge(merge);
        if (width >= 64u && height >= 64u &&
            gpu->PresentFrame(GsGpuHostWindow(), fbp, width, height))
        {
            GsGpuNotePresented();
            return;
        }
    }
#endif

    PresentationFrame frame{};
    {
        std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
        if (m_backend)
        {
            // Do not Drain here: that freezes the window again.
            m_backend->Flush();
            frame = m_backend->Present(request);
        }
    }

    const bool hasFrame = static_cast<bool>(frame);
    if (hasFrame)
    {
        const uint32_t displayFbp = frame.displayFbp;
        const uint32_t sourceFbp = frame.sourceFbp;
        const uint32_t width = frame.width;
        const uint32_t height = frame.height;
        const bool usedPreferred = frame.usedPreferred;

        // Opt-in: PS2X_FRAME_DUMP_EVERY=N writes every Nth presented frame as a PPM.
        static const uint64_t s_frameDumpEvery = []() -> uint64_t
        {
            const char *value = std::getenv("PS2X_FRAME_DUMP_EVERY");
            return value ? std::strtoull(value, nullptr, 10) : 0u;
        }();
        static uint64_t s_nextFrameDumpTick = 0u;
        if (s_frameDumpEvery != 0u && request.vsyncTick >= s_nextFrameDumpTick &&
            frame.pixels.size() >= static_cast<size_t>(kHostFrameWidth) * height * 4u)
        {
            s_nextFrameDumpTick = request.vsyncTick + s_frameDumpEvery;
            try
            {
                const std::filesystem::path dir = std::filesystem::current_path() / "ps2_debug_dumps" / "frames";
                std::filesystem::create_directories(dir);
                std::ofstream out(dir / ("frame_" + std::to_string(request.vsyncTick) + ".ppm"), std::ios::binary);
                out << "P6\n" << width << " " << height << "\n255\n";
                std::vector<char> rgb(static_cast<size_t>(width) * height * 3u);
                for (size_t y = 0; y < height; ++y)
                {
                    for (size_t x = 0; x < width; ++x)
                    {
                        const size_t src = (y * kHostFrameWidth + x) * 4u;
                        const size_t dst = (y * width + x) * 3u;
                        rgb[dst + 0] = static_cast<char>(frame.pixels[src + 0]);
                        rgb[dst + 1] = static_cast<char>(frame.pixels[src + 1]);
                        rgb[dst + 2] = static_cast<char>(frame.pixels[src + 2]);
                    }
                }
                out.write(rgb.data(), static_cast<std::streamsize>(rgb.size()));
            }
            catch (const std::exception &ex)
            {
                std::cerr << "[frame:dump] failed: " << ex.what() << std::endl;
            }
        }
        {
            std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
            m_hostPresentationFrame = std::move(frame.pixels);
            m_hostPresentationWidth = width;
            m_hostPresentationHeight = height;
            m_hostPresentationDisplayFbp = displayFbp;
            m_hostPresentationSourceFbp = sourceFbp;
            m_hostPresentationUsedPreferred = usedPreferred;
            m_hasHostPresentationFrame = true;
        }

        std::unique_lock<std::recursive_mutex> lock(m_stateMutex, std::try_to_lock);
        if (lock.owns_lock())
            recordPresentDebugEventUnlocked(displayFbp, sourceFbp, width, height, usedPreferred);
    }
}

bool GS::copyLatchedHostPresentationFrame(std::vector<uint8_t> &outPixels,
                                          uint32_t &outWidth,
                                          uint32_t &outHeight,
                                          uint32_t *outDisplayFbp,
                                          uint32_t *outSourceFbp,
                                          bool *outUsedPreferred) const
{
    std::lock_guard<std::mutex> lock(m_presentationMutex);
    if (!m_hasHostPresentationFrame || m_hostPresentationFrame.empty())
    {
        outPixels.clear();
        outWidth = 0u;
        outHeight = 0u;
        if (outDisplayFbp)
            *outDisplayFbp = 0u;
        if (outSourceFbp)
            *outSourceFbp = 0u;
        if (outUsedPreferred)
            *outUsedPreferred = false;
        return false;
    }

    outWidth = m_hostPresentationWidth;
    outHeight = m_hostPresentationHeight;
    if (outDisplayFbp)
        *outDisplayFbp = m_hostPresentationDisplayFbp;
    if (outSourceFbp)
        *outSourceFbp = m_hostPresentationSourceFbp;
    if (outUsedPreferred)
        *outUsedPreferred = m_hostPresentationUsedPreferred;

    const size_t packedRowBytes = static_cast<size_t>(outWidth) * 4u;
    outPixels.resize(packedRowBytes * static_cast<size_t>(outHeight));
    if (outWidth != 0u && outHeight != 0u)
    {
        const size_t sourceRowBytes = static_cast<size_t>(kHostFrameWidth) * 4u;
        for (uint32_t y = 0; y < outHeight; ++y)
        {
            const size_t srcOffset = static_cast<size_t>(y) * sourceRowBytes;
            const size_t dstOffset = static_cast<size_t>(y) * packedRowBytes;
            if (srcOffset + packedRowBytes > m_hostPresentationFrame.size() ||
                dstOffset + packedRowBytes > outPixels.size())
            {
                outPixels.clear();
                outWidth = 0u;
                outHeight = 0u;
                if (outDisplayFbp)
                    *outDisplayFbp = 0u;
                if (outSourceFbp)
                    *outSourceFbp = 0u;
                if (outUsedPreferred)
                    *outUsedPreferred = false;
                return false;
            }

            std::memcpy(outPixels.data() + dstOffset,
                        m_hostPresentationFrame.data() + srcOffset,
                        packedRowBytes);
        }
    }
    return true;
}

void GS::noteGsIdleWait(uint64_t csrBits)
{
    m_gsIdleWait = true;
    m_gsIdleBits |= csrBits;
}

void GS::flushGsIdleWait()
{
    if (!m_gsIdleWait)
        return;
    m_gsIdleWait = false;
    const uint64_t bits = m_gsIdleBits;
    m_gsIdleBits = 0;
    if (m_backend)
        m_backend->WaitIdle();
    if (m_privRegs != nullptr && bits != 0u)
        m_privRegs->csr.fetch_or(bits, std::memory_order_release);
}

void GS::processGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    GsCaptureScope captureScope;
    gsCaptureRecord(m_privRegs, [this](std::vector<uint8_t> &vram)
                    {
                        std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
                        if (m_backend)
                            m_backend->SnapshotVram(vram);
                    }, kGsCapGif, nullptr, 0u, data, sizeBytes);
    struct IdleFlush
    {
        GS &gs;
        ~IdleFlush()
        {
            gs.m_deferGsIdle = false;
            gs.flushGsIdleWait();
        }
    } idleFlush{*this};
    m_deferGsIdle = true;
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (!data || sizeBytes < 16 || !m_backend)
        return;

    if (tryProcessNativeImageUploadPacket(data, sizeBytes))
        return;

    PS2_IF_AGRESSIVE_LOGS({
        const uint32_t packetIndex = s_debugGifPacketCount.fetch_add(1, std::memory_order_relaxed);
        if (packetIndex < 48u)
        {
            const uint64_t tagLo = loadLE64(data);
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;
            RUNTIME_LOG("[gs:gif] idx=" << packetIndex
                                        << " size=" << sizeBytes
                                        << " nloop=" << nloop
                                        << " flg=" << static_cast<uint32_t>(flg)
                                        << " nreg=" << nreg
                                        << " ctx0fbp=" << m_ctx[0].frame.fbp
                                        << " ctx1fbp=" << m_ctx[1].frame.fbp
                                        << std::endl);
        }
    });

    uint32_t offset = 0;
    // Packed triangle packets are one GIF tag of ST/RGBA/XYZ2. Submitting each
    // triangle locked the GS queue; the whole tag is one draw state.
    const auto consumeFastPackedTriangles = [&](uint32_t nloop, uint32_t nreg, const uint8_t *packetRegs) -> bool
    {
        bool triangle = m_prim.type == GS_PRIM_TRIANGLE;
        bool strip = m_prim.type == GS_PRIM_TRISTRIP;
        bool fan = m_prim.type == GS_PRIM_TRIFAN;
        static const bool s_enabled = []
        {
            const char *value = std::getenv("PS2X_GS_PACKED_FAST"); // =0: register by register
            return !(value && value[0] == '0');
        }();
        // g_hierCollect is on from the start but only counts while g_gsVifTris
        // is set; alone it must not keep every packet off this path.
        if (!s_enabled || gsTraceRing().enabled || (g_gsVifTris != 0 && g_hierCollect) || !m_debugHistoryPaused ||
            (!triangle && !strip && !fan))
            return false;
        for (uint32_t i = 0; i < nreg; ++i)
        {
            const uint8_t reg = packetRegs[i];
            if (reg != 0x00u && reg != 0x01u && reg != 0x02u && reg != 0x03u && reg != 0x04u &&
                reg != 0x05u && reg != 0x0Au && reg != 0x0Eu && reg != 0x0Fu)
                return false;
        }
        const uint64_t payloadBytes = static_cast<uint64_t>(nloop) * nreg * 16ull;
        if (payloadBytes > sizeBytes - offset)
            return false;

        const GSContext &ctx = m_ctx[m_prim.ctxt ? 1 : 0];
        const bool scene = ctx.frame.fbw == 8u && ctx.scissor.x1 >= 400u && ctx.scissor.y1 >= 400u;
        static const bool rawScene = []
        {
            const char *value = std::getenv("PS2X_KRI_RAW");
            return !value || value[0] != '0';
        }();
        const bool skip = !rawScene && g_gsDirectDraw == 0 && scene;

        static std::vector<GSVertex> drawn;
        drawn.clear();
        if (!skip && drawn.capacity() < nloop)
            drawn.reserve(static_cast<size_t>(nloop));
        const auto emit = [&](uint16_t x, uint16_t y, double z, uint8_t fog, bool drawing)
        {
            GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
            vtx.x = static_cast<float>(x) / 16.0f;
            vtx.y = static_cast<float>(y) / 16.0f;
            vtx.z = z;
            vtx.r = m_curR;
            vtx.g = m_curG;
            vtx.b = m_curB;
            vtx.a = m_curA;
            vtx.q = m_curQ;
            vtx.s = m_curS;
            vtx.t = m_curT;
            vtx.u = m_curU;
            vtx.v = m_curV;
            vtx.fog = fog;
            ++m_vtxCount;
            ++m_vtxIndex;
            if (m_vtxCount < 3)
                return;
            if (drawing && !skip)
            {
                drawn.push_back(m_vtxQueue[0]);
                drawn.push_back(m_vtxQueue[1]);
                drawn.push_back(m_vtxQueue[2]);
            }
            if (triangle)
                m_vtxCount = 0;
            else if (strip)
            {
                m_vtxQueue[0] = m_vtxQueue[1];
                m_vtxQueue[1] = m_vtxQueue[2];
                m_vtxCount = 2;
            }
            else
            {
                m_vtxQueue[1] = m_vtxQueue[2];
                m_vtxCount = 2;
            }
        };

        const auto flush = [&]()
        {
            if (drawn.empty() || m_backend == nullptr)
            {
                drawn.clear();
                return;
            }
            const GSPrimitiveBatch built = buildDrawBatch(0);
            updatePreferredDisplaySourceForDraw(built);
            const GSDrawState &state = built.state;
            const GSContext &now = state.context;
            if (now.frame.fbw == 8u && now.scissor.x1 >= 400u && now.scissor.y1 >= 400u)
            {
                const uint32_t drawing = now.frame.fbp;
                const uint32_t previous = g_gsSceneFbp.load(std::memory_order_relaxed);
                if (previous != drawing)
                {
                    if (previous != kNoFbp)
                        g_gsFinishedFbp.store(previous, std::memory_order_relaxed);
                    g_gsSceneFbp.store(drawing, std::memory_order_relaxed);
                }
            }
            s_gsDrawCount.fetch_add(static_cast<uint64_t>(drawn.size() / 3u), std::memory_order_relaxed);
            StateLockPause pause(m_stateMutex);
            if (auto *threaded = dynamic_cast<GSThreadedBackend *>(m_backend.get()))
                threaded->SubmitTriangles(state, drawn.data(), static_cast<uint32_t>(drawn.size()));
            else
            {
                GSPrimitiveBatch batch;
                batch.state = state;
                batch.vertexCount = 3u;
                for (size_t i = 0; i + 2u < drawn.size(); i += 3u)
                {
                    batch.vertices[0] = drawn[i];
                    batch.vertices[1] = drawn[i + 1u];
                    batch.vertices[2] = drawn[i + 2u];
                    m_backend->Submit(batch);
                }
            }
            drawn.clear();
        };

        for (uint32_t loop = 0; loop < nloop; ++loop)
        {
            for (uint32_t r = 0; r < nreg; ++r)
            {
                const uint64_t lo = loadLE64(data + offset);
                const uint64_t hi = loadLE64(data + offset + 8);
                offset += 16;
                switch (packetRegs[r])
                {
                case 0x00u:
                case 0x0Eu:
                    flush();
                    if (packetRegs[r] == 0x00u)
                        writeRegisterUnlocked(GS_REG_PRIM, lo & 0x7FFu);
                    else
                        writeRegisterUnlocked(static_cast<uint8_t>(hi & 0xFFu), lo);
                    triangle = m_prim.type == GS_PRIM_TRIANGLE;
                    strip = m_prim.type == GS_PRIM_TRISTRIP;
                    fan = m_prim.type == GS_PRIM_TRIFAN;
                    break;
                case 0x01u:
                    m_curR = static_cast<uint8_t>(lo & 0xFF);
                    m_curG = static_cast<uint8_t>((lo >> 32) & 0xFF);
                    m_curB = static_cast<uint8_t>(hi & 0xFF);
                    m_curA = static_cast<uint8_t>((hi >> 32) & 0xFF);
                    break;
                case 0x02u:
                {
                    const uint32_t sBits = static_cast<uint32_t>(lo & 0xFFFFFFFF);
                    const uint32_t tBits = static_cast<uint32_t>((lo >> 32) & 0xFFFFFFFF);
                    const uint32_t qBits = static_cast<uint32_t>(hi & 0xFFFFFFFF);
                    std::memcpy(&m_curS, &sBits, 4);
                    std::memcpy(&m_curT, &tBits, 4);
                    std::memcpy(&m_curQ, &qBits, 4);
                    if (m_curQ == 0.0f)
                        m_curQ = 1.0f;
                    break;
                }
                case 0x03u:
                    m_curU = static_cast<uint16_t>(lo & 0x3FFFu);
                    m_curV = static_cast<uint16_t>((lo >> 32) & 0x3FFFu);
                    break;
                case 0x04u:
                    if (!triangle && !strip && !fan)
                    {
                        writeRegisterPacked(0x04u, lo, hi);
                        break;
                    }
                    emit(static_cast<uint16_t>(lo & 0xFFFF),
                         static_cast<uint16_t>((lo >> 32) & 0xFFFF),
                         static_cast<double>((hi >> 4) & 0xFFFFFF),
                         static_cast<uint8_t>((hi >> 36) & 0xFF),
                         ((hi >> 47) & 1u) == 0u);
                    break;
                case 0x05u:
                    if (!triangle && !strip && !fan)
                    {
                        writeRegisterPacked(0x05u, lo, hi);
                        break;
                    }
                    emit(static_cast<uint16_t>(lo & 0xFFFF),
                         static_cast<uint16_t>((lo >> 32) & 0xFFFF),
                         static_cast<double>(hi & 0xFFFFFFFFu),
                         m_curFog,
                         ((hi >> 47) & 1u) == 0u);
                    break;
                case 0x0Au:
                    m_curFog = static_cast<uint8_t>((hi >> 36) & 0xFF);
                    break;
                default:
                    break;
                }
            }
        }

        flush();
        return true;
    };
    while (offset + 16 <= sizeBytes)
    {
        uint64_t tagLo = loadLE64(data + offset);
        uint64_t tagHi = loadLE64(data + offset + 8);
        offset += 16;

        m_curQ = 1.0f;

        uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFF);
        uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3);
        uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xF);
        if (nreg == 0)
            nreg = 16;

        recordGifTagDebugEventUnlocked(sizeBytes, nloop, flg, nreg);

        bool pre = ((tagLo >> 46) & 1) != 0;
        if (pre)
        {
            writeRegisterUnlocked(GS_REG_PRIM, (tagLo >> 47) & 0x7FF);
        }

        uint8_t regs[16];
        for (uint32_t i = 0; i < nreg; ++i)
            regs[i] = static_cast<uint8_t>((tagHi >> (i * 4)) & 0xF);

        if (flg == GIF_FMT_PACKED)
        {
            if (consumeFastPackedTriangles(nloop, nreg, regs))
                continue;
            for (uint32_t loop = 0; loop < nloop; ++loop)
            {
                for (uint32_t r = 0; r < nreg; ++r)
                {
                    if (offset + 16 > sizeBytes)
                        return;
                    uint64_t lo = loadLE64(data + offset);
                    uint64_t hi = loadLE64(data + offset + 8);
                    offset += 16;
                    writeRegisterPacked(regs[r], lo, hi);
                }
            }
        }
        else if (flg == GIF_FMT_REGLIST)
        {
            for (uint32_t loop = 0; loop < nloop; ++loop)
            {
                for (uint32_t r = 0; r < nreg; ++r)
                {
                    if (offset + 8 > sizeBytes)
                        return;
                    writeRegisterUnlocked(regs[r], loadLE64(data + offset));
                    offset += 8;
                }
            }
            if ((nloop * nreg) & 1)
                offset += 8;
        }
        else if (flg == GIF_FMT_IMAGE || flg == GIF_FMT_DISABLED)
        {
            // FLG=3 ("disabled" in the GS manual) behaves exactly like IMAGE: NLOOP qwords of image data.
            uint32_t imageBytes = nloop * 16;
            if (offset + imageBytes > sizeBytes)
                imageBytes = sizeBytes - offset;
            processImageData(data + offset, imageBytes);
            offset += imageBytes;
        }
    }
}

bool GS::processNativePackedGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    GsCaptureScope captureScope;
    gsCaptureRecord(m_privRegs, [this](std::vector<uint8_t> &vram)
                    {
                        std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
                        if (m_backend)
                            m_backend->SnapshotVram(vram);
                    }, kGsCapPacked, nullptr, 0u, data, sizeBytes);
    struct IdleFlush
    {
        GS &gs;
        ~IdleFlush()
        {
            gs.m_deferGsIdle = false;
            gs.flushGsIdleWait();
        }
    } idleFlush{*this};
    m_deferGsIdle = true;
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (!data || sizeBytes < 16u || !m_backend)
        return false;

    if (!validatePackedGifPacket(data, sizeBytes))
        return false;

    const bool processed = visitPackedGifPacket(data, sizeBytes, [&](const PackedGifPacketTag &tag)
                                                {
        m_curQ = 1.0f;

        recordGifTagDebugEventUnlocked(sizeBytes, tag.nloop, GIF_FMT_PACKED, tag.nreg);

        const bool pre = ((tag.lo >> 46u) & 1u) != 0u;
        if (pre)
            writeRegisterUnlocked(GS_REG_PRIM, (tag.lo >> 47u) & 0x7FFu);

        uint32_t offset = tag.payloadOffset;
        for (uint32_t loop = 0u; loop < tag.nloop; ++loop)
        {
            for (uint32_t r = 0u; r < tag.nreg; ++r)
            {
                const uint64_t lo = loadLE64(data + offset);
                const uint64_t hi = loadLE64(data + offset + 8u);
                offset += 16u;
                writeRegisterPacked(tag.regs[r], lo, hi);
            }
        }

        return true; });

    if (!processed)
        return false;

    ++m_nativePackedGIFPacketCount;
    return true;
}

void GS::uploadImageNative(uint64_t bitbltbuf,
                           uint64_t trxpos,
                           uint64_t trxreg,
                           uint64_t trxdir,
                           const uint8_t *data,
                           uint32_t sizeBytes)
{
    GsCaptureScope captureScope;
    const uint64_t captureHead[4] = {bitbltbuf, trxpos, trxreg, trxdir};
    gsCaptureRecord(m_privRegs, [this](std::vector<uint8_t> &vram)
                    {
                        std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
                        if (m_backend)
                            m_backend->SnapshotVram(vram);
                    }, kGsCapImage, captureHead, sizeof(captureHead), data, sizeBytes);
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    uploadImageNativeUnlocked(bitbltbuf, trxpos, trxreg, trxdir, data, sizeBytes);
}

void GS::uploadImageNativeUnlocked(uint64_t bitbltbuf,
                                   uint64_t trxpos,
                                   uint64_t trxreg,
                                   uint64_t trxdir,
                                   const uint8_t *data,
                                   uint32_t sizeBytes)
{
    if (!data || sizeBytes == 0 || !m_backend)
        return;

    writeRegisterUnlocked(GS_REG_BITBLTBUF, bitbltbuf);
    writeRegisterUnlocked(GS_REG_TRXPOS, trxpos);
    writeRegisterUnlocked(GS_REG_TRXREG, trxreg);
    writeRegisterUnlocked(GS_REG_TRXDIR, trxdir);
    processImageData(data, sizeBytes);
    ++m_nativeImageUploadCount;
}

bool GS::tryProcessNativeImageUploadPacket(const uint8_t *data, uint32_t sizeBytes)
{
    constexpr uint32_t kSetupRegisters = 4u;
    constexpr uint32_t kPackedAdPayloadBytes = kSetupRegisters * 16u;
    constexpr uint64_t kPackedAdDescriptor = 0x0Eull;

    if (!data || sizeBytes < 16u + kPackedAdPayloadBytes + 16u)
        return false;

    const uint64_t setupTagLo = loadLE64(data);
    const uint64_t setupTagHi = loadLE64(data + 8u);
    const uint32_t setupNloop = static_cast<uint32_t>(setupTagLo & 0x7FFFu);
    const uint8_t setupFlg = static_cast<uint8_t>((setupTagLo >> 58u) & 0x3u);
    uint32_t setupNreg = static_cast<uint32_t>((setupTagLo >> 60u) & 0xFu);
    if (setupNreg == 0u)
        setupNreg = 16u;

    if (setupNloop != kSetupRegisters ||
        setupFlg != GIF_FMT_PACKED ||
        setupNreg != 1u ||
        (setupTagHi & 0xFull) != kPackedAdDescriptor)
    {
        return false;
    }

    uint64_t regs[kSetupRegisters] = {};
    uint32_t offset = 16u;
    constexpr uint8_t expectedRegs[kSetupRegisters] = {
        GS_REG_BITBLTBUF,
        GS_REG_TRXPOS,
        GS_REG_TRXREG,
        GS_REG_TRXDIR,
    };

    for (uint32_t i = 0; i < kSetupRegisters; ++i)
    {
        regs[i] = loadLE64(data + offset);
        const uint64_t reg = loadLE64(data + offset + 8u);
        if ((reg & 0xFFu) != expectedRegs[i])
            return false;
        offset += 16u;
    }

    const uint32_t trxdirMode = static_cast<uint32_t>(regs[3] & 0x3ull);
    const uint32_t rrw = static_cast<uint32_t>(regs[2] & 0xFFFull);
    const uint32_t rrh = static_cast<uint32_t>((regs[2] >> 32u) & 0xFFFull);
    if (trxdirMode != 0u || rrw == 0u || rrh == 0u)
        return false;

    if (offset + 16u > sizeBytes)
        return false;

    const uint64_t imageTagLo = loadLE64(data + offset);
    const uint8_t imageFlg = static_cast<uint8_t>((imageTagLo >> 58u) & 0x3u);
    const uint32_t imageNloop = static_cast<uint32_t>(imageTagLo & 0x7FFFu);
    if (imageFlg != GIF_FMT_IMAGE || imageNloop == 0u)
        return false;

    offset += 16u;
    const uint64_t imageBytes64 = static_cast<uint64_t>(imageNloop) * 16ull;
    if (imageBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t imageBytes = static_cast<uint32_t>(imageBytes64);
    if (offset + imageBytes != sizeBytes)
        return false;

    uploadImageNativeUnlocked(regs[0], regs[1], regs[2], regs[3], data + offset, imageBytes);
    return true;
}

void GS::writeRegisterPacked(uint8_t regDesc, uint64_t lo, uint64_t hi)
{
    switch (regDesc)
    {
    case 0x00:
        writeRegisterUnlocked(GS_REG_PRIM, lo & 0x7FF);
        break;
    case 0x01:
        m_curR = static_cast<uint8_t>(lo & 0xFF);
        m_curG = static_cast<uint8_t>((lo >> 32) & 0xFF);
        m_curB = static_cast<uint8_t>(hi & 0xFF);
        m_curA = static_cast<uint8_t>((hi >> 32) & 0xFF);
        break;
    case 0x02:
    {
        uint32_t sBits = static_cast<uint32_t>(lo & 0xFFFFFFFF);
        uint32_t tBits = static_cast<uint32_t>((lo >> 32) & 0xFFFFFFFF);
        uint32_t qBits = static_cast<uint32_t>(hi & 0xFFFFFFFF);
        std::memcpy(&m_curS, &sBits, 4);
        std::memcpy(&m_curT, &tBits, 4);
        std::memcpy(&m_curQ, &qBits, 4);
        if (m_curQ == 0.0f)
            m_curQ = 1.0f;
        break;
    }
    case 0x03:
        m_curU = static_cast<uint16_t>(lo & 0x3FFFu);
        m_curV = static_cast<uint16_t>((lo >> 32) & 0x3FFFu);
        break;
    case 0x04:
    {
        uint16_t x = static_cast<uint16_t>(lo & 0xFFFF);
        uint16_t y = static_cast<uint16_t>((lo >> 32) & 0xFFFF);
        uint32_t z = static_cast<uint32_t>((hi >> 4) & 0xFFFFFF);
        uint8_t f = static_cast<uint8_t>((hi >> 36) & 0xFF);
        bool adk = ((hi >> 47) & 1) != 0;
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyzf] idx=" << debugIndex
                                                    << " x=" << x
                                                    << " y=" << y
                                                    << " z=0x" << std::hex << z
                                                    << std::dec
                                                    << " fog=" << static_cast<uint32_t>(f)
                                                    << " kick=" << static_cast<uint32_t>(!adk ? 1u : 0u)
                                                    << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                    << std::endl);
            }
        });
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(x) / 16.0f;
        vtx.y = static_cast<float>(y) / 16.0f;
        vtx.z = static_cast<double>(z);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = f;
        vertexKick(!adk);
        break;
    }
    case 0x05:
    {
        uint16_t x = static_cast<uint16_t>(lo & 0xFFFF);
        uint16_t y = static_cast<uint16_t>((lo >> 32) & 0xFFFF);
        uint32_t z = static_cast<uint32_t>(hi & 0xFFFFFFFF);
        bool adk = ((hi >> 47) & 1) != 0;
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyz] idx=" << debugIndex
                                                   << " x=" << x
                                                   << " y=" << y
                                                   << " z=0x" << std::hex << z
                                                   << std::dec
                                                   << " kick=" << static_cast<uint32_t>(!adk ? 1u : 0u)
                                                   << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                   << std::endl);
            }
        });
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(x) / 16.0f;
        vtx.y = static_cast<float>(y) / 16.0f;
        vtx.z = static_cast<double>(z);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = m_curFog;
        vertexKick(!adk);
        break;
    }
    case 0x0A:
        m_curFog = static_cast<uint8_t>((hi >> 36) & 0xFF);
        break;
    case 0x0C:
    {
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyzf3] idx=" << debugIndex
                                                     << " x=" << static_cast<uint32_t>(lo & 0xFFFFu)
                                                     << " y=" << static_cast<uint32_t>((lo >> 32) & 0xFFFFu)
                                                     << " kick=0"
                                                     << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                     << std::endl);
            }
        });
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(lo & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((lo >> 32) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<double>((hi >> 4) & 0xFFFFFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = static_cast<uint8_t>((hi >> 36) & 0xFF);
        vertexKick(false);
        break;
    }
    case 0x0D:
    {
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyz3] idx=" << debugIndex
                                                    << " x=" << static_cast<uint32_t>(lo & 0xFFFFu)
                                                    << " y=" << static_cast<uint32_t>((lo >> 32) & 0xFFFFu)
                                                    << " kick=0"
                                                    << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                    << std::endl);
            }
        });
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(lo & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((lo >> 32) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<double>(hi & 0xFFFFFFFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = m_curFog;
        vertexKick(false);
        break;
    }
    case 0x0E:
    {
        uint8_t addr = static_cast<uint8_t>(hi & 0xFF);
        writeRegisterUnlocked(addr, lo);
        break;
    }
    case 0x0F:
        break;
    default:
        writeRegisterUnlocked(regDesc, lo);
        break;
    }
}

void GS::writeRegister(uint8_t regAddr, uint64_t value)
{
    GsCaptureScope captureScope;
    uint8_t captureHead[9];
    captureHead[0] = regAddr;
    std::memcpy(captureHead + 1, &value, sizeof(value));
    gsCaptureRecord(m_privRegs, [this](std::vector<uint8_t> &vram)
                    {
                        std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
                        if (m_backend)
                            m_backend->SnapshotVram(vram);
                    }, kGsCapReg, captureHead, sizeof(captureHead), nullptr, 0u);
    {
        std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
        writeRegisterUnlocked(regAddr, value);
    }
    if (!m_deferGsIdle)
        flushGsIdleWait();
}

void GS::writeRegisterUnlocked(uint8_t regAddr, uint64_t value)
{
    if (gsCapture().enabled)
    {
        GsCaptureShadow &shadow = gsCaptureShadow();
        shadow.value[regAddr] = value;
        shadow.seen[regAddr] = true;
    }
    const bool interestingReg =
        regAddr == GS_REG_PRIM ||
        regAddr == GS_REG_RGBAQ ||
        regAddr == GS_REG_ST ||
        regAddr == GS_REG_UV ||
        regAddr == GS_REG_XYZ2 ||
        regAddr == GS_REG_XYZ3 ||
        regAddr == GS_REG_XYZF2 ||
        regAddr == GS_REG_XYZF3 ||
        regAddr == GS_REG_TEX0_1 ||
        regAddr == GS_REG_TEX0_2 ||
        regAddr == GS_REG_TEX2_1 ||
        regAddr == GS_REG_TEX2_2 ||
        regAddr == GS_REG_TEXCLUT ||
        regAddr == GS_REG_TEXA ||
        regAddr == GS_REG_XYOFFSET_1 ||
        regAddr == GS_REG_XYOFFSET_2 ||
        regAddr == GS_REG_SCISSOR_1 ||
        regAddr == GS_REG_SCISSOR_2 ||
        regAddr == GS_REG_FRAME_1 ||
        regAddr == GS_REG_FRAME_2 ||
        regAddr == GS_REG_ALPHA_1 ||
        regAddr == GS_REG_ALPHA_2 ||
        regAddr == GS_REG_TEST_1 ||
        regAddr == GS_REG_TEST_2 ||
        regAddr == GS_REG_BITBLTBUF ||
        regAddr == GS_REG_TRXPOS ||
        regAddr == GS_REG_TRXREG ||
        regAddr == GS_REG_TRXDIR;

    PS2_IF_AGRESSIVE_LOGS({
        if (interestingReg)
        {
            const uint32_t debugIndex = s_debugGsRegisterCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 128u)
            {
                RUNTIME_LOG("[gs:reg] idx=" << debugIndex
                                            << " reg=0x" << std::hex << static_cast<uint32_t>(regAddr)
                                            << " value=0x" << value
                                            << std::dec
                                            << std::endl);
            }
        }
    });

    const bool isCopyRelevantReg =
        regAddr == GS_REG_PRIM ||
        regAddr == GS_REG_TEX0_2 ||
        regAddr == GS_REG_TEX1_2 ||
        regAddr == GS_REG_ALPHA_2 ||
        regAddr == GS_REG_TEST_2 ||
        regAddr == GS_REG_PABE ||
        regAddr == GS_REG_FRAME_2 ||
        regAddr == GS_REG_XYOFFSET_2 ||
        regAddr == GS_REG_SCISSOR_2;
    PS2_IF_AGRESSIVE_LOGS({
        if (isCopyRelevantReg &&
            s_debugCopyRegCount.fetch_add(1u, std::memory_order_relaxed) < 64u)
        {
            RUNTIME_LOG("[gs:copy-reg] reg=0x"
                        << std::hex << static_cast<uint32_t>(regAddr)
                        << " value=0x" << value
                        << std::dec
                        << " primCtxt=" << static_cast<uint32_t>(m_prim.ctxt)
                        << " ctx0fbp=" << m_ctx[0].frame.fbp
                        << " ctx1fbp=" << m_ctx[1].frame.fbp
                        << std::endl);
        }
    });

    switch (regAddr)
    {
    case GS_REG_PRIM:
    {
        m_primRegister = decodePrimRegister(value);
        if (m_prmodecont)
        {
            m_prim = m_primRegister;
        }
        else
        {
            // PRIM always selects the primitive topology. With AC=0, all
            // rendering attributes remain sourced from PRMODE.
            m_prim.type = m_primRegister.type;
        }
        m_vtxCount = 0;
        m_vtxIndex = 0;
        break;
    }
    case GS_REG_RGBAQ:
    {
        m_curR = static_cast<uint8_t>(value & 0xFF);
        m_curG = static_cast<uint8_t>((value >> 8) & 0xFF);
        m_curB = static_cast<uint8_t>((value >> 16) & 0xFF);
        m_curA = static_cast<uint8_t>((value >> 24) & 0xFF);
        uint32_t qBits = static_cast<uint32_t>((value >> 32) & 0xFFFFFFFF);
        std::memcpy(&m_curQ, &qBits, 4);
        if (m_curQ == 0.0f)
            m_curQ = 1.0f;
        break;
    }
    case GS_REG_ST:
    {
        uint32_t sBits = static_cast<uint32_t>(value & 0xFFFFFFFF);
        uint32_t tBits = static_cast<uint32_t>((value >> 32) & 0xFFFFFFFF);
        std::memcpy(&m_curS, &sBits, 4);
        std::memcpy(&m_curT, &tBits, 4);
        break;
    }
    case GS_REG_UV:
    {
        m_curU = static_cast<uint16_t>(value & 0x3FFFu);
        m_curV = static_cast<uint16_t>((value >> 16) & 0x3FFFu);
        break;
    }
    case GS_REG_XYZF2:
    case GS_REG_XYZF3:
    {
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(value & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((value >> 16) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<double>((value >> 32) & 0xFFFFFF);
        vtx.fog = static_cast<uint8_t>((value >> 56) & 0xFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vertexKick(regAddr == GS_REG_XYZF2);
        break;
    }
    case GS_REG_XYZ2:
    case GS_REG_XYZ3:
    {
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(value & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((value >> 16) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<double>((value >> 32) & 0xFFFFFFFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = m_curFog;
        vertexKick(regAddr == GS_REG_XYZ2);
        break;
    }
    case GS_REG_TEX0_1:
    case GS_REG_TEX0_2:
    {
        int ci = (regAddr == GS_REG_TEX0_2) ? 1 : 0;
        auto &t = m_ctx[ci].tex0;
        t.tbp0 = static_cast<uint32_t>(value & 0x3FFF);
        t.tbw = static_cast<uint8_t>((value >> 14) & 0x3F);
        t.psm = static_cast<uint8_t>((value >> 20) & 0x3F);
        t.tw = static_cast<uint8_t>((value >> 26) & 0xF);
        t.th = static_cast<uint8_t>((value >> 30) & 0xF);
        t.tcc = static_cast<uint8_t>((value >> 34) & 0x1);
        t.tfx = static_cast<uint8_t>((value >> 35) & 0x3);
        t.cbp = static_cast<uint32_t>((value >> 37) & 0x3FFF);
        t.cpsm = static_cast<uint8_t>((value >> 51) & 0xF);
        t.csm = static_cast<uint8_t>((value >> 55) & 0x1);
        t.csa = static_cast<uint8_t>((value >> 56) & 0x1F);
        t.cld = static_cast<uint8_t>((value >> 61) & 0x7);
        {
            const GSTex0Reg tex0 = t;
            const GSTexClutReg texclut = m_texclut;
            StateLockPause pause(m_stateMutex);
            m_backend->LoadClut(tex0, texclut);
        }
        break;
    }
    case GS_REG_CLAMP_1:
    case GS_REG_CLAMP_2:
    {
        int ci = (regAddr == GS_REG_CLAMP_2) ? 1 : 0;
        m_ctx[ci].clamp = value;
        break;
    }
    case GS_REG_FOG:
        m_curFog = static_cast<uint8_t>((value >> 56) & 0xFF);
        break;
    case GS_REG_TEX1_1:
    case GS_REG_TEX1_2:
    {
        int ci = (regAddr == GS_REG_TEX1_2) ? 1 : 0;
        m_ctx[ci].tex1 = value;
        break;
    }
    case GS_REG_TEX2_1:
    case GS_REG_TEX2_2:
    {
        int ci = (regAddr == GS_REG_TEX2_2) ? 1 : 0;
        auto &t = m_ctx[ci].tex0;
        t.psm = static_cast<uint8_t>((value >> 20) & 0x3F);
        t.cbp = static_cast<uint32_t>((value >> 37) & 0x3FFF);
        t.cpsm = static_cast<uint8_t>((value >> 51) & 0xF);
        t.csm = static_cast<uint8_t>((value >> 55) & 0x1);
        t.csa = static_cast<uint8_t>((value >> 56) & 0x1F);
        t.cld = static_cast<uint8_t>((value >> 61) & 0x7);
        {
            const GSTex0Reg tex0 = t;
            const GSTexClutReg texclut = m_texclut;
            StateLockPause pause(m_stateMutex);
            m_backend->LoadClut(tex0, texclut);
        }
        break;
    }
    case GS_REG_XYOFFSET_1:
    case GS_REG_XYOFFSET_2:
    {
        int ci = (regAddr == GS_REG_XYOFFSET_2) ? 1 : 0;
        m_ctx[ci].xyoffset.ofx = static_cast<uint16_t>(value & 0xFFFF);
        m_ctx[ci].xyoffset.ofy = static_cast<uint16_t>((value >> 32) & 0xFFFF);
        break;
    }
    case GS_REG_PRMODECONT:
    {
        m_prmodecont = (value & 1) != 0;
        const GSPrimType type = m_primRegister.type;
        m_prim = m_prmodecont ? m_primRegister : m_prmodeRegister;
        m_prim.type = type;
        break;
    }
    case GS_REG_PRMODE:
    {
        m_prmodeRegister = decodePrimRegister(value);
        if (!m_prmodecont)
        {
            const GSPrimType type = m_primRegister.type;
            m_prim = m_prmodeRegister;
            m_prim.type = type;
        }
        break;
    }
    case GS_REG_TEXCLUT:
        m_texclut.cbw = static_cast<uint8_t>(value & 0x3Fu);
        m_texclut.cou = static_cast<uint8_t>((value >> 6) & 0x3Fu);
        m_texclut.cov = static_cast<uint16_t>((value >> 12) & 0x3FFu);
        break;
    case GS_REG_SCISSOR_1:
    case GS_REG_SCISSOR_2:
    {
        int ci = (regAddr == GS_REG_SCISSOR_2) ? 1 : 0;
        m_ctx[ci].scissor.x0 = static_cast<uint16_t>(value & 0x7FF);
        m_ctx[ci].scissor.x1 = static_cast<uint16_t>((value >> 16) & 0x7FF);
        m_ctx[ci].scissor.y0 = static_cast<uint16_t>((value >> 32) & 0x7FF);
        m_ctx[ci].scissor.y1 = static_cast<uint16_t>((value >> 48) & 0x7FF);
        break;
    }
    case GS_REG_ALPHA_1:
    case GS_REG_ALPHA_2:
    {
        int ci = (regAddr == GS_REG_ALPHA_2) ? 1 : 0;
        m_ctx[ci].alpha = value;
        break;
    }
    case GS_REG_TEST_1:
    case GS_REG_TEST_2:
    {
        int ci = (regAddr == GS_REG_TEST_2) ? 1 : 0;
        m_ctx[ci].test = value;
        break;
    }
    case GS_REG_FRAME_1:
    case GS_REG_FRAME_2:
    {
        int ci = (regAddr == GS_REG_FRAME_2) ? 1 : 0;
        m_ctx[ci].frame.fbp = static_cast<uint32_t>(value & 0x1FF);
        m_ctx[ci].frame.fbw = static_cast<uint32_t>((value >> 16) & 0x3F);
        m_ctx[ci].frame.psm = static_cast<uint8_t>((value >> 24) & 0x3F);
        m_ctx[ci].frame.fbmsk = static_cast<uint32_t>((value >> 32) & 0xFFFFFFFF);
        break;
    }
    case GS_REG_ZBUF_1:
    case GS_REG_ZBUF_2:
    {
        int ci = (regAddr == GS_REG_ZBUF_2) ? 1 : 0;
        m_ctx[ci].zbuf.zbp = value & 0x1FF;
        m_ctx[ci].zbuf.psm = ((value >> 24) & 0xF) | 0x30;
        m_ctx[ci].zbuf.zmask = (value >> 32) & 1;
        break;
    }
    case GS_REG_FBA_1:
    case GS_REG_FBA_2:
    {
        int ci = (regAddr == GS_REG_FBA_2) ? 1 : 0;
        m_ctx[ci].fba = value;
        break;
    }
    case GS_REG_BITBLTBUF:
    {
        m_bitbltbuf.sbp = static_cast<uint32_t>(value & 0x3FFF);
        m_bitbltbuf.sbw = static_cast<uint8_t>((value >> 16) & 0x3F);
        m_bitbltbuf.spsm = static_cast<uint8_t>((value >> 24) & 0x3F);
        m_bitbltbuf.dbp = static_cast<uint32_t>((value >> 32) & 0x3FFF);
        m_bitbltbuf.dbw = static_cast<uint8_t>((value >> 48) & 0x3F);
        m_bitbltbuf.dpsm = static_cast<uint8_t>((value >> 56) & 0x3F);
        break;
    }
    case GS_REG_TRXPOS:
    {
        m_trxpos.ssax = static_cast<uint16_t>(value & 0x7FF);
        m_trxpos.ssay = static_cast<uint16_t>((value >> 16) & 0x7FF);
        m_trxpos.dsax = static_cast<uint16_t>((value >> 32) & 0x7FF);
        m_trxpos.dsay = static_cast<uint16_t>((value >> 48) & 0x7FF);
        m_trxpos.dir = static_cast<uint8_t>((value >> 59) & 0x3);
        break;
    }
    case GS_REG_TRXREG:
    {
        m_trxreg.rrw = static_cast<uint16_t>(value & 0xFFF);
        m_trxreg.rrh = static_cast<uint16_t>((value >> 32) & 0xFFF);
        break;
    }
    case GS_REG_TRXDIR:
    {
        m_trxdir = static_cast<uint32_t>(value & 0x3);

        if (m_backend)
        {
            GSTransferCommand command{};
            command.bitbltbuf = m_bitbltbuf;
            command.trxpos = m_trxpos;
            command.trxreg = m_trxreg;
            command.direction = m_trxdir;
            StateLockPause pause(m_stateMutex);
            m_backend->BeginTransfer(command);
        }
        if (GsTraceRing &ring = gsTraceRing(); ring.enabled)
        {
            GsTraceEvent event{};
            event.tick = m_privRegs ? m_privRegs->vsyncTick.load(std::memory_order_relaxed) : 0u;
            event.kind = GsTraceKind::Transfer;
            event.bitbltbuf = m_bitbltbuf;
            event.trxpos = m_trxpos;
            event.trxreg = m_trxreg;
            event.trxdir = m_trxdir;
            ring.push(event);
        }
        recordTransferDebugEventUnlocked();
        break;
    }
    case GS_REG_HWREG:
    {
        uint8_t buf[8];
        std::memcpy(buf, &value, 8);
        processImageData(buf, 8);
        break;
    }
    case GS_REG_PABE:
        m_pabe = (value & 1u) != 0u;
        break;
    case GS_REG_FOGCOL:
        m_fogR = static_cast<uint8_t>(value & 0xFFu);
        m_fogG = static_cast<uint8_t>((value >> 8) & 0xFFu);
        m_fogB = static_cast<uint8_t>((value >> 16) & 0xFFu);
        break;
    case GS_REG_TEXFLUSH:
        if (m_backend)
        {
            StateLockPause pause(m_stateMutex);
            m_backend->TextureFlush();
        }
        break;
    case GS_REG_SCANMSK:
        m_scanmsk = value;
        break;
    case GS_REG_DIMX:
        m_dimx = value;
        break;
    case GS_REG_DTHE:
        m_dthe = value;
        break;
    case GS_REG_COLCLAMP:
        m_colclamp = value;
        break;
    case GS_REG_MIPTBP1_1:
    case GS_REG_MIPTBP1_2:
    {
        const int ci = (regAddr == GS_REG_MIPTBP1_2) ? 1 : 0;
        m_ctx[ci].miptbp1 = value;
        break;
    }
    case GS_REG_MIPTBP2_1:
    case GS_REG_MIPTBP2_2:
    {
        const int ci = (regAddr == GS_REG_MIPTBP2_2) ? 1 : 0;
        m_ctx[ci].miptbp2 = value;
        break;
    }
    case GS_REG_TEXA:
    {
        m_texa.ta0 = static_cast<uint8_t>(value & 0xFFu);
        m_texa.aem = ((value >> 15) & 0x1u) != 0u;
        m_texa.ta1 = static_cast<uint8_t>((value >> 32) & 0xFFu);
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t texaIndex = s_debugTexaWriteCount.fetch_add(1u, std::memory_order_relaxed);
            if (texaIndex < 24u)
            {
                RUNTIME_LOG("[gs:texa] idx=" << texaIndex
                                             << " value=0x" << std::hex << value
                                             << " ta0=0x" << ((value >> 0) & 0xFFu)
                                             << " aem=" << ((value >> 15) & 0x1u)
                                             << " ta1=0x" << ((value >> 32) & 0xFFu)
                                             << std::dec
                                             << std::endl);
            }
        });
        break;
    }
    case GS_REG_SIGNAL:
    {
        if (m_privRegs)
        {
            uint32_t id = static_cast<uint32_t>(value & 0xFFFFFFFF);
            uint32_t mask = static_cast<uint32_t>(value >> 32);
            uint32_t lo = static_cast<uint32_t>(m_privRegs->siglblid & 0xFFFFFFFF);
            lo = (lo & ~mask) | (id & mask);
            m_privRegs->siglblid = (m_privRegs->siglblid & 0xFFFFFFFF00000000ULL) | lo;
        }
        noteGsIdleWait(0x1u);
        break;
    }
    case GS_REG_FINISH:
    {
        noteGsIdleWait(0x2u);
        break;
    }
    case GS_REG_LABEL:
    {
        if (m_privRegs)
        {
            uint32_t id = static_cast<uint32_t>(value & 0xFFFFFFFF);
            uint32_t mask = static_cast<uint32_t>(value >> 32);
            uint32_t hi = static_cast<uint32_t>(m_privRegs->siglblid >> 32);
            hi = (hi & ~mask) | (id & mask);
            m_privRegs->siglblid = (static_cast<uint64_t>(hi) << 32) | (m_privRegs->siglblid & 0xFFFFFFFF);
        }
        break;
    }
    case 0x59:
        if (m_privRegs)
            m_privRegs->dispfb1 = value;
        break;
    case 0x5a:
        if (m_privRegs)
            m_privRegs->display1 = value;
        break;
    case 0x5b:
        if (m_privRegs)
            m_privRegs->dispfb2 = value;
        break;
    case 0x5c:
        if (m_privRegs)
            m_privRegs->display2 = value;
        break;
    case 0x5f:
        if (m_privRegs)
            m_privRegs->bgcolor = value;
        break;
    default:
        break;
    }

    recordRegisterDebugEventUnlocked(regAddr, value);
}

void GS::vertexKick(bool drawing)
{
    ++m_vtxCount;
    ++m_vtxIndex;

    PS2_IF_AGRESSIVE_LOGS({
        const uint32_t debugIndex = s_debugGsVertexKickCount.fetch_add(1, std::memory_order_relaxed);
        if (debugIndex < 96u)
        {
            RUNTIME_LOG("[gs:kick] idx=" << debugIndex
                                         << " drawing=" << static_cast<uint32_t>(drawing ? 1u : 0u)
                                         << " prim=" << static_cast<uint32_t>(m_prim.type)
                                         << " vtxCount=" << m_vtxCount
                                         << std::endl);
        }
    });

    int needed = 0;
    switch (m_prim.type)
    {
    case GS_PRIM_POINT:
        needed = 1;
        break;
    case GS_PRIM_LINE:
        needed = 2;
        break;
    case GS_PRIM_LINESTRIP:
        needed = 2;
        break;
    case GS_PRIM_TRIANGLE:
        needed = 3;
        break;
    case GS_PRIM_TRISTRIP:
        needed = 3;
        break;
    case GS_PRIM_TRIFAN:
        needed = 3;
        break;
    case GS_PRIM_SPRITE:
        needed = 2;
        break;
    default:
        return;
    }

    if (m_vtxCount < needed)
        return;

    if (drawing && m_backend)
    {
        GSPrimitiveBatch batch = buildDrawBatch(needed);
        squeezeHud(batch);
        {
            const GSContext &ctx = batch.state.context;
            if (ctx.frame.fbw == 8u && ctx.scissor.x1 >= 400u && ctx.scissor.y1 >= 400u)
            {
                const uint32_t drawing = ctx.frame.fbp;
                const uint32_t previous = g_gsSceneFbp.load(std::memory_order_relaxed);
                if (previous != drawing)
                {
                    if (previous != kNoFbp)
                        g_gsFinishedFbp.store(previous, std::memory_order_relaxed);
                    g_gsSceneFbp.store(drawing, std::memory_order_relaxed);
                }
            }
        }
        if (GsTraceRing &ring = gsTraceRing(); ring.enabled)
        {
            const GSContext &ctx = batch.state.context;
            GsTraceEvent event{};
            event.tick = m_privRegs ? m_privRegs->vsyncTick.load(std::memory_order_relaxed) : 0u;
            event.kind = GsTraceKind::Draw;
            event.prim = batch.state.prim;
            event.frame = ctx.frame;
            event.zbuf = ctx.zbuf;
            event.tex0 = ctx.tex0;
            event.alpha = ctx.alpha;
            event.test = ctx.test;
            event.clamp = ctx.clamp;
            event.ofx = ctx.xyoffset.ofx;
            event.ofy = ctx.xyoffset.ofy;
            event.vertexCount = batch.vertexCount;
            event.vertices = batch.vertices;
            ring.push(event);

            // Flags the draw that saturates a 16-bit depth buffer; the ring is too
            // short to still hold a one-off clear by the time F9 is pressed.
            static int s_maxDepthWarnings = 0;
            const uint8_t zpsm = static_cast<uint8_t>(ctx.zbuf.psm | 0x30u);
            const bool depth16 = zpsm == GS_PSM_Z16 || zpsm == GS_PSM_Z16S;
            const bool zte = ((ctx.test >> 16) & 1u) != 0u;
            if (s_maxDepthWarnings < 32 && depth16 && zte && !ctx.zbuf.zmask)
            {
                for (uint8_t i = 0; i < batch.vertexCount && i < batch.vertices.size(); ++i)
                {
                    if (batch.vertices[i].z >= 65535.0)
                    {
                        ++s_maxDepthWarnings;
                        std::ostringstream line;
                        writeGsTraceEvent(line, event);
                        std::cerr << "[gs:maxdepth] " << line.str() << std::endl;
                        break;
                    }
                }
            }
        }
        const GSContext &drawn = batch.state.context;
        const bool scene = drawn.frame.fbw == 8u && drawn.scissor.x1 >= 400u && drawn.scissor.y1 >= 400u;
        const bool triangle = m_prim.type == GS_PRIM_TRIANGLE || m_prim.type == GS_PRIM_TRISTRIP || m_prim.type == GS_PRIM_TRIFAN;
        // Every draw the game makes is submitted; PS2X_KRI_RAW=0 brings back the
        // old debug layer filter (world mesh only).
        static const bool rawScene = []
        {
            const char *value = std::getenv("PS2X_KRI_RAW");
            return !value || value[0] != '0';
        }();
        if (!rawScene && ((g_gsDirectDraw == 0 && scene) || (g_gsVifTris != 0 && !triangle)))
        {
            static int layerLogs = 0;
            if (g_gsDirectDraw == 0 && scene && layerLogs++ == 0)
                std::cout << "[kri] layer 1: skipping draws that are not the world mesh" << std::endl;
        }
        else
        {
            bool stretched = false;
            if (g_gsVifTris != 0 && g_hierCollect)
            {
                ++g_hierMesh.draws;
                if (batch.state.prim.tme)
                    ++g_hierMesh.tme;
                if (batch.state.prim.fst)
                    ++g_hierMesh.fst;
                if (batch.state.prim.type == GS_PRIM_TRISTRIP)
                    ++g_hierMesh.strips;
                const float ofx = static_cast<float>(drawn.xyoffset.ofx >> 4);
                const float ofy = static_cast<float>(drawn.xyoffset.ofy >> 4);
                for (uint8_t vi = 0; vi < batch.vertexCount; ++vi)
                {
                    const GSVertex &v = batch.vertices[vi];
                    g_hierMesh.minX = std::min(g_hierMesh.minX, v.x);
                    g_hierMesh.maxX = std::max(g_hierMesh.maxX, v.x);
                    g_hierMesh.minY = std::min(g_hierMesh.minY, v.y);
                    g_hierMesh.maxY = std::max(g_hierMesh.maxY, v.y);
                    g_hierMesh.minSx = std::min(g_hierMesh.minSx, v.x - ofx);
                    g_hierMesh.maxSx = std::max(g_hierMesh.maxSx, v.x - ofx);
                    g_hierMesh.minSy = std::min(g_hierMesh.minSy, v.y - ofy);
                    g_hierMesh.maxSy = std::max(g_hierMesh.maxSy, v.y - ofy);
                    g_hierMesh.minS = std::min(g_hierMesh.minS, v.s);
                    g_hierMesh.maxS = std::max(g_hierMesh.maxS, v.s);
                    g_hierMesh.minT = std::min(g_hierMesh.minT, v.t);
                    g_hierMesh.maxT = std::max(g_hierMesh.maxT, v.t);
                    g_hierMesh.minQ = std::min(g_hierMesh.minQ, v.q);
                    g_hierMesh.maxQ = std::max(g_hierMesh.maxQ, v.q);
                    ++g_hierMesh.verts;
                    g_hierMesh.minZ = std::min(g_hierMesh.minZ, static_cast<float>(v.z));
                    g_hierMesh.maxZ = std::max(g_hierMesh.maxZ, static_cast<float>(v.z));
                    int bz = static_cast<int>(v.z / 1250.0);
                    if (bz < 0)
                        bz = 0;
                    if (bz > 7)
                        bz = 7;
                    ++g_hierMesh.binZ[bz];
                    const float sx = v.x - ofx;
                    const float sy = v.y - ofy;
                    if (sx >= 0.0f && sx < 640.0f && sy >= 0.0f && sy < 448.0f)
                    {
                        int bx = static_cast<int>(sx / 80.0f);
                        int by = static_cast<int>(sy / 56.0f);
                        if (bx > 7)
                            bx = 7;
                        if (by > 7)
                            by = 7;
                        ++g_hierMesh.binX[bx];
                        ++g_hierMesh.binY[by];
                        g_hierMesh.zAtYMin[by] = std::min(g_hierMesh.zAtYMin[by], static_cast<float>(v.z));
                        g_hierMesh.zAtYMax[by] = std::max(g_hierMesh.zAtYMax[by], static_cast<float>(v.z));
                    }
                    else
                    {
                        ++g_hierMesh.outside;
                    }
                }
                if (batch.vertexCount >= 3u)
                {
                    float sx[3], sy[3];
                    for (int i = 0; i < 3; ++i)
                    {
                        sx[i] = batch.vertices[i].x - ofx;
                        sy[i] = batch.vertices[i].y - ofy;
                    }
                    for (int i = 0; i < 3; ++i)
                    {
                        const float dx = sx[i] - sx[(i + 1) % 3];
                        const float dy = sy[i] - sy[(i + 1) % 3];
                        if (dx * dx + dy * dy > 96.0f * 96.0f)
                            stretched = true;
                    }
                }
                if (stretched)
                    ++g_hierMesh.longEdges;
                static uint32_t seen[64];
                static int seenCount = 0;
                const uint32_t tbp = drawn.tex0.tbp0;
                bool known = false;
                for (int s = 0; s < seenCount; ++s)
                    known = known || seen[s] == tbp;
                if (!known && seenCount < 64)
                {
                    seen[seenCount++] = tbp;
                    std::cout << "[kri] hier tex tbp " << tbp << " psm " << static_cast<uint32_t>(drawn.tex0.psm)
                              << std::endl;
                }
            }
            updatePreferredDisplaySourceForDraw(batch);
            s_gsDrawCount.fetch_add(1, std::memory_order_relaxed);
            {
                StateLockPause pause(m_stateMutex);
                m_backend->Submit(batch);
            }
            recordDrawDebugEventUnlocked(needed);
        }
    }

    switch (m_prim.type)
    {
    case GS_PRIM_LINE:
    case GS_PRIM_TRIANGLE:
    case GS_PRIM_SPRITE:
    case GS_PRIM_POINT:
        m_vtxCount = 0;
        break;
    case GS_PRIM_LINESTRIP:
        m_vtxQueue[0] = m_vtxQueue[1];
        m_vtxCount = 1;
        break;
    case GS_PRIM_TRISTRIP:
        m_vtxQueue[0] = m_vtxQueue[1];
        m_vtxQueue[1] = m_vtxQueue[2];
        m_vtxCount = 2;
        break;
    case GS_PRIM_TRIFAN:
        m_vtxQueue[1] = m_vtxQueue[2];
        m_vtxCount = 2;
        break;
    default:
        m_vtxCount = 0;
        break;
    }
}

void GS::processImageData(const uint8_t *data, uint32_t sizeBytes)
{
    if (GsTraceRing &ring = gsTraceRing(); ring.enabled && data)
    {
        GsTraceEvent event{};
        event.tick = m_privRegs ? m_privRegs->vsyncTick.load(std::memory_order_relaxed) : 0u;
        event.kind = GsTraceKind::Image;
        event.bitbltbuf = m_bitbltbuf;
        event.imageBytes = sizeBytes;
        for (uint32_t offset = 0u; offset + 4u <= sizeBytes; offset += 4u)
        {
            uint32_t word = 0u;
            std::memcpy(&word, data + offset, sizeof(word));
            ++event.imageWords;
            if ((word >> 16u) == 0u)
                ++event.imageUpperZeroWords;
        }
        ring.push(event);
    }
    if (m_backend)
    {
        StateLockPause pause(m_stateMutex);
        m_backend->UploadImage(data, sizeBytes);
    }
}


bool GS::clearFramebufferContext(uint32_t contextIndex, uint32_t rgba)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_backend && m_backend->ClearFramebuffer(m_ctx[(contextIndex != 0u) ? 1 : 0], rgba);
}

bool GS::clearActiveFramebuffer(uint32_t rgba)
{
    GsCaptureScope captureScope;
    gsCaptureRecord(m_privRegs, [this](std::vector<uint8_t> &vram)
                    {
                        std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
                        if (m_backend)
                            m_backend->SnapshotVram(vram);
                    }, kGsCapClear, &rgba, sizeof(rgba), nullptr, 0u);
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_backend && m_backend->ClearFramebuffer(activeContext(), rgba);
}

uint32_t GS::consumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_backend ? m_backend->ConsumeLocalToHostBytes(dst, maxBytes) : 0u;
}

void GS::setRasterBackend(std::unique_ptr<GSRasterBackend> backend)
{
    if (!backend)
        backend = makeDefaultBackend();

    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    if (m_backend)
    {
        m_backend->Flush();
        m_backend->Sync(GSSyncReason::Reset);

        // The external 4 MiB GS allocation is the backend hand-off format.
        // This keeps hot backend replacement deterministic even when a future
        // GPU backend keeps a private/mirrored local-memory representation.
        if (m_localMemoryStorage && m_localMemorySize != 0u)
        {
            std::vector<uint8_t> localMemory;
            m_backend->SnapshotVram(localMemory);
            const size_t bytes = std::min<size_t>(localMemory.size(), m_localMemorySize);
            if (bytes != 0u)
                std::memcpy(m_localMemoryStorage, localMemory.data(), bytes);
        }
    }

    m_backend = std::move(backend);
    m_backend->Initialize(m_localMemoryStorage, m_localMemorySize);
}

uint32_t GS::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_backend ? m_backend->ReadVram(psm, base, bw, x, y) : 0u;
}

void GS::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (m_backend)
        m_backend->WriteVram(psm, base, bw, x, y, value);
}

GSPrimitiveBatch GS::buildDrawBatch(int vertexCount) const
{
    GSPrimitiveBatch batch{};
    batch.vertexCount = static_cast<uint8_t>(std::min(vertexCount, 3));
    for (int i = 0; i < batch.vertexCount; ++i)
        batch.vertices[static_cast<size_t>(i)] = m_vtxQueue[i];
    batch.state.context = m_ctx[m_prim.ctxt ? 1 : 0];
    // ZTE=0 ("not allowed" in the manual) turns the depth test off on the
    // hardware: every pixel passes and depth is left alone. Kri's shadow pass
    // runs with TEST=0, whose ZTST field reads as NEVER.
    if (((batch.state.context.test >> 16) & 1u) == 0u)
    {
        batch.state.context.test = (batch.state.context.test & ~(3ull << 17)) | (1ull << 17) | (1ull << 16);
        batch.state.context.zbuf.zmask = true;
    }
    batch.state.prim = m_prim;
    batch.state.texa = m_texa;
    batch.state.texclut = m_texclut;
    batch.state.pabe = m_pabe;
    batch.state.scanmsk = m_scanmsk;
    batch.state.dimx = m_dimx;
    batch.state.dthe = m_dthe;
    batch.state.colclamp = m_colclamp;
    batch.state.fogR = m_fogR;
    batch.state.fogG = m_fogG;
    batch.state.fogB = m_fogB;
    batch.state.textureWidth = static_cast<uint16_t>(1u << std::min<uint32_t>(batch.state.context.tex0.tw, 10u));
    batch.state.textureHeight = static_cast<uint16_t>(1u << std::min<uint32_t>(batch.state.context.tex0.th, 10u));
    const uint64_t tex1 = batch.state.context.tex1;
    const uint8_t mmag = static_cast<uint8_t>((tex1 >> 5u) & 0x1u);
    const uint8_t mmin = static_cast<uint8_t>((tex1 >> 6u) & 0x7u);
    batch.state.linearFilter = mmag != 0u || mmin == 1u || (mmin & 0x4u) != 0u;
    return batch;
}

void GS::updatePreferredDisplaySourceForDraw(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSContext &ctx = state.context;
    if (m_hasPreferredDisplaySource && ctx.frame.fbp == m_preferredDisplayDestFbp)
        m_hasPreferredDisplaySource = false;
    if (state.prim.type != GS_PRIM_SPRITE || batch.vertexCount < 2u)
        return;

    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    int x0 = static_cast<int>(v0.x) - (ctx.xyoffset.ofx >> 4);
    int y0 = static_cast<int>(v0.y) - (ctx.xyoffset.ofy >> 4);
    int x1 = static_cast<int>(v1.x) - (ctx.xyoffset.ofx >> 4);
    int y1 = static_cast<int>(v1.y) - (ctx.xyoffset.ofy >> 4);
    if (x0 > x1) std::swap(x0, x1);
    if (y0 > y1) std::swap(y0, y1);
    const int xEnd = x0 + std::max(1, x1 - x0) - 1;
    const int yEnd = y0 + std::max(1, y1 - y0) - 1;
    const uint8_t alphaMode = static_cast<uint8_t>(ctx.alpha & 0xFFu);
    const uint8_t alphaFix = static_cast<uint8_t>((ctx.alpha >> 32u) & 0xFFu);
    const bool displayCopy = state.prim.tme && state.prim.abe && state.prim.fst && state.prim.ctxt &&
                             ctx.frame.fbp != ctx.tex0.tbp0 && alphaMode == 0x64u &&
                             (alphaFix == 0x60u || alphaFix == 0x80u) &&
                             x0 <= 0 && y0 <= 0 && xEnd >= 639 && yEnd >= 447;
    if (displayCopy)
    {
        m_preferredDisplaySourceFrame = {ctx.tex0.tbp0, ctx.tex0.tbw, ctx.tex0.psm, 0u};
        m_preferredDisplayDestFbp = ctx.frame.fbp;
        m_hasPreferredDisplaySource = true;
    }
}

// Kri widescreen (main.cpp): see squeezeHud.
void gsSetHudSqueeze(float factor)
{
    g_gsHudSqueeze.store(factor, std::memory_order_relaxed);
}
