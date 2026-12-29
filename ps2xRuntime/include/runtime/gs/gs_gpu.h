#pragma once

#include "runtime/gs/gs_types.h"

#include <cstdint>
#include <memory>
#include <vector>

// GPU raster path for the draws that dominate the software GS. The window
// stays on the existing presenter; finished pixels are written back into
// local memory when the CPU needs them.
class GsGpuRaster
{
public:
    struct Ops
    {
        void *user = nullptr;
        uint32_t (*readPixel)(void *user, uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) = nullptr;
        void (*writePixel)(void *user, uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) = nullptr;
        void (*expandTexture)(void *user, const GSDrawState &state, uint32_t *dst, uint32_t width, uint32_t height) = nullptr;
        // Local memory, read-only, for content checks.
        const uint8_t *vram = nullptr;
        uint32_t vramSize = 0;
    };

    static std::unique_ptr<GsGpuRaster> Create();
    virtual ~GsGpuRaster();

    // Writes dirty render targets back into local memory. Returns true when
    // any pixel was copied.
    virtual bool Sync(const Ops &ops);
    virtual void InvalidateAll();
    // Drops cached targets and textures that overlap this block range, after
    // writing any dirty pixels in that range back to local memory.
    virtual void InvalidateRange(uint32_t beginBlock, uint32_t endBlock, const Ops &ops);
    // Target images keep the padded write span. Textures use the pages that
    // were actually written, so a neighboring texture stays on the GPU.
    virtual void InvalidateTargets(uint32_t beginBlock, uint32_t endBlock);
    virtual void InvalidateTextures(uint32_t beginBlock, uint32_t endBlock);
    virtual void NoteClut(uint64_t paletteHash);
    virtual bool Draw(const GSPrimitiveBatch &batch, const Ops &ops);
    // Triangles sharing one draw state. Returns how many vertices were taken;
    // the triangle after them needs Draw's fallback handling.
    virtual uint32_t DrawTriangles(const GSDrawState & /*state*/, const GSVertex * /*vertices*/, uint32_t /*count*/,
                                   const Ops & /*ops*/) { return 0u; }
    virtual bool Clear(const GSContext &context, uint32_t rgba, const Ops &ops);
    // Blit the color target for this frame buffer onto a Vulkan child of parentWindow.
    virtual bool PresentFrame(void *parentWindow, uint32_t fbp, uint32_t width, uint32_t height);
    // From here on PresentFrame shows fbp's target, whatever it is asked for.
    virtual void LatchPresent(uint32_t /*fbp*/) {}

    // PMODE read-circuit merge for the next PresentFrame: circuit 2 reads the
    // same frame buffer offsetY rows lower and is blended under circuit 1 at
    // alpha (PMODE.ALP / 255). alpha 1 shows circuit 1 alone.
    struct PresentMerge
    {
        int offsetY = 0;
        float alpha = 1.f;
    };
    virtual void SetPresentMerge(const PresentMerge &merge);

protected:
    GsGpuRaster();
    struct Impl;
    explicit GsGpuRaster(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> m;
};

// An HWND, or an X11 window id.
void GsGpuSetHostWindow(void *window);
void *GsGpuHostWindow();
void GsGpuPublish(GsGpuRaster *raster);
void GsGpuUnpublish(GsGpuRaster *raster);
GsGpuRaster *GsGpuPublished();
void GsGpuNotePresented();
bool GsGpuPresented();
bool GsGpuTakePresented();

// Overlay mode (the F2 options menu): the GPU presenter stops drawing into
// its own window and hands each frame to the host loop instead, which draws
// it with the UI on top. A frame is RGBA8, already at the display aspect's
// source size (width x height pixels of the frame, not of the window).
void GsGpuSetOverlay(bool active);
bool GsGpuOverlayActive();
void GsGpuPostSnapshot(const uint8_t *rgba, uint32_t width, uint32_t height);
// Copies the latest posted frame; false when there is none since the last take.
bool GsGpuTakeSnapshot(std::vector<uint8_t> &rgba, uint32_t &width, uint32_t &height);

#if defined(_WIN32) || defined(PS2X_X11)
std::unique_ptr<GsGpuRaster> CreateVulkanGsRaster();
#endif
