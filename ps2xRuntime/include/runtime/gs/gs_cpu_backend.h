#pragma once

#include "runtime/gs/gs_backend.h"
#include "runtime/gs/gs_gpu.h"
#include "runtime/gs/gs_texture_page_cache.h"

#include <array>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

class GSCpuBackend final : public GSRasterBackend
{
public:
    GSCpuBackend();

    void Initialize(uint8_t *vram, uint32_t vramSize) override;
    void Reset() override;

    void Submit(const GSPrimitiveBatch &batch) override;
    void SubmitTriangles(const GSDrawState &state, const GSVertex *vertices, uint32_t count);
    void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override;
    void BeginTransfer(const GSTransferCommand &command) override;
    void UploadImage(const uint8_t *data, uint32_t sizeBytes) override;

    void Flush() override;
    void TextureFlush() override;
    void LatchPresent(uint32_t fbp) override;
    void Sync(GSSyncReason reason) override;
    PresentationFrame Present(const GSPresentationRequest &request) override;

    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override;
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override;

    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override;
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override;
    void SnapshotVram(std::vector<uint8_t> &out) const override;
    GSTransferSnapshot GetTransferSnapshot() const override;

    // Lets triangles queue for parallel rasterization. Only safe when the
    // caller reaches VRAM solely through this backend.
    void SetDeferTriangles(bool enabled);

private:
    void ResetUnlocked();
    void LoadClutUnlocked(const GSTex0Reg &tex0, const GSTexClutReg &texclut);
    uint32_t ReadVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const;
    uint32_t ReadTextureVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y);
    const uint32_t *CachedTexturePage(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y,
                                      uint32_t &pageW, uint32_t &pageH);
    void WriteVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value);
    // Draw writes skip per-pixel cache invalidation; DrawPrimitive drops the
    // target pages up front instead.
    void WriteVramDrawUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value);
    void InvalidateDrawTargets(const GSDrawState &state);

    struct TriangleSetup
    {
        float fx[3], fy[3];
        int minX, maxX, minY, maxY;
        float winding, invAbsDenom;
        bool selfSampling;
        bool splittable;
        bool hasTexture;
        uint64_t textureStart, textureEnd;
        uint64_t targetStart, targetEnd;
        uint64_t depthStart, depthEnd;
    };

    // Triangles that can run in parallel row bands wait here until something
    // needs their results, then draw together.
    struct DeferredTriangle
    {
        GSPrimitiveBatch batch;
        TriangleSetup setup;
    };

    struct RasterLane
    {
        GSMem::TexturePageCache pages;
        GSMem::LinearTextureCache linear;
    };

    RasterLane &lane();
    template <typename Fn>
    void forEachLane(Fn &&fn)
    {
        for (auto &entry : m_lanes)
            fn(*entry);
    }

    void DrawPrimitive(const GSPrimitiveBatch &batch);
    void DrawSprite(const GSPrimitiveBatch &batch);
    bool DrawSpriteFast(const GSPrimitiveBatch &batch, int drawX0, int drawY0, int drawX1, int drawY1,
                        int originX, int originY, int spanX, int spanY, uint32_t z);
    void DrawTriangle(const GSPrimitiveBatch &batch);
    bool SetupTriangle(const GSPrimitiveBatch &batch, TriangleSetup &setup);
    void RasterTriangleRows(const GSPrimitiveBatch &batch, const TriangleSetup &setup, int y0, int y1);
    bool TryDeferTriangle(const GSPrimitiveBatch &batch);
    void FlushDeferredUnlocked();
    void FlushDeferredUnlocked() const { const_cast<GSCpuBackend *>(this)->FlushDeferredUnlocked(); }
    void DrawLine(const GSPrimitiveBatch &batch);
    void WritePixel(const GSDrawState &state, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog);
    uint32_t SampleTexture(const GSDrawState &state, float s, float t, float q, uint16_t u, uint16_t v);
    uint32_t LookupCLUT(const GSDrawState &state, uint8_t index, uint8_t cpsm, uint8_t csm, uint8_t csa, uint8_t sourcePsm);

    bool DrawOnGpu(const GSPrimitiveBatch &batch);
    void SyncGpu() const;
    void ReleaseGpuTargets();
    void NoteGpuWrite(uint32_t beginBlock, uint32_t endBlock);
    GsGpuRaster::Ops GpuOps() const;
    static uint32_t GpuReadPixel(void *user, uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y);
    static void GpuWritePixel(void *user, uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value);
    static void GpuExpandTexture(void *user, const GSDrawState &state, uint32_t *dst, uint32_t width, uint32_t height);

    void PerformLocalToLocalTransfer();
    void PerformLocalToHostTransfer();
    PresentationFrame PresentFromLocalMemory(const GSPresentationRequest &request);
    bool CopyFrameToHostRgba(const GSFrameReg &frame,
                             uint32_t width,
                             uint32_t height,
                             std::vector<uint8_t> &outPixels,
                             bool preserveAlpha,
                             bool useLocalMemoryLayout,
                             bool frameBaseIsPages,
                             uint32_t sourceOriginX,
                             uint32_t sourceOriginY) const;

    using WriteVramFunc = void (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    using ReadVramFunc = uint32_t (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t);

    static constexpr size_t kPsmHandlerCount = 1u << 6u;
    mutable std::mutex m_mutex;
    uint8_t *m_vram = nullptr;
    uint32_t m_vramSize = 0;
    std::array<ReadVramFunc, kPsmHandlerCount> m_readVramFuncs{};
    std::array<WriteVramFunc, kPsmHandlerCount> m_writeVramFuncs{};
    std::array<uint16_t, 512> m_clut{};
    std::array<uint32_t, 2> m_clutCbp{};
    std::vector<std::unique_ptr<RasterLane>> m_lanes;
    std::vector<DeferredTriangle> m_deferred;
    std::vector<std::pair<uint64_t, uint64_t>> m_deferredTextures;
    uint64_t m_deferredTargetStart = 0u;
    uint64_t m_deferredTargetEnd = 0u;
    uint64_t m_deferredDepthStart = 0u;
    uint64_t m_deferredDepthEnd = 0u;
    int64_t m_deferredArea = 0;
    bool m_deferTriangles = false;
    int m_deferredMinY = 0;
    int m_deferredMaxY = 0;

    GSTransferCommand m_transfer{};
    GSTransferSnapshot m_transferState{};
    std::vector<uint8_t> m_localToHostBuffer;
    size_t m_localToHostReadPos = 0;
    mutable std::unique_ptr<GsGpuRaster> m_gpu;
    mutable bool m_gpuTried = false;
    uint64_t m_gpuClutHash = 0;
    bool m_clutHashed = false; // m_gpuClutHash is the hash of m_clut

    // A CSM1 CLUT load reads at most the first KiB of its buffer page. Each
    // memo keeps those bytes and the entries they decode to, so reloading an
    // unchanged CLUT (Kri does before most draws) skips the swizzled reads.
    static constexpr uint32_t kClutSourceBytes = 1024u;
    struct ClutMemo
    {
        uint32_t key = UINT32_MAX;
        std::array<uint8_t, kClutSourceBytes> source{};
        std::array<uint32_t, 256> entries{};
    };
    std::array<ClutMemo, 64> m_clutMemo{};
};
