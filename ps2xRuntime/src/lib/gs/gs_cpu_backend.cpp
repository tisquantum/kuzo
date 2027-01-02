#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/ps2_gs_common.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "ps2_log.h"
#include <atomic>
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <immintrin.h>

using namespace GSInternal;

namespace
{
    float fabsQ(float q)
    {
        return (std::fabs(q) > 1.0e-8f) ? q : 1.0f;
    }

    u16 Rgba8888ToRgba5551(u32 c)
    {
        uint32_t r = ((c >> 0) & 0xFF) >> 3;
        uint32_t g = ((c >> 8) & 0xFF) >> 3;
        uint32_t b = ((c >> 16) & 0xFF) >> 3;
        uint32_t a = ((c >> 24) & 0xFF) >> 7;

        return (r | (g << 5) | (b << 10) | (a << 15));
    }

    u32 Rgba5551ToRgba8888(u16 c)
    {
        u32 r = ((c >> 0) & 0x1F) << 3;
        u32 g = ((c >> 5) & 0x1F) << 3;
        u32 b = ((c >> 10) & 0x1F) << 3;
        u32 a = ((c >> 15) & 0x01) << 7;

        return (r | (g << 8) | (b << 16) | (a << 24));
    }

    u32 pack32(u8 r, u8 g, u8 b, u8 a)
    {
        return static_cast<u32>(r) | (g << 8) | (b << 16) | (a << 24);
    }

    bool linearPageExtent(uint32_t psm, uint32_t &pageW, uint32_t &pageH)
    {
        switch (psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_CT24:
        case GS_PSM_Z32:
        case GS_PSM_Z24:
            pageW = 64u;
            pageH = 32u;
            return true;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            pageW = 64u;
            pageH = 64u;
            return true;
        default:
            return false;
        }
    }

    // Bits each pixel takes in the data of a transfer, or 0.
    uint32_t transferBitsPerPixel(uint32_t psm)
    {
        switch (psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_Z32:
            return 32u;
        case GS_PSM_CT24:
        case GS_PSM_Z24:
            return 24u;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            return 16u;
        case GS_PSM_T8:
        case GS_PSM_T8H:
            return 8u;
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            return 4u;
        default:
            return 0u;
        }
    }

    bool swizzlePageExtent(uint32_t psm, uint32_t &pageW, uint32_t &pageH)
    {
        if (linearPageExtent(psm, pageW, pageH))
            return true;
        switch (psm)
        {
        case GS_PSM_T8H:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            pageW = 64u;
            pageH = 32u;
            return true;
        case GS_PSM_T8:
            pageW = 128u;
            pageH = 64u;
            return true;
        case GS_PSM_T4:
            pageW = 128u;
            pageH = 128u;
            return true;
        default:
            return false;
        }
    }

    // A GS page is 32 blocks. A base pointer that is not page aligned makes
    // one logical page straddle two physical 8 KiB pages.
    bool physicalPages(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y,
                       uint16_t &physA, uint16_t &physB)
    {
        uint32_t pageW = 0u;
        uint32_t pageH = 0u;
        if (!swizzlePageExtent(psm, pageW, pageH))
            return false;
        const uint32_t pagesPerRow = std::max<uint32_t>(1u, (std::max<uint32_t>(bw, 1u) * 64u + pageW - 1u) / pageW);
        const uint32_t block = bp + ((y / pageH) * pagesPerRow + x / pageW) * 32u;
        constexpr uint32_t kPageCount = 512u;
        physA = static_cast<uint16_t>((block >> 5) & (kPageCount - 1u));
        physB = (block & 31u) != 0u ? static_cast<uint16_t>(((block >> 5) + 1u) & (kPageCount - 1u))
                                    : GSMem::LinearTextureCache::kNoPage;
        return true;
    }

    // Physical pages physicalPages() can report for pixels in rows [y0, y1],
    // columns [0, x1]. Returns false when the format has no page layout.
    bool targetPageRange(uint32_t psm, uint32_t bp, uint32_t bw, int y0, int y1, int x1,
                         uint32_t &first, uint32_t &count)
    {
        uint32_t pageW = 0u;
        uint32_t pageH = 0u;
        if (!swizzlePageExtent(psm, pageW, pageH))
            return false;
        const uint32_t pagesPerRow = std::max<uint32_t>(1u, (std::max<uint32_t>(bw, 1u) * 64u + pageW - 1u) / pageW);
        const uint32_t row0 = static_cast<uint32_t>(std::max(y0, 0)) / pageH;
        const uint32_t row1 = static_cast<uint32_t>(std::max(y1, 0)) / pageH;
        const uint32_t col1 = static_cast<uint32_t>(std::max(x1, 0)) / pageW;
        const uint32_t firstBlock = bp + row0 * pagesPerRow * 32u;
        const uint32_t lastBlock = bp + (row1 * pagesPerRow + col1) * 32u;
        first = (firstBlock >> 5) & 511u;
        count = (lastBlock >> 5) - (firstBlock >> 5) + 1u + ((bp & 31u) != 0u ? 1u : 0u);
        return true;
    }

    uint64_t linearPageKey(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t pageW, uint32_t pageH)
    {
        const uint32_t pageX = pageW == 0u ? 0u : x / pageW;
        const uint32_t pageY = pageH == 0u ? 0u : y / pageH;
        return static_cast<uint64_t>(psm) |
               (static_cast<uint64_t>(bp) << 8) |
               (static_cast<uint64_t>(bw & 0x3Fu) << 24) |
               (static_cast<uint64_t>(pageX & 0xFFFFu) << 32) |
               (static_cast<uint64_t>(pageY & 0xFFFFu) << 48);
    }

    bool simpleSpriteWrite(const GSDrawState &state)
    {
        if (state.prim.fge || state.prim.abe || state.pabe)
            return false;
        const auto &ctx = state.context;
        if (ctx.frame.fbmsk != 0u)
            return false;
        if ((ctx.test & 0x1u) != 0u && ((ctx.test >> 1) & 0x7u) != 1u)
            return false;
        if (((ctx.test >> 14) & 0x1u) != 0u)
            return false;
        if (((ctx.test >> 17) & 0x3u) != 1u)
            return false;
        if (ctx.frame.psm != GS_PSM_CT32 && ctx.frame.psm != GS_PSM_CT24)
            return false;
        if (!ctx.zbuf.zmask && ctx.zbuf.psm != GS_PSM_Z32 && ctx.zbuf.psm != GS_PSM_Z24)
            return false;
        return true;
    }

    bool directTriangleWrite(const GSDrawState &state)
    {
        if (state.prim.fge || state.prim.abe || state.pabe)
            return false;
        const auto &ctx = state.context;
        if (ctx.frame.fbmsk != 0u)
            return false;
        if ((ctx.test & 0x1u) != 0u && ((ctx.test >> 1) & 0x7u) != 1u)
            return false;
        if (((ctx.test >> 14) & 0x1u) != 0u)
            return false;
        if (ctx.frame.psm != GS_PSM_CT32 && ctx.frame.psm != GS_PSM_CT24)
            return false;
        const uint32_t ztest = (ctx.test >> 17) & 0x3u;
        const bool usesZ = ztest >= 2u || !ctx.zbuf.zmask;
        if (usesZ && ctx.zbuf.psm != GS_PSM_Z32 && ctx.zbuf.psm != GS_PSM_Z24)
            return false;
        return true;
    }

    uint32_t applyTexa(const GSTexaReg &texa, uint8_t psm, uint32_t texel)
    {
        if (psm == GS_PSM_CT32)
            return texel;

        const uint8_t r = static_cast<uint8_t>(texel & 0xFFu);
        const uint8_t g = static_cast<uint8_t>((texel >> 8) & 0xFFu);
        const uint8_t b = static_cast<uint8_t>((texel >> 16) & 0xFFu);
        const bool rgbZero = r == 0u && g == 0u && b == 0u;
        uint8_t a = static_cast<uint8_t>((texel >> 24) & 0xFFu);

        switch (psm)
        {
        case GS_PSM_CT24:
            a = (texa.aem && rgbZero) ? 0u : texa.ta0;
            break;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            if ((a & 0x80u) != 0u)
                a = texa.ta1;
            else
                a = (texa.aem && rgbZero) ? 0u : texa.ta0;
            break;
        default:
            break;
        }

        return (texel & 0x00FFFFFFu) | (static_cast<uint32_t>(a) << 24);
    }

    uint32_t addrPSMCT16Family(uint32_t basePtr, uint32_t width, uint8_t psm, uint32_t x, uint32_t y)
    {
        switch (psm)
        {
        case GS_PSM_CT16:
            return GSPSMCT16::addrPSMCT16(basePtr, width, x, y);
        case GS_PSM_CT16S:
            return GSPSMCT16::addrPSMCT16S(basePtr, width, x, y);
        case GS_PSM_Z16:
            return GSPSMCT16::addrPSMZ16(basePtr, width, x, y);
        case GS_PSM_Z16S:
            return GSPSMCT16::addrPSMZ16S(basePtr, width, x, y);
        default:
            return 0u;
        }
    }

    std::atomic<uint32_t> s_debugPrimitiveCount{0};
    std::atomic<uint32_t> s_debugPixelCount{0};
    std::atomic<uint32_t> s_debugContext1PrimitiveCount{0};
    std::atomic<uint32_t> s_debugFbp150PixelCount{0};

    int wrapTextureCoordinate(int coordinate,
                              int textureSize,
                              uint8_t mode,
                              uint16_t regionMin,
                              uint16_t regionMax)
    {
        switch (mode & 0x3u)
        {
        case 0: // REPEAT
            return static_cast<int>(static_cast<uint32_t>(coordinate) & static_cast<uint32_t>(textureSize - 1));
        case 1: // CLAMP
            return clampInt(coordinate, 0, textureSize - 1);
        case 2: // REGION_CLAMP
            return std::min(std::max(coordinate, static_cast<int>(regionMin)), static_cast<int>(regionMax));
        case 3: // REGION_REPEAT
            return static_cast<int>((static_cast<uint32_t>(coordinate) & static_cast<uint32_t>(regionMin)) | static_cast<uint32_t>(regionMax));
        default:
            return coordinate;
        }
    }

    bool passesAlphaTest(uint64_t testReg, uint8_t alpha)
    {
        if ((testReg & 0x1u) == 0u)
            return true;

        const uint8_t atst = static_cast<uint8_t>((testReg >> 1) & 0x7u);
        const uint8_t aref = static_cast<uint8_t>((testReg >> 4) & 0xFFu);

        switch (atst)
        {
        case 0:
            return false;
        case 1:
            return true;
        case 2:
            return alpha < aref;
        case 3:
            return alpha <= aref;
        case 4:
            return alpha == aref;
        case 5:
            return alpha >= aref;
        case 6:
            return alpha > aref;
        case 7:
            return alpha != aref;
        default:
            return true;
        }
    }

    struct PixelWriteMask
    {
        bool writeRgb = true;
        bool writeAlpha = true;
        bool writeDepth = true;

        bool writesFramebuffer() const
        {
            return writeRgb || writeAlpha;
        }

        bool writesAnything() const
        {
            return writesFramebuffer() || writeDepth;
        }
    };

    PixelWriteMask classifyAlphaTest(uint64_t testReg, uint8_t alpha, uint8_t framePsm)
    {
        const bool pass = passesAlphaTest(testReg, alpha);
        if (pass)
            return {};

        // TEST.AFAIL controls what happens when the alpha comparison fails.
        switch (static_cast<uint8_t>((testReg >> 12) & 0x3u))
        {
        case 1: // FB_ONLY
            return {true, true, false};
        case 2: // ZB_ONLY
            return {false, false, true};
        case 3: // RGB_ONLY
            // RGB_ONLY is only distinct for RGBA32. The GS treats it as
            // FB_ONLY for RGB24 and RGBA16 framebuffers.
            if (framePsm == GS_PSM_CT32)
                return {true, false, false};
            return {true, true, false};
        case 0: // KEEP
        default:
            return {false, false, false};
        }
    }

    bool passesDestinationAlphaTest(uint64_t testReg, uint8_t framePsm, uint32_t rawFramebufferPixel)
    {
        const bool date = ((testReg >> 14) & 0x1u) != 0u;
        if (!date)
            return true;

        const bool datm = ((testReg >> 15) & 0x1u) != 0u;
        switch (framePsm)
        {
        case GS_PSM_CT32:
            return (((rawFramebufferPixel >> 31) & 0x1u) != 0u) == datm;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            return (((rawFramebufferPixel >> 15) & 0x1u) != 0u) == datm;
        case GS_PSM_CT24:
            // RGB24 has no destination alpha, so DATE always passes.
            return true;
        default:
            return true;
        }
    }

    struct TextureCombineResult
    {
        uint8_t r;
        uint8_t g;
        uint8_t b;
        uint8_t a;
    };

    TextureCombineResult combineTexture(const GSTex0Reg &tex,
                                        uint8_t vr,
                                        uint8_t vg,
                                        uint8_t vb,
                                        uint8_t va,
                                        uint8_t tr,
                                        uint8_t tg,
                                        uint8_t tb,
                                        uint8_t ta)
    {
        const bool textureHasAlpha = tex.tcc != 0u;
        TextureCombineResult out{tr, tg, tb, textureHasAlpha ? ta : va};

        switch (tex.tfx)
        {
        case 0: // MODULATE
            out.r = clampU8((tr * vr) >> 7);
            out.g = clampU8((tg * vg) >> 7);
            out.b = clampU8((tb * vb) >> 7);
            out.a = textureHasAlpha ? clampU8((ta * va) >> 7) : va;
            break;
        case 1: // DECAL
            out.r = tr;
            out.g = tg;
            out.b = tb;
            out.a = textureHasAlpha ? ta : va;
            break;
        case 2: // HIGHLIGHT
            out.r = clampU8(((tr * vr) >> 7) + va);
            out.g = clampU8(((tg * vg) >> 7) + va);
            out.b = clampU8(((tb * vb) >> 7) + va);
            out.a = textureHasAlpha ? clampU8(ta + va) : va;
            break;
        case 3: // HIGHLIGHT2
            out.r = clampU8(((tr * vr) >> 7) + va);
            out.g = clampU8(((tg * vg) >> 7) + va);
            out.b = clampU8(((tb * vb) >> 7) + va);
            out.a = textureHasAlpha ? ta : va;
            break;
        default:
            out.r = tr;
            out.g = tg;
            out.b = tb;
            out.a = textureHasAlpha ? ta : va;
            break;
        }

        return out;
    }

    uint32_t swizzleClutIndexCSM1(uint32_t index)
    {
        // CSM1 swaps address bits 3 and 4. Preserve the remaining bits:
        // 16-bit CLUTs expose a ninth address bit through CSA[4].
        return (index & ~0x18u) | ((index & 0x08u) << 1u) | ((index & 0x10u) >> 1u);
    }

    bool isFourBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
    }

    bool isEightBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T8 || psm == GS_PSM_T8H;
    }

    // Index of the texture caches owned by the current raster thread. The
    // backend's caller is lane 0; pool workers are 1..N.
    thread_local size_t t_rasterLane = 0u;

    // Splits large primitives into row bands. Rows never share VRAM bytes, so
    // bands are independent unless the draw samples its own target.
    class RowPool
    {
    public:
        static RowPool &instance()
        {
            static RowPool pool;
            return pool;
        }

        size_t workerCount() const noexcept { return m_threads.size(); }

        void run(int y0, int y1, const std::function<void(int, int)> &fn)
        {
            const int rows = y1 - y0 + 1;
            const int lanes = static_cast<int>(m_threads.size()) + 1;
            const int chunkRows = std::max(2, rows / (lanes * 4));
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_job = &fn;
                m_y0 = y0;
                m_y1 = y1;
                m_chunkRows = chunkRows;
                m_chunks = (rows + chunkRows - 1) / chunkRows;
                m_next.store(0, std::memory_order_relaxed);
                m_done.store(0, std::memory_order_relaxed);
                ++m_generation;
            }
            m_start.notify_all();
            work(fn, y0, y1, chunkRows, m_chunks);

            std::unique_lock<std::mutex> lock(m_mutex);
            m_finished.wait(lock, [this] { return m_done.load(std::memory_order_acquire) >= m_chunks && m_active == 0; });
            m_job = nullptr;
        }

    private:
        RowPool()
        {
            const int hardware = static_cast<int>(std::thread::hardware_concurrency());
            // The game and GS threads each keep a core busy.
            int count = std::clamp(hardware / 2 - 1, 0, 6);
            if (const char *value = std::getenv("PS2X_GS_RASTER_THREADS"))
                count = std::clamp(std::atoi(value), 0, 31);
            for (int i = 0; i < count; ++i)
            {
                const size_t laneIndex = static_cast<size_t>(i) + 1u;
                m_threads.emplace_back([this, laneIndex]
                {
                    t_rasterLane = laneIndex;
                    loop();
                });
            }
        }

        ~RowPool()
        {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_stop = true;
            }
            m_start.notify_all();
            for (std::thread &thread : m_threads)
                thread.join();
        }

        void work(const std::function<void(int, int)> &fn, int y0, int y1, int chunkRows, int chunks)
        {
            for (;;)
            {
                const int chunk = m_next.fetch_add(1, std::memory_order_relaxed);
                if (chunk >= chunks)
                    return;
                const int begin = y0 + chunk * chunkRows;
                fn(begin, std::min(y1, begin + chunkRows - 1));
                if (m_done.fetch_add(1, std::memory_order_acq_rel) + 1 == chunks)
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_finished.notify_all();
                }
            }
        }

        void loop()
        {
            uint64_t seen = 0;
            for (;;)
            {
                const std::function<void(int, int)> *job;
                int y0, y1, chunkRows, chunks;
                {
                    std::unique_lock<std::mutex> lock(m_mutex);
                    m_start.wait(lock, [&] { return m_stop || (m_job && m_generation != seen); });
                    if (m_stop)
                        return;
                    seen = m_generation;
                    job = m_job;
                    y0 = m_y0;
                    y1 = m_y1;
                    chunkRows = m_chunkRows;
                    chunks = m_chunks;
                    ++m_active;
                }
                work(*job, y0, y1, chunkRows, chunks);
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    --m_active;
                }
                m_finished.notify_all();
            }
        }

        std::vector<std::thread> m_threads;
        std::mutex m_mutex;
        std::condition_variable m_start;
        std::condition_variable m_finished;
        const std::function<void(int, int)> *m_job = nullptr;
        int m_y0 = 0, m_y1 = 0, m_chunkRows = 1, m_chunks = 0;
        int m_active = 0;
        uint64_t m_generation = 0;
        bool m_stop = false;
        std::atomic<int> m_next{0};
        std::atomic<int> m_done{0};
    };

    template <typename RowFn>
    void forEachRowBand(int y0, int y1, int64_t area, bool allowParallel, RowFn &&rows)
    {
        constexpr int64_t kMinParallelArea = 2048;
        if (y1 < y0)
            return;
        if (!allowParallel || area < kMinParallelArea || y1 - y0 < 8 || RowPool::instance().workerCount() == 0)
        {
            rows(y0, y1);
            return;
        }
        const std::function<void(int, int)> fn = std::ref(rows);
        RowPool::instance().run(y0, y1, fn);
    }

    // Byte span of whole GS pages touched by rows [y0, y1] of a buffer. One page
    // of slack covers base pointers that are not page aligned.
    struct VramSpan
    {
        uint64_t start;
        uint64_t end;
    };

    VramSpan bufferSpan(uint32_t baseBlock, uint32_t bw, uint8_t psm, uint32_t y0, uint32_t y1, uint32_t width)
    {
        constexpr uint64_t kPage = 8192u;
        const uint32_t bpp = bitsPerPixel(psm);
        const uint32_t pageW = bpp >= 16u ? 64u : 128u;
        const uint32_t pageH = bpp == 32u ? 32u : (bpp == 4u ? 128u : 64u);
        const uint64_t pagesPerRow = std::max<uint32_t>(1u, (std::max<uint32_t>(bw, 1u) * 64u) / pageW);
        const uint64_t extraCols = width > pagesPerRow * pageW ? (width + pageW - 1u) / pageW : 0u;
        const uint64_t base = static_cast<uint64_t>(baseBlock) * 256u;
        const uint64_t slack = (baseBlock % 32u) != 0u ? kPage : 0u;
        return {base + (y0 / pageH) * pagesPerRow * kPage,
                base + ((y1 / pageH) + 1u) * pagesPerRow * kPage + extraCols * kPage + slack};
    }

    bool spansOverlap(VramSpan a, VramSpan b)
    {
        constexpr uint64_t kVramBytes = 4u * 1024u * 1024u;
        if (a.end > kVramBytes || b.end > kVramBytes)
            return true;
        return a.start < b.end && b.start < a.end;
    }

    bool depthBufferUsed(const GSContext &ctx)
    {
        const uint32_t ztst = static_cast<uint32_t>((ctx.test >> 17) & 3u);
        return ztst >= 2u || (ztst == 1u && !ctx.zbuf.zmask);
    }

    VramSpan frameSpan(const GSContext &ctx, int y0, int y1)
    {
        return bufferSpan(framePageBaseToBlock(ctx.frame.fbp), ctx.frame.fbw, ctx.frame.psm,
                          static_cast<uint32_t>(std::max(y0, 0)), static_cast<uint32_t>(std::max(y1, 0)), 0u);
    }

    VramSpan depthSpan(const GSContext &ctx, int y0, int y1)
    {
        return bufferSpan(framePageBaseToBlock(ctx.zbuf.zbp), ctx.frame.fbw, ctx.zbuf.psm,
                          static_cast<uint32_t>(std::max(y0, 0)), static_cast<uint32_t>(std::max(y1, 0)), 0u);
    }

    // Texel rectangle a primitive can read. Games often declare TW/TH larger
    // than the image, so the declared size alone flags many false overlaps.
    struct TexelBounds
    {
        float u0, u1, v0, v1;
    };

    void narrowAxis(float lo, float hi, uint32_t size, uint8_t wrap, uint32_t &outLo, uint32_t &outHi)
    {
        const float maxCoord = static_cast<float>(size) - 1.0f;
        lo = std::floor(lo) - 1.0f;
        hi = std::ceil(hi) + 1.0f;
        if (wrap == 1u)
        {
            lo = std::clamp(lo, 0.0f, maxCoord);
            hi = std::clamp(hi, 0.0f, maxCoord);
        }
        if (wrap >= 2u || !(lo >= 0.0f && hi <= maxCoord && lo <= hi))
        {
            outLo = 0u;
            outHi = size - 1u;
            return;
        }
        outLo = static_cast<uint32_t>(lo);
        outHi = static_cast<uint32_t>(hi);
    }

    VramSpan textureSpan(const GSDrawState &state, const TexelBounds &bounds)
    {
        const auto &ctx = state.context;
        const uint32_t texW = std::max<uint32_t>(state.textureWidth, 1u);
        const uint32_t texH = std::max<uint32_t>(state.textureHeight, 1u);
        uint32_t u0, u1, v0, v1;
        narrowAxis(bounds.u0, bounds.u1, texW, static_cast<uint8_t>(ctx.clamp & 3u), u0, u1);
        narrowAxis(bounds.v0, bounds.v1, texH, static_cast<uint8_t>((ctx.clamp >> 2) & 3u), v0, v1);
        (void)u0;
        return bufferSpan(ctx.tex0.tbp0, ctx.tex0.tbw, ctx.tex0.psm, v0, v1, u1 + 1u);
    }

    bool textureMayOverlapTargets(const GSDrawState &state, int y0, int y1, const TexelBounds &bounds)
    {
        const auto &ctx = state.context;
        const VramSpan texture = textureSpan(state, bounds);
        if (spansOverlap(texture, frameSpan(ctx, y0, y1)))
            return true;
        return depthBufferUsed(ctx) && spansOverlap(texture, depthSpan(ctx, y0, y1));
    }

    bool canSplitRows(const GSDrawState &state, bool selfSampling, int y0, int y1)
    {
        if (selfSampling)
            return false;
        const auto &ctx = state.context;
        return !depthBufferUsed(ctx) || !spansOverlap(frameSpan(ctx, y0, y1), depthSpan(ctx, y0, y1));
    }

    uint8_t lerpChannel(uint8_t c00, uint8_t c10, uint8_t c01, uint8_t c11, float fx, float fy)
    {
        const float top = static_cast<float>(c00) + (static_cast<float>(c10) - static_cast<float>(c00)) * fx;
        const float bottom = static_cast<float>(c01) + (static_cast<float>(c11) - static_cast<float>(c01)) * fx;
        // Non-negative, so this matches std::lround without the CRT call.
        return clampU8(static_cast<int>(static_cast<double>(top + (bottom - top) * fy) + 0.5));
    }
}

namespace
{
    static constexpr uint32_t kDefaultDisplayWidth = 640u;
    static constexpr uint32_t kDefaultDisplayHeight = 448u;
    static constexpr uint32_t kHostFrameWidth = 640u;
    static constexpr uint32_t kHostFrameHeight = 512u;

    uint16_t encodeFramePixelPSMCT16(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        return static_cast<uint16_t>(((r >> 3) & 0x1Fu) |
                                     (((g >> 3) & 0x1Fu) << 5) |
                                     (((b >> 3) & 0x1Fu) << 10) |
                                     ((a >= 0x40u) ? 0x8000u : 0u));
    }

    void decodeDisplaySize(uint64_t display64, uint32_t &outWidth, uint32_t &outHeight)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);

        outWidth = (dw + 1u) / (magh + 1u);
        outHeight = dh + 1u;
        if (outWidth < 64u)
            outWidth = kDefaultDisplayWidth;
        if (outHeight < 64u)
            outHeight = kDefaultDisplayHeight;
        outWidth = std::min<uint32_t>(outWidth, kHostFrameWidth);
        outHeight = std::min<uint32_t>(outHeight, kHostFrameHeight);
    }

    GSFrameReg decodeDisplayFrame(uint64_t dispfb64)
    {
        GSFrameReg frame{};
        frame.fbp = static_cast<uint32_t>(dispfb64 & 0x1FFu);
        frame.fbw = static_cast<uint32_t>((dispfb64 >> 9) & 0x3Fu);
        frame.psm = static_cast<uint8_t>((dispfb64 >> 15) & 0x1Fu);
        return frame;
    }

    struct GSDisplayReadOrigin
    {
        uint32_t x = 0u;
        uint32_t y = 0u;
    };

    GSDisplayReadOrigin decodeDisplayReadOrigin(uint64_t dispfb64)
    {
        return {
            static_cast<uint32_t>((dispfb64 >> 32) & 0x7FFu),
            static_cast<uint32_t>((dispfb64 >> 43) & 0x7FFu)};
    }

    bool hasDisplaySetup(uint64_t display64, const GSFrameReg &frame)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);
        return frame.fbw != 0u || dw != 0u || dh != 0u || magh != 0u;
    }

    struct GSPmodeState
    {
        bool enableCrt1 = false;
        bool enableCrt2 = false;
        bool mmod = false;
        bool amod = false;
        bool slbg = false;
        uint8_t alp = 0u;
    };

    GSPmodeState decodePmode(uint64_t pmode64)
    {
        return {
            (pmode64 & 0x1ull) != 0ull,
            (pmode64 & 0x2ull) != 0ull,
            ((pmode64 >> 5) & 0x1ull) != 0ull,
            ((pmode64 >> 6) & 0x1ull) != 0ull,
            ((pmode64 >> 7) & 0x1ull) != 0ull,
            static_cast<uint8_t>((pmode64 >> 8) & 0xFFu)};
    }

    struct GSSmode2State
    {
        bool interlaced = false;
        bool frameMode = true;
    };

    GSSmode2State decodeSMode2(uint64_t smode2)
    {
        return {(smode2 & 0x1ull) != 0ull, ((smode2 >> 1) & 0x1ull) != 0ull};
    }

    void applyFieldPresentation(std::vector<uint8_t> &pixels, uint32_t width, uint32_t height, bool oddField)
    {
        if (pixels.empty() || width == 0u || height < 2u)
            return;
        const std::vector<uint8_t> source = pixels;
        for (uint32_t y = 0; y < height; ++y)
        {
            uint32_t sourceY = ((y >> 1u) << 1u) + (oddField ? 1u : 0u);
            if (sourceY >= height)
                sourceY = height - 1u;
            std::memcpy(pixels.data() + y * kHostFrameWidth * 4u,
                        source.data() + sourceY * kHostFrameWidth * 4u,
                        width * 4u);
        }
    }

    void normalizePresentationAlpha(std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        for (uint32_t y = 0; y < height; ++y)
        {
            uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
                row[x * 4u + 3u] = 255u;
        }
    }

    uint8_t blendPresentationChannel(uint8_t src, uint8_t dst, uint32_t factor)
    {
        const int delta = static_cast<int>(src) - static_cast<int>(dst);
        return GSInternal::clampU8(static_cast<int>(dst) + ((delta * static_cast<int>(factor)) / 255));
    }

    uint32_t countNonBlackPixels(const std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        uint32_t count = 0u;
        for (uint32_t y = 0; y < height; ++y)
        {
            const uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
            {
                if (row[x * 4u] != 0u || row[x * 4u + 1u] != 0u || row[x * 4u + 2u] != 0u)
                    ++count;
            }
        }
        return count;
    }
}

GSCpuBackend::GSCpuBackend()
{
    using namespace GSMem;
    static std::once_flag lookupTablesOnce;
    std::call_once(lookupTablesOnce, []()
                   { InitLookupTables(); });
    for (size_t i = 0; i <= RowPool::instance().workerCount(); ++i)
        m_lanes.push_back(std::make_unique<RasterLane>());
    for (size_t i = 0; i < kPsmHandlerCount; ++i)
    {
        switch (i)
        {
        case GS_PSM_CT32:
            m_readVramFuncs[i] = ReadCT32;
            m_writeVramFuncs[i] = WriteCT32;
            break;
        case GS_PSM_CT24:
            m_readVramFuncs[i] = ReadCT24;
            m_writeVramFuncs[i] = WriteCT24;
            break;
        case GS_PSM_CT16:
            m_readVramFuncs[i] = ReadCT16;
            m_writeVramFuncs[i] = WriteCT16;
            break;
        case GS_PSM_CT16S:
            m_readVramFuncs[i] = ReadCT16S;
            m_writeVramFuncs[i] = WriteCT16S;
            break;
        case GS_PSM_T8:
            m_readVramFuncs[i] = ReadP8;
            m_writeVramFuncs[i] = WriteP8;
            break;
        case GS_PSM_T8H:
            m_readVramFuncs[i] = ReadP8H;
            m_writeVramFuncs[i] = WriteP8H;
            break;
        case GS_PSM_T4:
            m_readVramFuncs[i] = ReadP4;
            m_writeVramFuncs[i] = WriteP4;
            break;
        case GS_PSM_T4HH:
            m_readVramFuncs[i] = ReadP4HH;
            m_writeVramFuncs[i] = WriteP4HH;
            break;
        case GS_PSM_T4HL:
            m_readVramFuncs[i] = ReadP4HL;
            m_writeVramFuncs[i] = WriteP4HL;
            break;
        case GS_PSM_Z32:
            m_readVramFuncs[i] = ReadZ32;
            m_writeVramFuncs[i] = WriteZ32;
            break;
        case GS_PSM_Z24:
            m_readVramFuncs[i] = ReadZ24;
            m_writeVramFuncs[i] = WriteZ24;
            break;
        case GS_PSM_Z16:
            m_readVramFuncs[i] = ReadZ16;
            m_writeVramFuncs[i] = WriteZ16;
            break;
        case GS_PSM_Z16S:
            m_readVramFuncs[i] = ReadZ16S;
            m_writeVramFuncs[i] = WriteZ16S;
            break;
        default:
            m_readVramFuncs[i] = ReadNull;
            m_writeVramFuncs[i] = WriteNull;
            break;
        }
    }
    Reset();
    if (const char *linear = std::getenv("PS2X_GS_LINEAR"); linear != nullptr && linear[0] == '0')
        forEachLane([](RasterLane &entry) { entry.linear.SetEnabled(false); });
}

void GSCpuBackend::SetDeferTriangles(bool enabled)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!enabled)
        FlushDeferredUnlocked();
    m_deferTriangles = enabled;
}

GSCpuBackend::RasterLane &GSCpuBackend::lane()
{
    return *m_lanes[t_rasterLane < m_lanes.size() ? t_rasterLane : 0u];
}

void GSCpuBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    if (vram && vramSize < GSMem::MEMORY_SIZE)
        throw std::invalid_argument("GS CPU backend requires at least 4 MiB of VRAM");

    std::lock_guard<std::mutex> lock(m_mutex);
    m_vram = vram;
    m_vramSize = vramSize;
    ResetUnlocked();
}

void GSCpuBackend::Reset()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    ResetUnlocked();
}

void GSCpuBackend::ResetUnlocked()
{
    m_clut.fill(0u);
    m_gpuClutHash = 0;
    m_clutHashed = false;
    for (ClutMemo &memo : m_clutMemo)
        memo.key = UINT32_MAX;
    m_clutCbp.fill(0u);
    m_deferred.clear();
    m_deferredTextures.clear();
    forEachLane([](RasterLane &entry)
    {
        entry.pages.Invalidate();
        entry.linear.DropAll();
        entry.linear.Resume();
    });
    m_transfer = {};
    m_transfer.direction = 3u;
    m_transferState = {};
    m_transferState.direction = 3u;
    m_localToHostBuffer.clear();
    m_localToHostReadPos = 0u;
    if (m_gpu)
    {
        m_gpu->Sync(GpuOps());
        m_gpu->InvalidateAll();
        m_gpu->NoteClut(m_gpuClutHash);
    }
}

GsGpuRaster::Ops GSCpuBackend::GpuOps() const
{
    GsGpuRaster::Ops ops;
    ops.user = const_cast<GSCpuBackend *>(this);
    ops.readPixel = &GSCpuBackend::GpuReadPixel;
    ops.writePixel = &GSCpuBackend::GpuWritePixel;
    ops.expandTexture = &GSCpuBackend::GpuExpandTexture;
    ops.vram = m_vram;
    ops.vramSize = m_vramSize;
    return ops;
}

uint32_t GSCpuBackend::GpuReadPixel(void *user, uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y)
{
    return static_cast<GSCpuBackend *>(user)->ReadVramUnlocked(psm, base, bw, x, y);
}

void GSCpuBackend::GpuWritePixel(void *user, uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    static_cast<GSCpuBackend *>(user)->WriteVramDrawUnlocked(psm, base, bw, x, y, value);
}

void GSCpuBackend::GpuExpandTexture(void *user, const GSDrawState &state, uint32_t *dst, uint32_t width, uint32_t height)
{
    auto *self = static_cast<GSCpuBackend *>(user);
    const GSTex0Reg &tex = state.context.tex0;
    const uint32_t bw = std::max<uint32_t>(tex.tbw, 1u);
    const bool fourBit = isFourBitIndexedPsm(tex.psm);
    const bool indexed = fourBit || isEightBitIndexedPsm(tex.psm);
    const bool sixteen = tex.psm == GS_PSM_CT16 || tex.psm == GS_PSM_CT16S || tex.psm == GS_PSM_Z16 || tex.psm == GS_PSM_Z16S;
    uint32_t decoded[256]{};
    if (indexed)
    {
        const uint32_t entries = fourBit ? 16u : 256u;
        for (uint32_t i = 0; i < entries; ++i)
            decoded[i] = self->LookupCLUT(state, static_cast<uint8_t>(i), tex.cpsm, tex.csm, tex.csa, tex.psm);
    }
    const uint32_t indexMask = fourBit ? 0x0Fu : 0xFFu;
    for (uint32_t y = 0; y < height; ++y)
    {
        uint32_t *row = dst + static_cast<size_t>(y) * width;
        for (uint32_t x = 0; x < width; ++x)
        {
            const uint32_t raw = self->ReadVramUnlocked(tex.psm, tex.tbp0, bw, x, y);
            if (indexed)
                row[x] = decoded[raw & indexMask];
            else if (sixteen)
                row[x] = applyTexa(state.texa, tex.psm, Rgba5551ToRgba8888(static_cast<uint16_t>(raw)));
            else if (tex.psm == GS_PSM_CT24 || tex.psm == GS_PSM_Z24)
                row[x] = applyTexa(state.texa, tex.psm, raw & 0x00FFFFFFu);
            else
                row[x] = applyTexa(state.texa, tex.psm, raw);
        }
    }
}

void GSCpuBackend::SyncGpu() const
{
    if (!m_gpu || !m_gpu->Sync(GpuOps()))
        return;
    const_cast<GSCpuBackend *>(this)->forEachLane([](RasterLane &entry)
    {
        entry.pages.Invalidate();
        entry.linear.DropAll();
    });
}

void GSCpuBackend::ReleaseGpuTargets()
{
    SyncGpu();
    if (!m_gpu)
        return;
    m_gpu->InvalidateAll();
    forEachLane([](RasterLane &entry)
    {
        entry.pages.Invalidate();
        entry.linear.DropAll();
    });
}

void GSCpuBackend::NoteGpuWrite(uint32_t beginBlock, uint32_t endBlock)
{
    if (!m_gpu)
        return;
    m_gpu->InvalidateRange(beginBlock, endBlock, GpuOps());
    forEachLane([](RasterLane &entry)
    {
        entry.pages.Invalidate();
        entry.linear.DropAll();
    });
}

bool GSCpuBackend::DrawOnGpu(const GSPrimitiveBatch &batch)
{
    if (!m_gpuTried)
    {
        m_gpuTried = true;
        m_gpu = GsGpuRaster::Create();
    }
    if (!m_gpu)
        return false;
    FlushDeferredUnlocked();
    if (m_gpu->Draw(batch, GpuOps()))
        return true;
    ReleaseGpuTargets();
    return false;
}

void GSCpuBackend::Submit(const GSPrimitiveBatch &batch)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || batch.vertexCount == 0u)
        return;
    if (DrawOnGpu(batch))
        return;
    if (TryDeferTriangle(batch))
        return;
    FlushDeferredUnlocked();
    DrawPrimitive(batch);
}

void GSCpuBackend::SubmitTriangles(const GSDrawState &state, const GSVertex *vertices, uint32_t count)
{
    GSPrimitiveBatch batch;
    batch.state = state;
    batch.vertexCount = 3u;
    for (uint32_t i = 0u; i + 2u < count;)
    {
        if (m_gpu)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_vram)
                return;
            FlushDeferredUnlocked();
            i += m_gpu->DrawTriangles(state, vertices + i, count - i, GpuOps());
            if (i + 2u >= count)
                return;
        }
        // No GPU raster yet, or one it cannot take.
        batch.vertices[0] = vertices[i];
        batch.vertices[1] = vertices[i + 1u];
        batch.vertices[2] = vertices[i + 2u];
        Submit(batch);
        i += 3u;
    }
}

void GSCpuBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || (!isFourBitIndexedPsm(tex0.psm) && !isEightBitIndexedPsm(tex0.psm)))
        return;

    switch (tex0.cld)
    {
    case 0u:
    case 6u:
    case 7u:
        return;
    case 1u:
        break;
    case 2u:
        m_clutCbp[0] = tex0.cbp;
        break;
    case 3u:
        m_clutCbp[1] = tex0.cbp;
        break;
    case 4u:
        if (m_clutCbp[0] == tex0.cbp)
            return;
        m_clutCbp[0] = tex0.cbp;
        break;
    case 5u:
        if (m_clutCbp[1] == tex0.cbp)
            return;
        m_clutCbp[1] = tex0.cbp;
        break;
    default:
        return;
    }

    FlushDeferredUnlocked();
    LoadClutUnlocked(tex0, texclut);
}

void GSCpuBackend::LoadClutUnlocked(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    const bool fourBit = isFourBitIndexedPsm(tex0.psm);
    const bool sixteenBit = tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S;
    const bool thirtyTwoBit = tex0.cpsm == GS_PSM_CT32 || tex0.cpsm == GS_PSM_CT24;
    if (!sixteenBit && !thirtyTwoBit)
        return;

    const uint32_t entryCount = fourBit ? 16u : 256u;
    const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
    const uint32_t destinationBase = (static_cast<uint32_t>(tex0.csa) & csaMask) << 4u;

    const bool loadCsm1Suffix = tex0.csm == 0u && thirtyTwoBit && !fourBit;
    const uint32_t firstEntry = loadCsm1Suffix ? destinationBase : 0u;

    // CSM1 sources are blocks 0-3 (CT32) or 0-1 (CT16/CT16S) of the page at CBP.
    const ClutMemo *memo = nullptr;
    const uint32_t sourceByte = static_cast<uint32_t>(tex0.cbp) * 256u;
    if (tex0.csm == 0u && sourceByte + kClutSourceBytes <= m_vramSize)
    {
        ClutMemo &slot = m_clutMemo[(tex0.cbp ^ (tex0.cbp >> 6u)) % m_clutMemo.size()];
        const uint32_t key = static_cast<uint32_t>(tex0.cbp) | (static_cast<uint32_t>(tex0.cpsm) << 14u) |
                             (fourBit ? 1u << 20u : 0u);
        if (slot.key != key || std::memcmp(slot.source.data(), m_vram + sourceByte, kClutSourceBytes) != 0)
        {
            slot.key = key;
            std::memcpy(slot.source.data(), m_vram + sourceByte, kClutSourceBytes);
            lane().pages.Invalidate(); // read live VRAM, as the bytes above
            for (uint32_t entry = 0; entry < entryCount; ++entry)
            {
                const uint32_t sourceIndex = swizzleClutIndexCSM1(entry);
                slot.entries[entry] = ReadTextureVramUnlocked(tex0.cpsm, tex0.cbp, 1u, sourceIndex & 0x0Fu, sourceIndex >> 4u);
            }
        }
        memo = &slot;
    }

    bool changed = false;
    const auto store = [&](uint32_t destination, uint16_t value)
    {
        changed |= m_clut[destination] != value;
        m_clut[destination] = value;
    };
    // The usual load: whole entries from the memo to a run that does not wrap.
    // Eight at a time, low halves to the run and high halves 256 further.
    uint32_t remaining = firstEntry;
    const uint32_t runStart = loadCsm1Suffix ? firstEntry : destinationBase;
    if (memo && firstEntry < entryCount && runStart + (entryCount - firstEntry) <= (sixteenBit ? 512u : 256u))
    {
        __m128i different = _mm_setzero_si128();
        const auto storeEight = [&](uint32_t destination, __m128i values)
        {
            __m128i *to = reinterpret_cast<__m128i *>(m_clut.data() + destination);
            different = _mm_or_si128(different, _mm_xor_si128(_mm_loadu_si128(to), values));
            _mm_storeu_si128(to, values);
        };
        for (; remaining < entryCount; remaining += 8u) // both ends are multiples of 16
        {
            const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i *>(memo->entries.data() + remaining));
            const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i *>(memo->entries.data() + remaining + 4u));
            const uint32_t destination = runStart + (remaining - firstEntry);
            // Sign-extended first, so the signed pack keeps all 16 bits.
            storeEight(destination, _mm_packs_epi32(_mm_srai_epi32(_mm_slli_epi32(a, 16), 16),
                                                    _mm_srai_epi32(_mm_slli_epi32(b, 16), 16)));
            if (!sixteenBit)
                storeEight(destination + 256u, _mm_packs_epi32(_mm_srai_epi32(a, 16), _mm_srai_epi32(b, 16)));
        }
        changed = _mm_movemask_epi8(_mm_cmpeq_epi8(different, _mm_setzero_si128())) != 0xFFFF;
    }
    for (uint32_t entry = remaining; entry < entryCount; ++entry)
    {
        if (memo)
        {
            const uint32_t raw = memo->entries[entry];
            const uint32_t destination = (loadCsm1Suffix ? entry : destinationBase + entry) & (sixteenBit ? 0x1FFu : 0x0FFu);
            store(destination, static_cast<uint16_t>(raw & 0xFFFFu));
            if (!sixteenBit)
                store(destination + 256u, static_cast<uint16_t>(raw >> 16u));
            continue;
        }
        uint32_t sourceX = 0u;
        uint32_t sourceY = 0u;
        uint32_t sourceWidth = 1u;

        if (tex0.csm == 0u)
        {
            const uint32_t sourceIndex = swizzleClutIndexCSM1(entry);
            sourceX = sourceIndex & 0x0Fu;
            sourceY = sourceIndex >> 4u;
        }
        else
        {
            sourceWidth = texclut.cbw != 0u ? static_cast<uint32_t>(texclut.cbw) : 1u;
            sourceX = (static_cast<uint32_t>(texclut.cou) << 4u) + entry;
            sourceY = static_cast<uint32_t>(texclut.cov);
        }

        const uint32_t raw = ReadTextureVramUnlocked(tex0.cpsm, tex0.cbp, sourceWidth, sourceX, sourceY); 
        const uint32_t destination = (loadCsm1Suffix ? entry : destinationBase + entry) & (sixteenBit ? 0x1FFu : 0x0FFu);
        if (sixteenBit)
        {
            store(destination, static_cast<uint16_t>(raw));
        }
        else
        {
            store(destination, static_cast<uint16_t>(raw & 0xFFFFu));
            store(destination + 256u, static_cast<uint16_t>(raw >> 16u));
        }
    }
    if (changed)
        m_clutHashed = false;
    if (!m_gpu || m_clutHashed)
        return;
    // Four independent lanes of 8 bytes, folded at the end.
    static_assert(sizeof(m_clut) % 32u == 0u);
    uint64_t lanes[4] = {14695981039346656037ull, 0x9E3779B97F4A7C15ull, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull};
    const uint8_t *clutBytes = reinterpret_cast<const uint8_t *>(m_clut.data());
    for (size_t at = 0; at < sizeof(m_clut); at += 32u)
    {
        uint64_t words[4];
        std::memcpy(words, clutBytes + at, sizeof(words));
        for (int i = 0; i < 4; ++i)
        {
            const uint64_t mixed = (lanes[i] ^ words[i]) * 0x9FB21C651E98DF25ull;
            lanes[i] = mixed ^ (mixed >> 32u);
        }
    }
    uint64_t hash = 14695981039346656037ull;
    for (const uint64_t value : lanes)
    {
        hash = (hash ^ value) * 0x9FB21C651E98DF25ull;
        hash ^= hash >> 29u;
    }
    m_clutHashed = true;
    if (hash == m_gpuClutHash)
        return;
    m_gpuClutHash = hash;
    m_gpu->NoteClut(hash);
}

void GSCpuBackend::Flush()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    FlushDeferredUnlocked();
}

void GSCpuBackend::LatchPresent(uint32_t fbp)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    FlushDeferredUnlocked();
    if (m_gpu)
        m_gpu->LatchPresent(fbp);
}

void GSCpuBackend::TextureFlush()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    FlushDeferredUnlocked();
    forEachLane([](RasterLane &entry)
    {
        entry.pages.Invalidate();
        entry.linear.DropAll();
    });
    // A flush means writes before it are visible. Those writes already dropped
    // the textures they overlapped. The CLUT changes on its own hash.
}

void GSCpuBackend::Sync(GSSyncReason)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    FlushDeferredUnlocked();
    SyncGpu();
}

uint32_t GSCpuBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    FlushDeferredUnlocked();
    SyncGpu();
    return ReadVramUnlocked(psm, base, bw, x, y);
}

uint32_t GSCpuBackend::ReadVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    if (!m_vram)
        return 0u;
    return m_readVramFuncs[psm & 0x3Fu](m_vram, base, bw, x, y);
}

uint32_t GSCpuBackend::ReadTextureVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y)
{
    if (!m_vram)
        return 0u;

    return GSMem::ReadTexture(lane().pages, m_vram, psm, base, bw, x, y);
}

void GSCpuBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    FlushDeferredUnlocked();
    const uint32_t begin = base & ~31u;
    const uint32_t rows = y / 32u + 2u;
    const uint32_t paddedEnd = begin + std::max(64u, bw * 32u * rows);
    if (m_gpu)
    {
        // The padded span covers the frame the GPU is drawing. A texture only
        // loses its copy when the written page actually overlaps it.
        m_gpu->InvalidateTargets(begin, paddedEnd);
        uint16_t physA = 0u;
        uint16_t physB = 0u;
        if (physicalPages(psm, base, bw, x, y, physA, physB))
        {
            const uint32_t pageA = static_cast<uint32_t>(physA) * 32u;
            const uint32_t pageB = physB == GSMem::LinearTextureCache::kNoPage
                                       ? pageA + 32u
                                       : (static_cast<uint32_t>(std::max(physA, physB)) + 1u) * 32u;
            m_gpu->InvalidateTextures(std::min(pageA, pageB), std::max(pageA + 32u, pageB));
        }
        else
            m_gpu->InvalidateTextures(begin, paddedEnd);
    }
    // The page buffer keeps its texels until TEXFLUSH, as on the GS.
    forEachLane([this](RasterLane &entry)
    {
        if (m_gpu)
            entry.pages.Invalidate();
        entry.linear.DropAll();
    });
    WriteVramUnlocked(psm, base, bw, x, y, value);
}

void GSCpuBackend::WriteVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    if (!m_vram)
        return;
    m_writeVramFuncs[psm & 0x3Fu](m_vram, base, bw, x, y, value);
    uint16_t physA = 0u;
    uint16_t physB = 0u;
    const bool paged = physicalPages(psm, base, bw, x, y, physA, physB);
    forEachLane([&](RasterLane &entry)
    {
        if (paged)
            entry.linear.NoteWrite(physA, physB);
        else
            entry.linear.DropAll();
    });
}

void GSCpuBackend::WriteVramDrawUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    m_writeVramFuncs[psm & 0x3Fu](m_vram, base, bw, x, y, value);
}

void GSCpuBackend::InvalidateDrawTargets(const GSDrawState &state)
{
    const auto &ctx = state.context;
    const int y0 = ctx.scissor.y0;
    const int y1 = ctx.scissor.y1;
    const int x1 = ctx.scissor.x1;
    auto invalidate = [&](uint32_t psm, uint32_t base)
    {
        uint32_t first = 0u;
        uint32_t count = 0u;
        const bool paged = targetPageRange(psm, base, ctx.frame.fbw, y0, y1, x1, first, count);
        forEachLane([&](RasterLane &entry)
        {
            if (paged)
                entry.linear.NoteWriteRange(first, count);
            else
                entry.linear.DropAll();
        });
    };
    invalidate(ctx.frame.psm, framePageBaseToBlock(ctx.frame.fbp));
    if (!ctx.zbuf.zmask)
        invalidate(ctx.zbuf.psm, framePageBaseToBlock(ctx.zbuf.zbp));
}

void GSCpuBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    FlushDeferredUnlocked();
    SyncGpu();
    if (!m_vram || m_vramSize == 0u)
    {
        out.clear();
        return;
    }
    out.resize(m_vramSize);
    std::memcpy(out.data(), m_vram, m_vramSize);
}

GSTransferSnapshot GSCpuBackend::GetTransferSnapshot() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    GSTransferSnapshot result = m_transferState;
    result.localToHostPendingBytes = m_localToHostReadPos < m_localToHostBuffer.size()
                                         ? m_localToHostBuffer.size() - m_localToHostReadPos
                                         : 0u;
    return result;
}

void GSCpuBackend::DrawPrimitive(const GSPrimitiveBatch &batch)
{
    forEachLane([](RasterLane &entry) { entry.linear.BeginDraw(); });
    const GSDrawState &state = batch.state;
    const auto &ctx = state.context;
    InvalidateDrawTargets(state);
    PS2_IF_AGRESSIVE_LOGS({
        const uint32_t primitiveIndex = s_debugPrimitiveCount.fetch_add(1u, std::memory_order_relaxed);
        if (primitiveIndex < 64u)
        {
            std::cout << "[gs:prim] idx=" << primitiveIndex
                      << " type=" << static_cast<uint32_t>(state.prim.type)
                      << " tme=" << static_cast<uint32_t>(state.prim.tme)
                      << " abe=" << static_cast<uint32_t>(state.prim.abe)
                      << " fst=" << static_cast<uint32_t>(state.prim.fst)
                      << " ctxt=" << static_cast<uint32_t>(state.prim.ctxt)
                      << " fbp=" << ctx.frame.fbp
                      << " fbw=" << ctx.frame.fbw
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm) << std::dec
                      << " tex0=("
                      << "tbp0=" << ctx.tex0.tbp0
                      << " tbw=" << static_cast<uint32_t>(ctx.tex0.tbw)
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
                      << " tw=" << static_cast<uint32_t>(ctx.tex0.tw)
                      << " th=" << static_cast<uint32_t>(ctx.tex0.th)
                      << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc)
                      << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                      << " cbp=" << ctx.tex0.cbp
                      << " cpsm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.cpsm) << std::dec
                      << " csm=" << static_cast<uint32_t>(ctx.tex0.csm)
                      << " csa=" << static_cast<uint32_t>(ctx.tex0.csa)
                      << ")"
                      << " texclut=("
                      << "cbw=" << static_cast<uint32_t>(state.texclut.cbw)
                      << " cou=" << static_cast<uint32_t>(state.texclut.cou)
                      << " cov=" << state.texclut.cov
                      << ")"
                      << " ofx=" << (ctx.xyoffset.ofx >> 4)
                      << " ofy=" << (ctx.xyoffset.ofy >> 4)
                      << " scissor=(" << ctx.scissor.x0
                      << "," << ctx.scissor.y0
                      << ")-(" << ctx.scissor.x1
                      << "," << ctx.scissor.y1 << ")"
                      << " test=0x" << std::hex << ctx.test
                      << " alpha=0x" << ctx.alpha
                      << std::dec
                      << " v0=(" << batch.vertices[0].x << "," << batch.vertices[0].y << ")"
                      << " uv0=(" << (batch.vertices[0].u >> 4) << "," << (batch.vertices[0].v >> 4) << ")"
                      << " stq0=(" << batch.vertices[0].s << "," << batch.vertices[0].t << "," << batch.vertices[0].q << ")"
                      << " v1=(" << batch.vertices[1].x << "," << batch.vertices[1].y << ")"
                      << " uv1=(" << (batch.vertices[1].u >> 4) << "," << (batch.vertices[1].v >> 4) << ")"
                      << " stq1=(" << batch.vertices[1].s << "," << batch.vertices[1].t << "," << batch.vertices[1].q << ")"
                      << " v2=(" << batch.vertices[2].x << "," << batch.vertices[2].y << ")"
                      << " uv2=(" << (batch.vertices[2].u >> 4) << "," << (batch.vertices[2].v >> 4) << ")"
                      << " stq2=(" << batch.vertices[2].s << "," << batch.vertices[2].t << "," << batch.vertices[2].q << ")"
                      << " rgba0=(" << static_cast<uint32_t>(batch.vertices[0].r) << ","
                      << static_cast<uint32_t>(batch.vertices[0].g) << ","
                      << static_cast<uint32_t>(batch.vertices[0].b) << ","
                      << static_cast<uint32_t>(batch.vertices[0].a) << ")"
                      << " rgba1=(" << static_cast<uint32_t>(batch.vertices[1].r) << ","
                      << static_cast<uint32_t>(batch.vertices[1].g) << ","
                      << static_cast<uint32_t>(batch.vertices[1].b) << ","
                      << static_cast<uint32_t>(batch.vertices[1].a) << ")"
                      << " rgba2=(" << static_cast<uint32_t>(batch.vertices[2].r) << ","
                      << static_cast<uint32_t>(batch.vertices[2].g) << ","
                      << static_cast<uint32_t>(batch.vertices[2].b) << ","
                      << static_cast<uint32_t>(batch.vertices[2].a) << ")"
                      << std::endl;
        }
    });

    PS2_IF_AGRESSIVE_LOGS({
        if ((state.prim.ctxt != 0u || ctx.frame.fbp == 150u) &&
            s_debugContext1PrimitiveCount.fetch_add(1u, std::memory_order_relaxed) < 32u)
        {
            std::cout << "[gs:copy-prim]"
                      << " type=" << static_cast<uint32_t>(state.prim.type)
                      << " tme=" << static_cast<uint32_t>(state.prim.tme)
                      << " abe=" << static_cast<uint32_t>(state.prim.abe)
                      << " fst=" << static_cast<uint32_t>(state.prim.fst)
                      << " ctxt=" << static_cast<uint32_t>(state.prim.ctxt)
                      << " fbp=" << ctx.frame.fbp
                      << " fbw=" << ctx.frame.fbw
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm) << std::dec
                      << " tex0=("
                      << "tbp0=" << ctx.tex0.tbp0
                      << " tbw=" << static_cast<uint32_t>(ctx.tex0.tbw)
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
                      << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc)
                      << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                      << " cbp=" << ctx.tex0.cbp
                      << " cpsm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.cpsm) << std::dec
                      << " csm=" << static_cast<uint32_t>(ctx.tex0.csm)
                      << " csa=" << static_cast<uint32_t>(ctx.tex0.csa)
                      << ")"
                      << " texclut=("
                      << "cbw=" << static_cast<uint32_t>(state.texclut.cbw)
                      << " cou=" << static_cast<uint32_t>(state.texclut.cou)
                      << " cov=" << state.texclut.cov
                      << ")"
                      << " ofx=" << (ctx.xyoffset.ofx >> 4)
                      << " ofy=" << (ctx.xyoffset.ofy >> 4)
                      << " scissor=(" << ctx.scissor.x0
                      << "," << ctx.scissor.y0
                      << ")-(" << ctx.scissor.x1
                      << "," << ctx.scissor.y1 << ")"
                      << " test=0x" << std::hex << ctx.test
                      << " alpha=0x" << ctx.alpha
                      << std::dec << std::endl;
        }
    });

    switch (state.prim.type)
    {
    case GS_PRIM_SPRITE:
        DrawSprite(batch);
        break;
    case GS_PRIM_TRIANGLE:
    case GS_PRIM_TRISTRIP:
    case GS_PRIM_TRIFAN:
        DrawTriangle(batch);
        break;
    case GS_PRIM_LINE:
    case GS_PRIM_LINESTRIP:
        // Lines do not check whether they sample their own target.
        if (state.prim.tme)
            lane().linear.Suspend();
        DrawLine(batch);
        if (state.prim.tme)
            lane().linear.Resume();
        break;
    case GS_PRIM_POINT:
    {
        const GSVertex &v = batch.vertices[0];
        const auto &ctx = state.context;
        int px = static_cast<int>(v.x) - (ctx.xyoffset.ofx >> 4);
        int py = static_cast<int>(v.y) - (ctx.xyoffset.ofy >> 4);
        WritePixel(state, px, py, static_cast<u32>(v.z), v.r, v.g, v.b, v.a, v.fog);
        break;
    }
    default:
        break;
    }
}

void GSCpuBackend::WritePixel(const GSDrawState &state, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog)
{
    const auto &ctx = state.context;
    if (x < ctx.scissor.x0 || x > ctx.scissor.x1 || y < ctx.scissor.y0 || y > ctx.scissor.y1)
        return;

    if (state.prim.fge)
    {
        const uint32_t inverseFog = 255u - fog;
        auto applyFog = [&](uint8_t input, uint8_t fogColor) -> uint8_t
        {
            return static_cast<uint8_t>(((static_cast<uint32_t>(fog) * input) >> 8) + ((inverseFog * fogColor) >> 8));
        };

        r = applyFog(r, state.fogR);
        g = applyFog(g, state.fogG);
        b = applyFog(b, state.fogB);
    }

    const u32 fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
    const u32 fbw = std::max<u32>(ctx.frame.fbw, 1u);
    const u32 fpsm = ctx.frame.psm;
    const u32 zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
    const u32 zpsm = ctx.zbuf.psm;

    const PixelWriteMask writeMask = classifyAlphaTest(ctx.test, a, static_cast<uint8_t>(fpsm));
    if (!writeMask.writesAnything())
    {
        return;
    }

    const uint32_t ztestMethod = static_cast<uint32_t>((ctx.test >> 17) & 3u);
    const bool alphaBlendEnabled = state.prim.abe;
    const bool preserveDestinationAlpha = writeMask.writeRgb && !writeMask.writeAlpha && fpsm == GS_PSM_CT32;
    const bool destinationAlphaTestNeedsRead = ((ctx.test >> 14) & 0x1u) != 0u && (fpsm == GS_PSM_CT32 || fpsm == GS_PSM_CT16 || fpsm == GS_PSM_CT16S);

    // small optimization, avoid reading the framebuffer for simple draws
    // TODO: only one address lookup for rmw
    const bool frmw = destinationAlphaTestNeedsRead || (writeMask.writesFramebuffer() && ((ctx.frame.fbmsk != 0) || alphaBlendEnabled || preserveDestinationAlpha));

    u32 rawFramebufferPixel = 0;
    u32 fbrgba = 0;
    if (frmw)
    {
        rawFramebufferPixel = ReadVramUnlocked(fpsm, fbp, fbw, x, y);
        fbrgba = rawFramebufferPixel;

        if (bitsPerPixel(fpsm) == 16)
        {
            fbrgba = Rgba5551ToRgba8888(fbrgba);
        }
        else if (fpsm == GS_PSM_CT24)
        {
            // The GS supplies 0x80 as destination alpha for RGB24 blending.
            fbrgba |= 0x80000000u;
        }
    }

    if (!passesDestinationAlphaTest(ctx.test, static_cast<uint8_t>(fpsm), rawFramebufferPixel))
    {
        return;
    }

    bool zpass = false;
    uint32_t storedZ = 0u;
    switch (ztestMethod)
    {
    case 0:
        zpass = false;
        break;
    case 1:
        zpass = true;
        break;
    case 2:
        storedZ = ReadVramUnlocked(zpsm, zbp, fbw, x, y);
        zpass = static_cast<uint32_t>(z) >= storedZ;
        break;
    case 3:
        storedZ = ReadVramUnlocked(zpsm, zbp, fbw, x, y);
        zpass = static_cast<uint32_t>(z) > storedZ;
        break;
    }

    if (!zpass)
    {
        return;
    }

    if (writeMask.writesFramebuffer())
    {
        const u8 srcR = r;
        const u8 srcG = g;
        const u8 srcB = b;

        if (state.prim.abe)
        {
            uint8_t dr = fbrgba & 0xFF;
            uint8_t dg = (fbrgba >> 8) & 0xFF;
            uint8_t db = (fbrgba >> 16) & 0xFF;
            uint8_t da = (fbrgba >> 24) & 0xFF;

            // PABE disables alpha blending when the source alpha MSB is clear.
            if (!(state.pabe && (a & 0x80u) == 0u))
            {
                uint64_t alphaReg = ctx.alpha;
                uint8_t asel = alphaReg & 3;
                uint8_t bsel = (alphaReg >> 2) & 3;
                uint8_t csel = (alphaReg >> 4) & 3;
                uint8_t dsel = (alphaReg >> 6) & 3;
                uint8_t fix = static_cast<uint8_t>((alphaReg >> 32) & 0xFF);

                auto pickRGB = [&](uint8_t sel, int cs, int cd) -> int
                {
                    if (sel == 0)
                        return cs;
                    if (sel == 1)
                        return cd;
                    return 0;
                };
                int cAlpha = (csel == 0) ? a : (csel == 1) ? da
                                                           : fix;

                r = clampU8(((pickRGB(asel, r, dr) - pickRGB(bsel, r, dr)) * cAlpha >> 7) + pickRGB(dsel, r, dr));
                g = clampU8(((pickRGB(asel, g, dg) - pickRGB(bsel, g, dg)) * cAlpha >> 7) + pickRGB(dsel, g, dg));
                b = clampU8(((pickRGB(asel, b, db) - pickRGB(bsel, b, db)) * cAlpha >> 7) + pickRGB(dsel, b, db));
            }
            else
            {
                r = srcR;
                g = srcG;
                b = srcB;
            }
        }

        if (writeMask.writeAlpha && (ctx.fba & 0x1ull) != 0ull && ctx.frame.psm != GS_PSM_CT24)
        {
            a = static_cast<uint8_t>(a | 0x80u);
        }

        u32 pixel = pack32(r, g, b, a);

        if (ctx.frame.fbmsk != 0)
        {
            pixel = (pixel & ~ctx.frame.fbmsk) | (fbrgba & ctx.frame.fbmsk);
        }

        if (preserveDestinationAlpha)
        {
            pixel = (pixel & 0x00FFFFFFu) | (fbrgba & 0xFF000000u);
        }

        // format conversion
        if (bitsPerPixel(fpsm) == 16)
        {
            pixel = Rgba8888ToRgba5551(pixel);
        }

        WriteVramDrawUnlocked(fpsm, fbp, fbw, x, y, pixel);
    }

    if (writeMask.writeDepth && !ctx.zbuf.zmask)
    {
        WriteVramDrawUnlocked(zpsm, zbp, fbw, x, y, z);
    }
}

uint32_t GSCpuBackend::LookupCLUT(const GSDrawState &state,
                                  uint8_t index,
                                  uint8_t cpsm,
                                  uint8_t csm,
                                  uint8_t csa,
                                  uint8_t sourcePsm)
{
    const bool sixteenBit = cpsm == GS_PSM_CT16 || cpsm == GS_PSM_CT16S;
    const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
    const uint32_t clutBase = (static_cast<uint32_t>(csa) & csaMask) << 4u;
    const uint32_t sourceIndex = isFourBitIndexedPsm(sourcePsm)
                                     ? (static_cast<uint32_t>(index) & 0x0Fu)
                                     : static_cast<uint32_t>(index);

    uint32_t clutIndex = (clutBase + sourceIndex) & (sixteenBit ? 0x1FFu : 0x0FFu);
    if (!sixteenBit && csm == 0u && isEightBitIndexedPsm(sourcePsm))
    {
        const uint32_t block = std::min((sourceIndex & 0xF0u) + clutBase, 240u);
        clutIndex = block + (sourceIndex & 0x0Fu);
    }

    switch (cpsm)
    {
    case GS_PSM_CT32:
    {
        const uint32_t raw = static_cast<uint32_t>(m_clut[clutIndex]) | (static_cast<uint32_t>(m_clut[clutIndex + 256u]) << 16u);
        return applyTexa(state.texa, cpsm, raw);
    }
    case GS_PSM_CT24:
    {
        const uint32_t raw = static_cast<uint32_t>(m_clut[clutIndex]) | (static_cast<uint32_t>(m_clut[clutIndex + 256u]) << 16u);
        return applyTexa(state.texa, cpsm, raw & 0x00FFFFFFu);
    }
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
        return applyTexa(state.texa, cpsm, Rgba5551ToRgba8888(m_clut[clutIndex]));
    default:
        break;
    }

    return 0xFFFF00FFu;
}

uint32_t GSCpuBackend::SampleTexture(const GSDrawState &state, float s, float t, float q, uint16_t u, uint16_t v)
{
    const auto &ctx = state.context;
    const auto &tex = ctx.tex0;

    const int texW = state.textureWidth;
    const int texH = state.textureHeight;
    const uint64_t clamp = ctx.clamp;
    const uint8_t wrapU = static_cast<uint8_t>(clamp & 0x3u);
    const uint8_t wrapV = static_cast<uint8_t>((clamp >> 2) & 0x3u);
    const uint16_t minU = static_cast<uint16_t>((clamp >> 4) & 0x3FFu);
    const uint16_t maxU = static_cast<uint16_t>((clamp >> 14) & 0x3FFu);
    const uint16_t minV = static_cast<uint16_t>((clamp >> 24) & 0x3FFu);
    const uint16_t maxV = static_cast<uint16_t>((clamp >> 34) & 0x3FFu);

    float texUf, texVf;
    if (state.prim.fst)
    {
        texUf = static_cast<float>(u) / 16.0f;
        texVf = static_cast<float>(v) / 16.0f;
    }
    else
    {
        const float invQ = 1.0f / fabsQ(q);
        texUf = s * invQ * static_cast<float>(texW);
        texVf = t * invQ * static_cast<float>(texH);
    }

    auto samplePoint = [&](int sampleU, int sampleV) -> uint32_t
    {
        sampleU = wrapTextureCoordinate(sampleU, texW, wrapU, minU, maxU);
        sampleV = wrapTextureCoordinate(sampleV, texH, wrapV, minV, maxV);

        u32 out = 0u;
        uint32_t pageW = 0u;
        uint32_t pageH = 0u;
        if (sampleU >= 0 && sampleV >= 0)
        {
            if (const uint32_t *page = CachedTexturePage(tex.psm, tex.tbp0, tex.tbw,
                                                         static_cast<uint32_t>(sampleU), static_cast<uint32_t>(sampleV),
                                                         pageW, pageH))
            {
                const uint32_t lx = static_cast<uint32_t>(sampleU) % pageW;
                const uint32_t ly = static_cast<uint32_t>(sampleV) % pageH;
                return applyTexa(state.texa, tex.psm, page[ly * pageW + lx]);
            }
        }
        out = ReadTextureVramUnlocked(tex.psm, tex.tbp0, tex.tbw, static_cast<u32>(sampleU), static_cast<u32>(sampleV));

        switch (tex.psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_Z32:
        case GS_PSM_CT24:
        case GS_PSM_Z24:
            return applyTexa(state.texa, tex.psm, out);
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            return applyTexa(state.texa, tex.psm, Rgba5551ToRgba8888(out));
        case GS_PSM_T8:
        case GS_PSM_T8H:
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            return LookupCLUT(state, static_cast<u8>(out), tex.cpsm, tex.csm, tex.csa, tex.psm);
        }

        return 0xFFFF00FFu;
    };

    if (!state.linearFilter)
    {
        return samplePoint(static_cast<int>(texUf), static_cast<int>(texVf));
    }

    const float sampleU = texUf - 0.5f;
    const float sampleV = texVf - 0.5f;
    const int u0 = static_cast<int>(std::floor(sampleU));
    const int v0 = static_cast<int>(std::floor(sampleV));
    const int u1 = u0 + 1;
    const int v1 = v0 + 1;
    const float fx = sampleU - static_cast<float>(u0);
    const float fy = sampleV - static_cast<float>(v0);

    const uint32_t c00 = samplePoint(u0, v0);
    const uint32_t c10 = samplePoint(u1, v0);
    const uint32_t c01 = samplePoint(u0, v1);
    const uint32_t c11 = samplePoint(u1, v1);

    const uint8_t r = lerpChannel(static_cast<uint8_t>(c00 & 0xFFu),
                                  static_cast<uint8_t>(c10 & 0xFFu),
                                  static_cast<uint8_t>(c01 & 0xFFu),
                                  static_cast<uint8_t>(c11 & 0xFFu),
                                  fx, fy);
    const uint8_t g = lerpChannel(static_cast<uint8_t>((c00 >> 8) & 0xFFu),
                                  static_cast<uint8_t>((c10 >> 8) & 0xFFu),
                                  static_cast<uint8_t>((c01 >> 8) & 0xFFu),
                                  static_cast<uint8_t>((c11 >> 8) & 0xFFu),
                                  fx, fy);
    const uint8_t b = lerpChannel(static_cast<uint8_t>((c00 >> 16) & 0xFFu),
                                  static_cast<uint8_t>((c10 >> 16) & 0xFFu),
                                  static_cast<uint8_t>((c01 >> 16) & 0xFFu),
                                  static_cast<uint8_t>((c11 >> 16) & 0xFFu),
                                  fx, fy);
    const uint8_t a = lerpChannel(static_cast<uint8_t>((c00 >> 24) & 0xFFu),
                                  static_cast<uint8_t>((c10 >> 24) & 0xFFu),
                                  static_cast<uint8_t>((c01 >> 24) & 0xFFu),
                                  static_cast<uint8_t>((c11 >> 24) & 0xFFu),
                                  fx, fy);

    return static_cast<uint32_t>(r) |
           (static_cast<uint32_t>(g) << 8) |
           (static_cast<uint32_t>(b) << 16) |
           (static_cast<uint32_t>(a) << 24);
}

const uint32_t *GSCpuBackend::CachedTexturePage(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y,
                                                 uint32_t &pageW, uint32_t &pageH)
{
    if (!linearPageExtent(psm, pageW, pageH) || pageW == 0u || pageH == 0u)
        return nullptr;
    GSMem::LinearTextureCache &cache = lane().linear;
    if (!cache.Active())
        return nullptr;

    const uint64_t key = linearPageKey(psm, base, bw, x, y, pageW, pageH);
    if (const uint32_t *recent = cache.Recent(key))
        return recent;
    const uint32_t pageX = x / pageW;
    const uint32_t pageY = y / pageH;
    const uint32_t pixelCount = pageW * pageH;
    uint16_t physA = 0u;
    uint16_t physB = 0u;
    if (!physicalPages(psm, base, bw, x, y, physA, physB))
        return nullptr;
    return cache.Lookup(key, physA, physB, pixelCount, [&](uint32_t index)
    {
        const uint32_t lx = index % pageW;
        const uint32_t ly = index / pageW;
        uint32_t raw = ReadVramUnlocked(psm, base, bw, pageX * pageW + lx, pageY * pageH + ly);
        if (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S || psm == GS_PSM_Z16 || psm == GS_PSM_Z16S)
            raw = Rgba5551ToRgba8888(static_cast<uint16_t>(raw));
        else if (psm == GS_PSM_CT24 || psm == GS_PSM_Z24)
            raw &= 0x00FFFFFFu;
        return raw;
    });
}

bool GSCpuBackend::DrawSpriteFast(const GSPrimitiveBatch &batch, int drawX0, int drawY0, int drawX1, int drawY1,
                                  int originX, int originY, int spanX, int spanY, uint32_t z)
{
    const GSDrawState &state = batch.state;
    if (!simpleSpriteWrite(state) || drawX0 < 0 || drawY0 < 0 || (state.prim.tme && !state.prim.fst))
        return false;

    const auto &ctx = state.context;
    const bool writeZ = !ctx.zbuf.zmask;
    const u32 fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
    const u32 fbw = std::max<u32>(ctx.frame.fbw, 1u);
    const u32 fpsm = ctx.frame.psm;
    const u32 zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
    const u32 zpsm = ctx.zbuf.psm;
    const bool forceAlpha = (ctx.fba & 1ull) != 0ull && fpsm != GS_PSM_CT24;
    uint8_t r = batch.vertices[1].r;
    uint8_t g = batch.vertices[1].g;
    uint8_t b = batch.vertices[1].b;
    uint8_t a = batch.vertices[1].a;

    const auto writeColor = [&](int x, int y, uint32_t pixel)
    {
        if (forceAlpha)
            pixel |= 0x80000000u;
        WriteVramDrawUnlocked(fpsm, fbp, fbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y), pixel);
        if (writeZ)
            WriteVramDrawUnlocked(zpsm, zbp, fbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y), z);
    };

    if (!state.prim.tme)
    {
        const uint32_t pixel = pack32(r, g, b, a);
        for (int y = drawY0; y <= drawY1; ++y)
            for (int x = drawX0; x <= drawX1; ++x)
                writeColor(x, y, pixel);
        return true;
    }

    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &tex = ctx.tex0;
    const int texW = std::max<int>(state.textureWidth, 1);
    const int texH = std::max<int>(state.textureHeight, 1);
    float u0f = 0.0f;
    float v0f = 0.0f;
    float u1f = 0.0f;
    float v1f = 0.0f;
    if (state.prim.fst)
    {
        u0f = static_cast<float>(v0.u >> 4);
        v0f = static_cast<float>(v0.v >> 4);
        u1f = static_cast<float>(v1.u >> 4);
        v1f = static_cast<float>(v1.v >> 4);
    }
    const TexelBounds bounds{std::min(u0f, u1f), std::max(u0f, u1f), std::min(v0f, v1f), std::max(v0f, v1f)};
    const bool selfSampling = textureMayOverlapTargets(state, drawY0, drawY1, bounds);
    if (selfSampling)
        lane().linear.Suspend();

    const uint64_t clamp = ctx.clamp;
    const uint8_t wrapU = static_cast<uint8_t>(clamp & 0x3u);
    const uint8_t wrapV = static_cast<uint8_t>((clamp >> 2) & 0x3u);
    const uint16_t minU = static_cast<uint16_t>((clamp >> 4) & 0x3FFu);
    const uint16_t maxU = static_cast<uint16_t>((clamp >> 14) & 0x3FFu);
    const uint16_t minV = static_cast<uint16_t>((clamp >> 24) & 0x3FFu);
    const uint16_t maxV = static_cast<uint16_t>((clamp >> 34) & 0x3FFu);
    const float spriteW = static_cast<float>(std::max(spanX, 1));
    const float spriteH = static_cast<float>(std::max(spanY, 1));
    const bool span4 = state.prim.fst && !state.linearFilter && tex.psm == GS_PSM_CT32 &&
                       (tex.tfx == 0u || tex.tfx == 1u) && !selfSampling;
    const bool textureHasAlpha = tex.tcc != 0u;

    const auto mapPoint = [&](int x, int y, int &outU, int &outV)
    {
        const float tx = (static_cast<float>(x - originX) + 0.5f) / spriteW;
        const float ty = (static_cast<float>(y - originY) + 0.5f) / spriteH;
        const float texUf = u0f + (u1f - u0f) * tx;
        const float texVf = v0f + (v1f - v0f) * ty;
        const int fixedU = clampInt(static_cast<int>(texUf * 16.0f + 0.5f), 0, 0xFFFF);
        const int fixedV = clampInt(static_cast<int>(texVf * 16.0f + 0.5f), 0, 0xFFFF);
        outU = wrapTextureCoordinate(fixedU / 16, texW, wrapU, minU, maxU);
        outV = wrapTextureCoordinate(fixedV / 16, texH, wrapV, minV, maxV);
        return outU >= 0 && outV >= 0;
    };

    const auto shadeTexel = [&](uint32_t texel) -> uint32_t
    {
        const TextureCombineResult color = combineTexture(tex, r, g, b, a,
                                                          static_cast<uint8_t>(texel & 0xFFu),
                                                          static_cast<uint8_t>((texel >> 8) & 0xFFu),
                                                          static_cast<uint8_t>((texel >> 16) & 0xFFu),
                                                          static_cast<uint8_t>((texel >> 24) & 0xFFu));
        return pack32(color.r, color.g, color.b, color.a);
    };

    for (int y = drawY0; y <= drawY1; ++y)
    {
        for (int x = drawX0; x <= drawX1;)
        {
            int u0 = 0;
            int v0s = 0;
            if (span4 && x + 3 <= drawX1 && mapPoint(x, y, u0, v0s))
            {
                int u1 = 0, u2 = 0, u3 = 0, v1s = 0, v2s = 0, v3s = 0;
                if (mapPoint(x + 1, y, u1, v1s) && mapPoint(x + 2, y, u2, v2s) && mapPoint(x + 3, y, u3, v3s) &&
                    v1s == v0s && v2s == v0s && v3s == v0s &&
                    u1 == u0 + 1 && u2 == u0 + 2 && u3 == u0 + 3)
                {
                    uint32_t pageW = 0u;
                    uint32_t pageH = 0u;
                    const uint32_t *page = CachedTexturePage(tex.psm, tex.tbp0, tex.tbw,
                                                             static_cast<uint32_t>(u0), static_cast<uint32_t>(v0s),
                                                             pageW, pageH);
                    const uint32_t lx = page != nullptr ? static_cast<uint32_t>(u0) % pageW : 0u;
                    if (page != nullptr && lx + 3u < pageW)
                    {
                        const uint32_t ly = static_cast<uint32_t>(v0s) % pageH;
                        const uint32_t *src = page + ly * pageW + lx;
                        alignas(16) uint32_t shaded[4];
                        if (tex.tfx == 1u && textureHasAlpha)
                        {
                            std::memcpy(shaded, src, sizeof(shaded));
                        }
                        else
                        {
                            const __m128i texels = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src));
                            __m128i pixels = texels;
                            if (tex.tfx == 0u)
                            {
                                const __m128i zero = _mm_setzero_si128();
                                const __m128i scale = _mm_setr_epi16(r, g, b, a, r, g, b, a);
                                const __m128i cap = _mm_set1_epi16(255);
                                const auto modulate = [&](__m128i half)
                                {
                                    return _mm_min_epi16(_mm_srli_epi16(_mm_mullo_epi16(half, scale), 7), cap);
                                };
                                pixels = _mm_packus_epi16(modulate(_mm_unpacklo_epi8(texels, zero)),
                                                          modulate(_mm_unpackhi_epi8(texels, zero)));
                            }
                            if (!textureHasAlpha || tex.tfx == 0u)
                            {
                                if (!textureHasAlpha)
                                {
                                    pixels = _mm_or_si128(_mm_and_si128(pixels, _mm_set1_epi32(0x00FFFFFF)),
                                                          _mm_set1_epi32(static_cast<int>(a) << 24));
                                }
                            }
                            _mm_store_si128(reinterpret_cast<__m128i *>(shaded), pixels);
                        }
                        for (int i = 0; i < 4; ++i)
                            writeColor(x + i, y, shaded[i]);
                        x += 4;
                        continue;
                    }
                }
            }

            const float tx = (static_cast<float>(x - originX) + 0.5f) / spriteW;
            const float ty = (static_cast<float>(y - originY) + 0.5f) / spriteH;
            const float texUf = u0f + (u1f - u0f) * tx;
            const float texVf = v0f + (v1f - v0f) * ty;
            const int fixedU = clampInt(static_cast<int>(texUf * 16.0f + 0.5f), 0, 0xFFFF);
            const int fixedV = clampInt(static_cast<int>(texVf * 16.0f + 0.5f), 0, 0xFFFF);
            const uint32_t texel = SampleTexture(state, 0.0f, 0.0f, 1.0f,
                                                 static_cast<uint16_t>(fixedU), static_cast<uint16_t>(fixedV));
            writeColor(x, y, shadeTexel(texel));
            ++x;
        }
    }

    if (selfSampling)
        lane().linear.Resume();
    return true;
}

void GSCpuBackend::DrawSprite(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    int x0 = static_cast<int>(v0.x) - ofx;
    int y0 = static_cast<int>(v0.y) - ofy;
    int x1 = static_cast<int>(v1.x) - ofx;
    int y1 = static_cast<int>(v1.y) - ofy;
    u32 z1 = static_cast<u32>(v1.z);

    if (x0 > x1)
        std::swap(x0, x1);
    if (y0 > y1)
        std::swap(y0, y1);

    const int unclippedX0 = x0;
    const int unclippedY0 = y0;
    const int spanX = std::max(1, x1 - x0);
    const int spanY = std::max(1, y1 - y0);
    const int unclippedX1 = unclippedX0 + spanX - 1;
    const int unclippedY1 = unclippedY0 + spanY - 1;

    // If the sprite rectangle is fully outside scissor, nothing should render.
    if (unclippedX1 < ctx.scissor.x0 || unclippedX0 > ctx.scissor.x1 ||
        unclippedY1 < ctx.scissor.y0 || unclippedY0 > ctx.scissor.y1)
        return;

    const int drawX0 = clampInt(unclippedX0, ctx.scissor.x0, ctx.scissor.x1);
    const int drawY0 = clampInt(unclippedY0, ctx.scissor.y0, ctx.scissor.y1);
    const int drawX1 = clampInt(unclippedX1, ctx.scissor.x0, ctx.scissor.x1);
    const int drawY1 = clampInt(unclippedY1, ctx.scissor.y0, ctx.scissor.y1);

    const uint64_t alphaReg = ctx.alpha;
    const uint8_t alphaMode = static_cast<uint8_t>(alphaReg & 0xFFu);
    const uint8_t alphaFix = static_cast<uint8_t>((alphaReg >> 32) & 0xFFu);

    uint8_t r = v1.r, g = v1.g, b = v1.b, a = v1.a;
    const int64_t area = static_cast<int64_t>(drawX1 - drawX0 + 1) * (drawY1 - drawY0 + 1);

    if (DrawSpriteFast(batch, drawX0, drawY0, drawX1, drawY1, unclippedX0, unclippedY0, spanX, spanY, z1))
        return;

    if (state.prim.tme)
    {
        const auto &tex = ctx.tex0;
        const int texW = state.textureWidth;
        const int texH = state.textureHeight;

        float u0f, v0f, u1f, v1f;
        if (state.prim.fst)
        {
            u0f = static_cast<float>(v0.u >> 4);
            v0f = static_cast<float>(v0.v >> 4);
            u1f = static_cast<float>(v1.u >> 4);
            v1f = static_cast<float>(v1.v >> 4);
        }
        else
        {
            const float q0 = fabsQ(v0.q);
            const float q1 = fabsQ(v1.q);
            u0f = (v0.s / q0) * static_cast<float>(texW);
            v0f = (v0.t / q0) * static_cast<float>(texH);
            u1f = (v1.s / q1) * static_cast<float>(texW);
            v1f = (v1.t / q1) * static_cast<float>(texH);
        }

        const TexelBounds bounds{std::min(u0f, u1f), std::max(u0f, u1f), std::min(v0f, v1f), std::max(v0f, v1f)};
        const bool selfSampling = textureMayOverlapTargets(state, drawY0, drawY1, bounds);
        if (selfSampling)
            lane().linear.Suspend();
        float spriteW = static_cast<float>(spanX);
        float spriteH = static_cast<float>(spanY);
        if (spriteW < 1.0f)
            spriteW = 1.0f;
        if (spriteH < 1.0f)
            spriteH = 1.0f;

        forEachRowBand(drawY0, drawY1, area, canSplitRows(state, selfSampling, drawY0, drawY1), [&](int bandY0, int bandY1)
        {
        for (int y = bandY0; y <= bandY1; ++y)
        {
            float ty = (static_cast<float>(y - unclippedY0) + 0.5f) / spriteH;
            float texVf = v0f + (v1f - v0f) * ty;

            for (int x = drawX0; x <= drawX1; ++x)
            {
                float tx = (static_cast<float>(x - unclippedX0) + 0.5f) / spriteW;
                float texUf = u0f + (u1f - u0f) * tx;
                uint32_t texel = 0xFFFF00FFu;
                if (state.prim.fst)
                {
                    const int fixedU = static_cast<int>((texUf * 16.0f) + 0.5f);
                    const int fixedV = static_cast<int>((texVf * 16.0f) + 0.5f);
                    const uint16_t sampleU = static_cast<uint16_t>(clampInt(fixedU, 0, 0xFFFF));
                    const uint16_t sampleV = static_cast<uint16_t>(clampInt(fixedV, 0, 0xFFFF));
                    texel = SampleTexture(state, 0.0f, 0.0f, 1.0f, sampleU, sampleV);
                }
                else
                {
                    texel = SampleTexture(state, texUf / static_cast<float>(texW), texVf / static_cast<float>(texH), 1.0f, 0u, 0u);
                }

                uint8_t tr = static_cast<uint8_t>(texel & 0xFF);
                uint8_t tg = static_cast<uint8_t>((texel >> 8) & 0xFF);
                uint8_t tb = static_cast<uint8_t>((texel >> 16) & 0xFF);
                uint8_t ta = static_cast<uint8_t>((texel >> 24) & 0xFF);

                const TextureCombineResult color = combineTexture(tex, r, g, b, a, tr, tg, tb, ta);
                WritePixel(state, x, y, z1, color.r, color.g, color.b, color.a, v1.fog);
            }
        }
        });
        if (selfSampling)
            lane().linear.Resume();
    }
    else
    {
        forEachRowBand(drawY0, drawY1, area, canSplitRows(state, false, drawY0, drawY1), [&](int bandY0, int bandY1)
        {
            for (int y = bandY0; y <= bandY1; ++y)
                for (int x = drawX0; x <= drawX1; ++x)
                    WritePixel(state, x, y, z1, r, g, b, a, v1.fog);
        });
    }
}

bool GSCpuBackend::SetupTriangle(const GSPrimitiveBatch &batch, TriangleSetup &setup)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const GSVertex &v2 = batch.vertices[2];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    float fx0 = v0.x - static_cast<float>(ofx);
    float fy0 = v0.y - static_cast<float>(ofy);
    float fx1 = v1.x - static_cast<float>(ofx);
    float fy1 = v1.y - static_cast<float>(ofy);
    float fx2 = v2.x - static_cast<float>(ofx);
    float fy2 = v2.y - static_cast<float>(ofy);

    int minX = static_cast<int>(std::floor(std::min({fx0, fx1, fx2})));
    int maxX = static_cast<int>(std::ceil(std::max({fx0, fx1, fx2})));
    int minY = static_cast<int>(std::floor(std::min({fy0, fy1, fy2})));
    int maxY = static_cast<int>(std::ceil(std::max({fy0, fy1, fy2})));

    minX = clampInt(minX, ctx.scissor.x0, ctx.scissor.x1);
    maxX = clampInt(maxX, ctx.scissor.x0, ctx.scissor.x1);
    minY = clampInt(minY, ctx.scissor.y0, ctx.scissor.y1);
    maxY = clampInt(maxY, ctx.scissor.y0, ctx.scissor.y1);

    float denom = (fy1 - fy2) * (fx0 - fx2) + (fx2 - fx1) * (fy0 - fy2);
    if (std::fabs(denom) < 0.001f)
        return false;

    setup.fx[0] = fx0;
    setup.fx[1] = fx1;
    setup.fx[2] = fx2;
    setup.fy[0] = fy0;
    setup.fy[1] = fy1;
    setup.fy[2] = fy2;
    setup.minX = minX;
    setup.maxX = maxX;
    setup.minY = minY;
    setup.maxY = maxY;
    setup.winding = (denom < 0.0f) ? -1.0f : 1.0f;
    setup.invAbsDenom = 1.0f / std::fabs(denom);
    setup.hasTexture = state.prim.tme != 0u;
    setup.textureStart = 0u;
    setup.textureEnd = 0u;

    const VramSpan target = bufferSpan(framePageBaseToBlock(ctx.frame.fbp), ctx.frame.fbw, ctx.frame.psm,
                                       static_cast<uint32_t>(std::max(minY, 0)), static_cast<uint32_t>(std::max(maxY, 0)),
                                       static_cast<uint32_t>(std::max(maxX, 0)) + 1u);
    setup.targetStart = target.start;
    setup.targetEnd = target.end;
    if (depthBufferUsed(ctx))
    {
        const VramSpan depth = bufferSpan(framePageBaseToBlock(ctx.zbuf.zbp), ctx.frame.fbw, ctx.zbuf.psm,
                                          static_cast<uint32_t>(std::max(minY, 0)), static_cast<uint32_t>(std::max(maxY, 0)),
                                          static_cast<uint32_t>(std::max(maxX, 0)) + 1u);
        setup.depthStart = depth.start;
        setup.depthEnd = depth.end;
    }
    else
    {
        setup.depthStart = 0u;
        setup.depthEnd = 0u;
    }

    bool selfSampling = false;
    if (state.prim.tme)
    {
        TexelBounds bounds{0.0f, -1.0f, 0.0f, -1.0f};
        const GSVertex *verts[3] = {&v0, &v1, &v2};
        bool valid = true;
        for (int i = 0; i < 3; ++i)
        {
            float u, v;
            if (state.prim.fst)
            {
                u = static_cast<float>(verts[i]->u) / 16.0f;
                v = static_cast<float>(verts[i]->v) / 16.0f;
            }
            else
            {
                if (!(verts[i]->q > 0.0f))
                {
                    valid = false;
                    break;
                }
                u = verts[i]->s / verts[i]->q * static_cast<float>(state.textureWidth);
                v = verts[i]->t / verts[i]->q * static_cast<float>(state.textureHeight);
            }
            bounds.u0 = i == 0 ? u : std::min(bounds.u0, u);
            bounds.u1 = i == 0 ? u : std::max(bounds.u1, u);
            bounds.v0 = i == 0 ? v : std::min(bounds.v0, v);
            bounds.v1 = i == 0 ? v : std::max(bounds.v1, v);
        }
        if (!valid)
            bounds = {-1.0f, 1.0e9f, -1.0f, 1.0e9f};
        selfSampling = textureMayOverlapTargets(state, minY, maxY, bounds);
        const VramSpan texture = textureSpan(state, bounds);
        setup.textureStart = texture.start;
        setup.textureEnd = texture.end;
    }
    setup.selfSampling = selfSampling;
    setup.splittable = canSplitRows(state, selfSampling, minY, maxY);
    return true;
}

void GSCpuBackend::DrawTriangle(const GSPrimitiveBatch &batch)
{
    TriangleSetup setup;
    if (!SetupTriangle(batch, setup))
        return;
    const int64_t area = static_cast<int64_t>(setup.maxX - setup.minX + 1) * (setup.maxY - setup.minY + 1);
    if (setup.selfSampling)
        lane().linear.Suspend();
    forEachRowBand(setup.minY, setup.maxY, area, setup.splittable, [&](int bandY0, int bandY1)
    {
        RasterTriangleRows(batch, setup, bandY0, bandY1);
    });
    if (setup.selfSampling)
        lane().linear.Resume();
}

bool GSCpuBackend::TryDeferTriangle(const GSPrimitiveBatch &batch)
{
    constexpr size_t kMaxDeferred = 8192u;
    const uint8_t type = batch.state.prim.type;
    if (!m_deferTriangles || m_lanes.size() < 2u ||
        (type != GS_PRIM_TRIANGLE && type != GS_PRIM_TRISTRIP && type != GS_PRIM_TRIFAN))
        return false;

    TriangleSetup setup;
    if (!SetupTriangle(batch, setup))
        return true;
    if (setup.selfSampling || !setup.splittable)
        return false;

    const auto &ctx = batch.state.context;
    const VramSpan target{setup.targetStart, setup.targetEnd};
    const VramSpan depth{setup.depthStart, setup.depthEnd};
    const bool hasDepth = setup.depthEnd != 0u;
    if (!m_deferred.empty())
    {
        const auto &head = m_deferred.front().batch.state.context;
        bool conflict = m_deferred.size() >= kMaxDeferred ||
                        head.frame.fbp != ctx.frame.fbp || head.frame.fbw != ctx.frame.fbw ||
                        head.frame.psm != ctx.frame.psm || head.zbuf.zbp != ctx.zbuf.zbp ||
                        head.zbuf.psm != ctx.zbuf.psm;
        if (!conflict && setup.hasTexture)
        {
            // Rows of the queue run out of order, so nothing queued may write
            // what this triangle samples...
            const VramSpan texture{setup.textureStart, setup.textureEnd};
            const VramSpan queuedTarget{std::min(m_deferredTargetStart, target.start), std::max(m_deferredTargetEnd, target.end)};
            conflict = spansOverlap(texture, queuedTarget);
            if (!conflict && (hasDepth || m_deferredDepthEnd != 0u))
            {
                const uint64_t depthStart = m_deferredDepthEnd == 0u ? depth.start
                                            : !hasDepth            ? m_deferredDepthStart
                                                                   : std::min(m_deferredDepthStart, depth.start);
                const uint64_t depthEnd = std::max(m_deferredDepthEnd, depth.end);
                conflict = spansOverlap(texture, VramSpan{depthStart, depthEnd});
            }
        }
        // ...and this triangle may not write what anything queued samples.
        for (size_t i = 0; !conflict && i < m_deferredTextures.size(); ++i)
        {
            const VramSpan texture{m_deferredTextures[i].first, m_deferredTextures[i].second};
            conflict = spansOverlap(texture, target) || (hasDepth && spansOverlap(texture, depth));
        }
        if (conflict)
            FlushDeferredUnlocked();
    }

    if (m_deferred.empty())
    {
        m_deferredTargetStart = target.start;
        m_deferredTargetEnd = target.end;
        m_deferredDepthStart = depth.start;
        m_deferredDepthEnd = depth.end;
        m_deferredMinY = setup.minY;
        m_deferredMaxY = setup.maxY;
        m_deferredArea = 0;
    }
    else
    {
        m_deferredTargetStart = std::min(m_deferredTargetStart, target.start);
        m_deferredTargetEnd = std::max(m_deferredTargetEnd, target.end);
        if (hasDepth)
        {
            m_deferredDepthStart = m_deferredDepthEnd == 0u ? depth.start : std::min(m_deferredDepthStart, depth.start);
            m_deferredDepthEnd = std::max(m_deferredDepthEnd, depth.end);
        }
        m_deferredMinY = std::min(m_deferredMinY, setup.minY);
        m_deferredMaxY = std::max(m_deferredMaxY, setup.maxY);
    }
    m_deferredArea += static_cast<int64_t>(setup.maxX - setup.minX + 1) * (setup.maxY - setup.minY + 1);
    if (setup.hasTexture)
    {
        bool known = false;
        for (const auto &texture : m_deferredTextures)
            known = known || (texture.first <= setup.textureStart && setup.textureEnd <= texture.second);
        if (!known)
            m_deferredTextures.emplace_back(setup.textureStart, setup.textureEnd);
    }

    InvalidateDrawTargets(batch.state);
    m_deferred.push_back({batch, setup});
    return true;
}

void GSCpuBackend::FlushDeferredUnlocked()
{
    if (m_deferred.empty())
        return;
    forEachLane([](RasterLane &entry) { entry.linear.BeginDraw(); });
    forEachRowBand(m_deferredMinY, m_deferredMaxY, m_deferredArea, true, [&](int bandY0, int bandY1)
    {
        for (const DeferredTriangle &triangle : m_deferred)
        {
            if (triangle.setup.maxY < bandY0 || triangle.setup.minY > bandY1)
                continue;
            RasterTriangleRows(triangle.batch, triangle.setup, bandY0, bandY1);
        }
    });
    m_deferred.clear();
    m_deferredTextures.clear();
}

void GSCpuBackend::RasterTriangleRows(const GSPrimitiveBatch &batch, const TriangleSetup &setup, int rowY0, int rowY1)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const GSVertex &v2 = batch.vertices[2];
    const auto &ctx = state.context;
    const float fx0 = setup.fx[0], fx1 = setup.fx[1], fx2 = setup.fx[2];
    const float fy0 = setup.fy[0], fy1 = setup.fy[1], fy2 = setup.fy[2];
    const int minX = setup.minX;
    const int maxX = setup.maxX;
    const float winding = setup.winding;
    const float invAbsDenom = setup.invAbsDenom;
    constexpr float kEdgeEpsilon = 1.0e-4f;

    const bool directWrite = directTriangleWrite(state) && minX >= 0 && setup.minY >= 0;
    const u32 directFbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
    const u32 directFbw = std::max<u32>(ctx.frame.fbw, 1u);
    const u32 directFpsm = ctx.frame.psm;
    const u32 directZbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
    const u32 directZpsm = ctx.zbuf.psm;
    const uint32_t directZtest = (ctx.test >> 17) & 0x3u;
    const bool directWriteZ = !ctx.zbuf.zmask;
    const bool directFba = (ctx.fba & 0x1ull) != 0ull && ctx.frame.psm != GS_PSM_CT24;

    // Each barycentric weight is linear in px along a row, so the covered
    // span can be solved per row. Two pixels of slack absorb float error;
    // the per-pixel test below still decides coverage.
    const double k = static_cast<double>(winding) * static_cast<double>(invAbsDenom);
    const double a0 = static_cast<double>(fy1 - fy2) * k;
    const double a1 = static_cast<double>(fy2 - fy0) * k;
    const double a2 = -a0 - a1;

    const int y0 = std::max(rowY0, setup.minY);
    const int y1 = std::min(rowY1, setup.maxY);
    for (int y = y0; y <= y1; ++y)
    {
        float py = static_cast<float>(y) + 0.5f;
        const double dpy = static_cast<double>(py) - static_cast<double>(fy2);
        const double c0 = (static_cast<double>(fy1 - fy2) * -static_cast<double>(fx2) + static_cast<double>(fx2 - fx1) * dpy) * k;
        const double c1 = (static_cast<double>(fy2 - fy0) * -static_cast<double>(fx2) + static_cast<double>(fx0 - fx2) * dpy) * k;
        const double c2 = 1.0 - c0 - c1;
        double lo = static_cast<double>(minX) - 1.0;
        double hi = static_cast<double>(maxX) + 1.0;
        bool empty = false;
        auto clip = [&](double a, double c)
        {
            if (std::fabs(a) < 1.0e-9)
            {
                empty = empty || c < -1.0e-3;
                return;
            }
            const double edge = (-static_cast<double>(kEdgeEpsilon) - c) / a;
            if (a > 0.0)
                lo = std::max(lo, edge);
            else
                hi = std::min(hi, edge);
        };
        clip(a0, c0);
        clip(a1, c1);
        clip(a2, c2);
        if (empty || lo > hi + 4.0)
            continue;
        const int spanX0 = std::max(minX, static_cast<int>(std::ceil(lo - 0.5)) - 2);
        const int spanX1 = std::min(maxX, static_cast<int>(std::floor(hi - 0.5)) + 2);
        for (int x = spanX0; x <= spanX1; ++x)
        {
            float px = static_cast<float>(x) + 0.5f;

            float w0 = (((fy1 - fy2) * (px - fx2) + (fx2 - fx1) * (py - fy2)) * winding) * invAbsDenom;
            float w1 = (((fy2 - fy0) * (px - fx2) + (fx0 - fx2) * (py - fy2)) * winding) * invAbsDenom;
            float w2 = 1.0f - w0 - w1;

            if (w0 < -kEdgeEpsilon || w1 < -kEdgeEpsilon || w2 < -kEdgeEpsilon)
                continue;

            double z = v0.z * w0 + v1.z * w1 + v2.z * w2;

            uint8_t r, g, b, a;
            if (state.prim.iip)
            {
                r = clampU8(static_cast<int>(v0.r * w0 + v1.r * w1 + v2.r * w2));
                g = clampU8(static_cast<int>(v0.g * w0 + v1.g * w1 + v2.g * w2));
                b = clampU8(static_cast<int>(v0.b * w0 + v1.b * w1 + v2.b * w2));
                a = clampU8(static_cast<int>(v0.a * w0 + v1.a * w1 + v2.a * w2));
            }
            else
            {
                r = v2.r;
                g = v2.g;
                b = v2.b;
                a = v2.a;
            }

            if (state.prim.tme)
            {
                float is, it, iq;
                uint16_t iu, iv;
                if (state.prim.fst)
                {
                    iu = static_cast<uint16_t>(v0.u * w0 + v1.u * w1 + v2.u * w2);
                    iv = static_cast<uint16_t>(v0.v * w0 + v1.v * w1 + v2.v * w2);
                    is = 0.0f;
                    it = 0.0f;
                    iq = 1.0f;
                }
                else
                {
                    // The GS DDA interpolates the homogeneous S, T and Q
                    // values. Texel coordinates are calculated from S/Q and
                    // T/Q only after interpolation.
                    is = v0.s * w0 + v1.s * w1 + v2.s * w2;
                    it = v0.t * w0 + v1.t * w1 + v2.t * w2;
                    iq = v0.q * w0 + v1.q * w1 + v2.q * w2;
                    iu = 0;
                    iv = 0;
                }

                uint32_t texel = SampleTexture(state, is, it, iq, iu, iv);

                uint8_t tr = static_cast<uint8_t>(texel & 0xFF);
                uint8_t tg = static_cast<uint8_t>((texel >> 8) & 0xFF);
                uint8_t tb = static_cast<uint8_t>((texel >> 16) & 0xFF);
                uint8_t ta = static_cast<uint8_t>((texel >> 24) & 0xFF);

                const auto &tex = ctx.tex0;
                const uint8_t shadeR = r;
                const uint8_t shadeG = g;
                const uint8_t shadeB = b;
                const uint8_t shadeA = a;
                const TextureCombineResult color = combineTexture(tex, shadeR, shadeG, shadeB, shadeA, tr, tg, tb, ta);

                r = color.r;
                g = color.g;
                b = color.b;
                a = color.a;
            }

            if (directWrite)
            {
                const uint32_t depth = static_cast<uint32_t>(z + 0.5);
                if (directZtest == 0u)
                    continue;
                if (directZtest >= 2u)
                {
                    const uint32_t storedZ = ReadVramUnlocked(directZpsm, directZbp, directFbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y));
                    if (directZtest == 2u ? depth < storedZ : depth <= storedZ)
                        continue;
                }
                if (directFba)
                    a = static_cast<uint8_t>(a | 0x80u);
                WriteVramDrawUnlocked(directFpsm, directFbp, directFbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y), pack32(r, g, b, a));
                if (directWriteZ)
                    WriteVramDrawUnlocked(directZpsm, directZbp, directFbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y), depth);
            }
            else
            {
                const uint8_t fog = clampU8(static_cast<int>(v0.fog * w0 + v1.fog * w1 + v2.fog * w2));
                WritePixel(state, x, y, static_cast<u32>(z + 0.5), r, g, b, a, fog);
            }
        }
    }
}

void GSCpuBackend::DrawLine(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    int x0 = static_cast<int>(v0.x) - ofx;
    int y0 = static_cast<int>(v0.y) - ofy;
    int x1 = static_cast<int>(v1.x) - ofx;
    int y1 = static_cast<int>(v1.y) - ofy;

    int dx = std::abs(x1 - x0);
    int dy = -std::abs(y1 - y0);
    int sx = (x0 < x1) ? 1 : -1;
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;

    int totalSteps = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
    if (totalSteps == 0)
        totalSteps = 1;
    int step = 0;

    for (;;)
    {
        float t = static_cast<float>(step) / static_cast<float>(totalSteps);
        uint8_t r, g, b, a;
        if (state.prim.iip)
        {
            r = clampU8(static_cast<int>(v0.r + (v1.r - v0.r) * t));
            g = clampU8(static_cast<int>(v0.g + (v1.g - v0.g) * t));
            b = clampU8(static_cast<int>(v0.b + (v1.b - v0.b) * t));
            a = clampU8(static_cast<int>(v0.a + (v1.a - v0.a) * t));
        }
        else
        {
            r = v1.r;
            g = v1.g;
            b = v1.b;
            a = v1.a;
        }

        double z = (v0.z + (v1.z - v0.z) * t);
        const uint8_t fog = clampU8(static_cast<int>(v0.fog + (v1.fog - v0.fog) * t));
        WritePixel(state, x0, y0, static_cast<u32>(z), r, g, b, a, fog);

        if (x0 == x1 && y0 == y1)
            break;

        int e2 = 2 * err;
        if (e2 >= dy)
        {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx)
        {
            err += dx;
            y0 += sy;
        }
        ++step;
    }
}

void GSCpuBackend::BeginTransfer(const GSTransferCommand &command)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    FlushDeferredUnlocked();
    forEachLane([](RasterLane &entry) { entry.linear.DropAll(); });
    if (command.direction != 0u)
        SyncGpu();
    const uint32_t pixels = static_cast<uint32_t>(command.trxreg.rrw) * static_cast<uint32_t>(command.trxreg.rrh);
    const uint32_t bpp = std::max(4u, GSInternal::bitsPerPixel(command.bitbltbuf.dpsm));
    const uint32_t span = static_cast<uint32_t>(std::min<uint64_t>((static_cast<uint64_t>(pixels) * bpp) / 8u / 256u + 64u, 8192u));
    if (command.direction != 1u)
        NoteGpuWrite(command.bitbltbuf.dbp & ~31u, (command.bitbltbuf.dbp & ~31u) + span);
    m_transfer = command;
    m_transferState.x = command.trxpos.dsax;
    m_transferState.y = command.trxpos.dsay;
    m_transferState.totalPixels = static_cast<uint32_t>(command.trxreg.rrw) * static_cast<uint32_t>(command.trxreg.rrh);
    m_transferState.copiedPixels = 0u;
    m_transferState.direction = command.direction;
    m_transferState.localToHostPendingBytes = 0u;

    if (command.direction == 2u)
        PerformLocalToLocalTransfer();
    else if (command.direction == 1u)
        PerformLocalToHostTransfer();
}

void GSCpuBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    FlushDeferredUnlocked();
    if (!data || sizeBytes == 0u || !m_vram || m_transferState.direction != 0u)
        return;
    if (m_transfer.trxreg.rrw == 0u || m_transfer.trxreg.rrh == 0u || m_transferState.totalPixels == 0u)
        return;

    const uint32_t dbp = m_transfer.bitbltbuf.dbp;
    const uint32_t uploadBlocks = std::max(32u, (sizeBytes + 255u) / 256u + 32u);
    NoteGpuWrite(dbp & ~31u, (dbp & ~31u) + uploadBlocks);
    const uint32_t dbw = std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u);
    const uint8_t dpsm = m_transfer.bitbltbuf.dpsm;
    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t dsax = m_transfer.trxpos.dsax;
    uint32_t offset = 0u;

    // One notice per page is enough for the texture caches: every pixel of a
    // page reports the same physical pages.
    const auto writePixel = m_writeVramFuncs[dpsm & 0x3Fu];
    uint32_t pageW = 0u;
    uint32_t pageH = 0u;
    const bool hasPages = swizzlePageExtent(dpsm, pageW, pageH);
    const int shiftX = hasPages ? std::countr_zero(pageW) : 0;
    const int shiftY = hasPages ? std::countr_zero(pageH) : 0;
    uint64_t notedPage = ~0ull;
    const auto notePage = [&](uint32_t x, uint32_t y)
    {
        const uint64_t page = hasPages ? (static_cast<uint64_t>(y >> shiftY) << 32) | (x >> shiftX) : 0u;
        if (page == notedPage)
            return;
        notedPage = page;
        uint16_t physA = 0u;
        uint16_t physB = 0u;
        const bool paged = physicalPages(dpsm, dbp, dbw, x, y, physA, physB);
        forEachLane([&](RasterLane &entry)
        {
            if (paged)
                entry.linear.NoteWrite(physA, physB);
            else
                entry.linear.DropAll();
        });
    };
    const auto put = [&](uint32_t x, uint32_t y, uint32_t value)
    {
        writePixel(m_vram, dbp, dbw, x, y, value);
        notePage(x, y);
    };

    const uint32_t rowEnd = dsax + rrw;
    // One pixel on; the position is a row / column pair, so no division.
    const auto nextPixel = [&]()
    {
        if (++m_transferState.copiedPixels >= m_transferState.totalPixels)
        {
            m_transferState.copiedPixels = m_transferState.totalPixels;
            m_transferState.direction = 3u;
            m_transferState.totalPixels = 0u;
            return;
        }
        if (++m_transferState.x >= rowEnd)
        {
            m_transferState.x = dsax;
            ++m_transferState.y;
        }
    };

    const uint32_t sourceBits = transferBitsPerPixel(dpsm);
    while (offset < sizeBytes && m_transferState.direction == 0u)
    {
        // As many pixels at once as this row, this page and the data have.
        if (hasPages && sourceBits != 0u && m_transferState.x < rowEnd)
        {
            const uint32_t x = m_transferState.x;
            const uint32_t y = m_transferState.y;
            uint32_t count = std::min({rowEnd - x, pageW - (x & (pageW - 1u)),
                                       m_transferState.totalPixels - m_transferState.copiedPixels,
                                       static_cast<uint32_t>((static_cast<uint64_t>(sizeBytes - offset) * 8u) / sourceBits)});
            if (sourceBits == 4u)
                count &= ~1u; // whole source bytes
            if (count != 0u && GSMem::WriteRow(m_vram, dpsm, dbp, dbw, x, y, data + offset, count))
            {
                notePage(x, y);
                offset += count * sourceBits / 8u;
                m_transferState.copiedPixels += count - 1u;
                m_transferState.x += count - 1u;
                nextPixel();
                continue;
            }
        }
        switch (dpsm)
        {
        case GS_PSM_CT32:
        case GS_PSM_Z32:
        {
            if (sizeBytes - offset < 4u)
                return;
            uint32_t value = 0u;
            std::memcpy(&value, data + offset, sizeof(value));
            put(m_transferState.x, m_transferState.y, value);
            offset += 4u;
            nextPixel();
            break;
        }
        case GS_PSM_CT24:
        case GS_PSM_Z24:
        {
            if (sizeBytes - offset < 3u)
                return;
            const uint32_t value = static_cast<uint32_t>(data[offset]) |
                                   (static_cast<uint32_t>(data[offset + 1u]) << 8u) |
                                   (static_cast<uint32_t>(data[offset + 2u]) << 16u);
            put(m_transferState.x, m_transferState.y, value);
            offset += 3u;
            nextPixel();
            break;
        }
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
        {
            if (sizeBytes - offset < 2u)
                return;
            uint16_t value = 0u;
            std::memcpy(&value, data + offset, sizeof(value));
            put(m_transferState.x, m_transferState.y, value);
            offset += 2u;
            nextPixel();
            break;
        }
        case GS_PSM_T8:
        case GS_PSM_T8H:
            put(m_transferState.x, m_transferState.y, data[offset++]);
            nextPixel();
            break;
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
        {
            const uint8_t packed = data[offset++];
            put(m_transferState.x, m_transferState.y, packed & 0x0Fu);
            nextPixel();
            if (m_transferState.direction == 0u)
            {
                put(m_transferState.x, m_transferState.y, (packed >> 4u) & 0x0Fu);
                nextPixel();
            }
            break;
        }
        default:
            return;
        }
    }
}

void GSCpuBackend::PerformLocalToLocalTransfer()
{
    if (!m_vram)
        return;

    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t total = rrw * rrh;
    if (total == 0u)
    {
        m_transferState.direction = 3u;
        return;
    }

    for (uint32_t pixel = 0; pixel < total; ++pixel)
    {
        uint32_t x = pixel % rrw;
        uint32_t y = pixel / rrw;
        if ((m_transfer.trxpos.dir & 0x2u) != 0u)
            x = rrw - x - 1u;
        if ((m_transfer.trxpos.dir & 0x1u) != 0u)
            y = rrh - y - 1u;

        const uint32_t value = ReadVramUnlocked(m_transfer.bitbltbuf.spsm,
                                                m_transfer.bitbltbuf.sbp,
                                                std::max<uint32_t>(m_transfer.bitbltbuf.sbw, 1u),
                                                x + m_transfer.trxpos.ssax,
                                                y + m_transfer.trxpos.ssay);
        WriteVramUnlocked(m_transfer.bitbltbuf.dpsm,
                          m_transfer.bitbltbuf.dbp,
                          std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u),
                          x + m_transfer.trxpos.dsax,
                          y + m_transfer.trxpos.dsay,
                          value);
    }

    m_transferState.copiedPixels = total;
    m_transferState.direction = 3u;
}

void GSCpuBackend::PerformLocalToHostTransfer()
{
    m_localToHostBuffer.clear();
    m_localToHostReadPos = 0u;
    if (!m_vram)
        return;

    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t sbw = std::max<uint32_t>(m_transfer.bitbltbuf.sbw, 1u);
    const uint8_t spsm = m_transfer.bitbltbuf.spsm;
    const uint32_t bpp = static_cast<uint32_t>(GSMem::BitsPerPixel(static_cast<GSMem::PixelStorageMode>(spsm)));
    const uint32_t total = rrw * rrh;
    m_localToHostBuffer.reserve((static_cast<size_t>(total) * bpp + 7u) / 8u);

    for (uint32_t pixel = 0u; pixel < total; ++pixel)
    {
        const uint32_t x = pixel % rrw;
        const uint32_t y = pixel / rrw;
        const uint32_t value = ReadVramUnlocked(spsm,
                                                m_transfer.bitbltbuf.sbp,
                                                sbw,
                                                x + m_transfer.trxpos.ssax,
                                                y + m_transfer.trxpos.ssay);
        switch (bpp)
        {
        case 32:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 16u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 24u));
            break;
        case 24:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 16u));
            break;
        case 16:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            break;
        case 8:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            break;
        case 4:
        {
            if ((pixel & 1u) != 0u)
                break;
            uint32_t next = 0u;
            if (pixel + 1u < total)
            {
                const uint32_t nextPixel = pixel + 1u;
                const uint32_t nextX = nextPixel % rrw;
                const uint32_t nextY = nextPixel / rrw;
                next = ReadVramUnlocked(spsm, m_transfer.bitbltbuf.sbp, sbw,
                                        nextX + m_transfer.trxpos.ssax,
                                        nextY + m_transfer.trxpos.ssay);
            }
            m_localToHostBuffer.push_back(static_cast<uint8_t>((value & 0x0Fu) | ((next & 0x0Fu) << 4u)));
            break;
        }
        default:
            break;
        }
    }

    m_transferState.copiedPixels = total;
    m_transferState.localToHostPendingBytes = m_localToHostBuffer.size();
}

uint32_t GSCpuBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!dst || maxBytes == 0u || m_localToHostReadPos >= m_localToHostBuffer.size())
        return 0u;
    const size_t count = std::min<size_t>(maxBytes, m_localToHostBuffer.size() - m_localToHostReadPos);
    std::memcpy(dst, m_localToHostBuffer.data() + m_localToHostReadPos, count);
    m_localToHostReadPos += count;
    m_transferState.localToHostPendingBytes = m_localToHostBuffer.size() - m_localToHostReadPos;
    return static_cast<uint32_t>(count);
}

bool GSCpuBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    FlushDeferredUnlocked();
    if (!m_gpuTried)
    {
        m_gpuTried = true;
        m_gpu = GsGpuRaster::Create();
    }
    if (m_gpu && m_gpu->Clear(context, rgba, GpuOps()))
        return true;
    ReleaseGpuTargets();
    forEachLane([](RasterLane &entry) { entry.linear.DropAll(); });
    if (!m_vram || context.frame.fbw == 0u)
        return false;

    const uint32_t x0 = context.scissor.x0;
    const uint32_t x1 = std::max<uint32_t>(x0, context.scissor.x1);
    const uint32_t y0 = context.scissor.y0;
    const uint32_t y1 = std::max<uint32_t>(y0, context.scissor.y1);
    uint8_t r = static_cast<uint8_t>(rgba);
    uint8_t g = static_cast<uint8_t>(rgba >> 8u);
    uint8_t b = static_cast<uint8_t>(rgba >> 16u);
    uint8_t a = static_cast<uint8_t>(rgba >> 24u);
    if ((context.fba & 1ull) != 0ull && context.frame.psm != GS_PSM_CT24)
        a |= 0x80u;

    const uint32_t fbp = GSInternal::framePageBaseToBlock(context.frame.fbp);
    const uint32_t fbw = std::max<uint32_t>(context.frame.fbw, 1u);
    if (context.frame.psm == GS_PSM_CT32 || context.frame.psm == GS_PSM_CT24)
    {
        const uint32_t source = static_cast<uint32_t>(r) |
                                (static_cast<uint32_t>(g) << 8u) |
                                (static_cast<uint32_t>(b) << 16u) |
                                (static_cast<uint32_t>(a) << 24u);
        for (uint32_t y = y0; y <= y1; ++y)
            for (uint32_t x = x0; x <= x1; ++x)
            {
                uint32_t pixel = source;
                if (context.frame.fbmsk != 0u)
                {
                    const uint32_t old = ReadVramUnlocked(context.frame.psm, fbp, fbw, x, y);
                    pixel = (pixel & ~context.frame.fbmsk) | (old & context.frame.fbmsk);
                }
                WriteVramUnlocked(context.frame.psm, fbp, fbw, x, y, pixel);
            }
        return true;
    }

    if (context.frame.psm == GS_PSM_CT16 || context.frame.psm == GS_PSM_CT16S)
    {
        const uint16_t source = encodeFramePixelPSMCT16(r, g, b, a);
        const uint16_t mask = static_cast<uint16_t>(context.frame.fbmsk);
        for (uint32_t y = y0; y <= y1; ++y)
            for (uint32_t x = x0; x <= x1; ++x)
            {
                uint16_t pixel = source;
                if (mask != 0u)
                {
                    const uint16_t old = static_cast<uint16_t>(ReadVramUnlocked(context.frame.psm, fbp, fbw, x, y));
                    pixel = static_cast<uint16_t>((pixel & ~mask) | (old & mask));
                }
                WriteVramUnlocked(context.frame.psm, fbp, fbw, x, y, pixel);
            }
        return true;
    }
    return false;
}

bool GSCpuBackend::CopyFrameToHostRgba(const GSFrameReg &frame,
                                       uint32_t width,
                                       uint32_t height,
                                       std::vector<uint8_t> &outPixels,
                                       bool preserveAlpha,
                                       bool useLocalMemoryLayout,
                                       bool frameBaseIsPages,
                                       uint32_t sourceOriginX,
                                       uint32_t sourceOriginY) const
{
    if (!m_vram || m_vramSize == 0u)
        return false;

    outPixels.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
    const uint32_t baseBytes = frameBaseIsPages ? frame.fbp * 8192u : frame.fbp * 256u;
    const uint32_t basePtr = frameBaseIsPages ? GSInternal::framePageBaseToBlock(frame.fbp) : frame.fbp;
    const uint32_t fbw = frame.fbw ? frame.fbw : kHostFrameWidth / 64u;
    const uint32_t bytesPerPixel = (frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S) ? 2u : 4u;
    const uint32_t stride = fbw * 64u * bytesPerPixel;

    for (uint32_t y = 0; y < height; ++y)
    {
        uint8_t *dst = outPixels.data() + y * kHostFrameWidth * 4u;
        for (uint32_t x = 0; x < width; ++x)
        {
            const uint32_t sx = sourceOriginX + x;
            const uint32_t sy = sourceOriginY + y;
            if (frame.psm == GS_PSM_CT32 || frame.psm == GS_PSM_CT24)
            {
                uint32_t color = 0u;
                if (useLocalMemoryLayout)
                    color = ReadVramUnlocked(frame.psm, basePtr, fbw, sx, sy);
                else
                {
                    const uint32_t pixelBytes = frame.psm == GS_PSM_CT24 ? 3u : 4u;
                    const uint64_t offset = static_cast<uint64_t>(baseBytes) + static_cast<uint64_t>(sy) * stride + static_cast<uint64_t>(sx) * pixelBytes;
                    if (offset + pixelBytes > m_vramSize)
                        return false;
                    color = m_vram[offset] | (static_cast<uint32_t>(m_vram[offset + 1u]) << 8u) |
                            (static_cast<uint32_t>(m_vram[offset + 2u]) << 16u);
                    if (pixelBytes == 4u)
                        color |= static_cast<uint32_t>(m_vram[offset + 3u]) << 24u;
                }
                dst[x * 4u] = static_cast<uint8_t>(color);
                dst[x * 4u + 1u] = static_cast<uint8_t>(color >> 8u);
                dst[x * 4u + 2u] = static_cast<uint8_t>(color >> 16u);
                dst[x * 4u + 3u] = preserveAlpha && frame.psm != GS_PSM_CT24 ? static_cast<uint8_t>(color >> 24u) : 255u;
            }
            else if (frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S)
            {
                uint16_t color = 0u;
                if (useLocalMemoryLayout)
                    color = static_cast<uint16_t>(ReadVramUnlocked(frame.psm, basePtr, fbw, sx, sy));
                else
                {
                    const uint64_t offset = static_cast<uint64_t>(baseBytes) + static_cast<uint64_t>(sy) * stride + static_cast<uint64_t>(sx) * 2u;
                    if (offset + 2u > m_vramSize)
                        return false;
                    std::memcpy(&color, m_vram + offset, sizeof(color));
                }
                const uint32_t r = color & 31u;
                const uint32_t g = (color >> 5u) & 31u;
                const uint32_t b = (color >> 10u) & 31u;
                dst[x * 4u] = static_cast<uint8_t>((r << 3u) | (r >> 2u));
                dst[x * 4u + 1u] = static_cast<uint8_t>((g << 3u) | (g >> 2u));
                dst[x * 4u + 2u] = static_cast<uint8_t>((b << 3u) | (b >> 2u));
                dst[x * 4u + 3u] = preserveAlpha ? ((color & 0x8000u) ? 0x80u : 0u) : 255u;
            }
            else
            {
                outPixels.clear();
                return false;
            }
        }
    }
    return true;
}

PresentationFrame GSCpuBackend::Present(const GSPresentationRequest &request)
{
    // Snapshot local memory under the backend lock, then perform the expensive
    // display conversion without holding the producer-side raster lock.
    thread_local std::vector<uint8_t> snapshot;
    SnapshotVram(snapshot);
    if (snapshot.empty())
        return {};

    thread_local GSCpuBackend snapshotBackend;
    snapshotBackend.Initialize(snapshot.data(), static_cast<uint32_t>(snapshot.size()));
    return snapshotBackend.PresentFromLocalMemory(request);
}

PresentationFrame GSCpuBackend::PresentFromLocalMemory(const GSPresentationRequest &request)
{
    PresentationFrame result{};
    const GSPmodeState pmode = decodePmode(request.pmode);
    const GSSmode2State smode2 = decodeSMode2(request.smode2);
    const bool fieldMode = smode2.interlaced && !smode2.frameMode;
    const bool oddField = (request.vsyncTick & 1ull) != 0ull;
    const GSFrameReg displayFrame1 = decodeDisplayFrame(request.dispfb1);
    const GSFrameReg displayFrame2 = decodeDisplayFrame(request.dispfb2);
    const GSDisplayReadOrigin origin1 = decodeDisplayReadOrigin(request.dispfb1);
    const GSDisplayReadOrigin origin2 = decodeDisplayReadOrigin(request.dispfb2);
    uint32_t width1 = 0u, height1 = 0u, width2 = 0u, height2 = 0u;
    decodeDisplaySize(request.display1, width1, height1);
    decodeDisplaySize(request.display2, width2, height2);
    // DISPLAY can ask for 640 pixels while DISPFB.FBW only covers 512. Reading
    // past the buffer walks into the next GS page and shows up as a tiled strip.
    auto clampToBufferWidth = [](uint32_t width, const GSFrameReg &frame, const GSDisplayReadOrigin &origin)
    {
        if (frame.fbw == 0u)
            return width;
        const uint32_t bufferWidth = frame.fbw * 64u;
        if (origin.x >= bufferWidth)
            return 0u;
        return std::min(width, bufferWidth - origin.x);
    };
    width1 = clampToBufferWidth(width1, displayFrame1, origin1);
    width2 = clampToBufferWidth(width2, displayFrame2, origin2);
    const bool valid1 = pmode.enableCrt1 && hasDisplaySetup(request.display1, displayFrame1);
    const bool valid2 = pmode.enableCrt2 && hasDisplaySetup(request.display2, displayFrame2);
    if (!valid1 && !valid2)
        return result;

    auto copySource = [&](const GSFrameReg &displayFrame,
                          const GSDisplayReadOrigin &origin,
                          uint32_t &width,
                          uint32_t height,
                          bool allowPreferred,
                          bool preserveAlpha,
                          GSFrameReg &selected,
                          std::vector<uint8_t> &pixels,
                          bool &usedPreferred) -> bool
    {
        selected = displayFrame;
        pixels.clear();
        usedPreferred = false;
        if (allowPreferred && request.hasPreferredSource && request.preferredDestFbp == displayFrame.fbp &&
            request.preferredSource.fbw != 0u)
            width = std::min(width, request.preferredSource.fbw * 64u);
        if (allowPreferred && request.hasPreferredSource && request.preferredDestFbp == displayFrame.fbp &&
            (request.preferredSource.fbw != 0u || request.preferredSource.fbp != displayFrame.fbp) &&
            CopyFrameToHostRgba(request.preferredSource, width, height, pixels, preserveAlpha, true, false, 0u, 0u))
        {
            selected = request.preferredSource;
            usedPreferred = true;
        }
        if (pixels.empty() && !CopyFrameToHostRgba(displayFrame, width, height, pixels, preserveAlpha, true, true, origin.x, origin.y))
            return false;

        if (!usedPreferred && displayFrame.fbp == 0u && countNonBlackPixels(pixels, width, height) == 0u)
        {
            for (const GSFrameReg &candidate : request.contextFrames)
            {
                if (candidate.fbp == selected.fbp && candidate.fbw == selected.fbw && candidate.psm == selected.psm)
                    continue;
                std::vector<uint8_t> candidatePixels;
                if (!CopyFrameToHostRgba(candidate, width, height, candidatePixels, preserveAlpha, true, true, 0u, 0u))
                    continue;
                if (countNonBlackPixels(candidatePixels, width, height) == 0u)
                    continue;
                selected = candidate;
                pixels.swap(candidatePixels);
                break;
            }
        }
        return true;
    };

    if (valid1 && valid2)
    {
        GSFrameReg selected1{}, selected2{};
        std::vector<uint8_t> crt1, crt2;
        bool preferred1 = false, preferred2 = false;
        if (copySource(displayFrame1, origin1, width1, height1, false, true, selected1, crt1, preferred1) &&
            copySource(displayFrame2, origin2, width2, height2, false, true, selected2, crt2, preferred2))
        {
            result.width = std::max(width1, width2);
            result.height = std::max(height1, height2);
            result.pixels.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
            const uint8_t bgR = static_cast<uint8_t>(request.bgcolor);
            const uint8_t bgG = static_cast<uint8_t>(request.bgcolor >> 8u);
            const uint8_t bgB = static_cast<uint8_t>(request.bgcolor >> 16u);
            for (uint32_t y = 0; y < result.height; ++y)
                for (uint32_t x = 0; x < result.width; ++x)
                {
                    uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                    dst[0] = bgR;
                    dst[1] = bgG;
                    dst[2] = bgB;
                    dst[3] = pmode.alp;
                }
            if (!pmode.slbg)
                for (uint32_t y = 0; y < height2; ++y)
                    std::memcpy(result.pixels.data() + y * kHostFrameWidth * 4u, crt2.data() + y * kHostFrameWidth * 4u, width2 * 4u);
            for (uint32_t y = 0; y < height1; ++y)
                for (uint32_t x = 0; x < width1; ++x)
                {
                    const uint8_t *src = crt1.data() + (y * kHostFrameWidth + x) * 4u;
                    uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                    const uint32_t factor = pmode.mmod ? pmode.alp : std::min<uint32_t>(255u, static_cast<uint32_t>(src[3]) * 2u);
                    dst[0] = blendPresentationChannel(src[0], dst[0], factor);
                    dst[1] = blendPresentationChannel(src[1], dst[1], factor);
                    dst[2] = blendPresentationChannel(src[2], dst[2], factor);
                    dst[3] = pmode.amod ? dst[3] : src[3];
                }
            normalizePresentationAlpha(result.pixels, result.width, result.height);
            if (fieldMode)
                applyFieldPresentation(result.pixels, result.width, result.height, oddField);
            result.displayFbp = displayFrame1.fbp;
            result.sourceFbp = selected1.fbp;
            return result;
        }
    }

    const GSFrameReg &displayFrame = valid1 ? displayFrame1 : displayFrame2;
    const GSDisplayReadOrigin &origin = valid1 ? origin1 : origin2;
    result.width = valid1 ? width1 : width2;
    result.height = valid1 ? height1 : height2;
    GSFrameReg selected = displayFrame;
    if (!copySource(displayFrame, origin, result.width, result.height, true, false, selected, result.pixels, result.usedPreferred))
        return {};
    if (fieldMode)
        applyFieldPresentation(result.pixels, result.width, result.height, oddField);
    normalizePresentationAlpha(result.pixels, result.width, result.height);
    result.displayFbp = displayFrame.fbp;
    result.sourceFbp = selected.fbp;
    return result;
}
