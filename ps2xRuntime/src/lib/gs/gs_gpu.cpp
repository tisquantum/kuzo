#include "runtime/gs/gs_gpu.h"
#include "runtime/gs/ps2_gs_common.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace
{
    constexpr uint32_t kMaxTarget = 1024u;
    constexpr uint32_t kMaxTextures = 24u;
    constexpr uint32_t kMaxTargets = 4u;

    struct Range
    {
        uint32_t begin = 0;
        uint32_t end = 0;
    };

    bool rangesOverlap(Range a, Range b)
    {
        return a.begin < b.end && b.begin < a.end;
    }

    // A 512x512 texture often extends a page or two into the next buffer.
    // That tail is not the texture the draw is sampling, and treating it as
    // feedback re-reads the framebuffer on every primitive.
    bool overlapsTarget(Range tex, Range target)
    {
        if (!rangesOverlap(tex, target))
            return false;
        if (tex.begin >= target.begin)
            return true;
        const uint32_t dip = std::min(tex.end, target.end) - target.begin;
        return dip > 1024u;
    }

    uint32_t pageHeight(uint32_t psm)
    {
        switch (psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_CT24:
        case GS_PSM_Z32:
        case GS_PSM_Z24:
        case GS_PSM_T8H:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            return 32u;
        case GS_PSM_T8:
            return 64u;
        case GS_PSM_T4:
            return 128u;
        default:
            return 64u;
        }
    }

    uint32_t pageWidth(uint32_t psm)
    {
        switch (psm)
        {
        case GS_PSM_T8:
        case GS_PSM_T4:
            return 128u;
        default:
            return 64u;
        }
    }

    Range targetBlocks(uint32_t pageBase, uint32_t fbw, uint32_t psm, uint32_t height)
    {
        const uint32_t rows = std::max(1u, (height + pageHeight(psm) - 1u) / pageHeight(psm));
        const uint32_t pages = std::max(1u, fbw) * rows;
        const uint32_t begin = pageBase << 5u;
        return {begin, begin + pages * 32u};
    }

    Range textureBlocks(const GSTex0Reg &tex, uint32_t width, uint32_t height)
    {
        const uint32_t pw = pageWidth(tex.psm);
        const uint32_t ph = pageHeight(tex.psm);
        const uint32_t pagesX = std::max<uint32_t>(tex.tbw, (width + pw - 1u) / pw);
        const uint32_t pagesY = std::max(1u, (height + ph - 1u) / ph);
        const uint32_t begin = tex.tbp0 & ~31u;
        return {begin, begin + pagesX * pagesY * 32u};
    }

    bool colorWriteHitsTexture(uint32_t framePsm, uint32_t texPsm)
    {
        // CT24 stores 24 bits and leaves the top byte. T8H/T4HL/T4HH live in
        // that byte, so drawing the frame does not change those textures.
        if (framePsm == GS_PSM_CT24 &&
            (texPsm == GS_PSM_T8H || texPsm == GS_PSM_T4HL || texPsm == GS_PSM_T4HH))
            return false;
        return true;
    }

    bool textureUsesClut(uint32_t psm)
    {
        switch (psm)
        {
        case GS_PSM_T8:
        case GS_PSM_T4:
        case GS_PSM_T8H:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            return true;
        default:
            return false;
        }
    }

    Range textureClut(const GSTex0Reg &tex)
    {
        if (!textureUsesClut(tex.psm))
            return {};
        const uint32_t begin = tex.cbp & ~31u;
        return {begin, begin + 32u};
    }

    bool depthUsed(const GSContext &ctx)
    {
        const uint32_t ztest = static_cast<uint32_t>((ctx.test >> 17) & 3u);
        return ztest != 1u || !ctx.zbuf.zmask;
    }

    const char *kShader = R"HLSL(
cbuffer GsCb : register(b0)
{
    float4 pos0, pos1, pos2;
    float4 col0, col1, col2;
    float4 stq0, stq1, stq2;
    float4 zf0, zf1, zf2;
    uint4 box;
    uint targetW, targetH, texW, texH;
    uint wrapU, wrapV, minU, maxU;
    uint minV, maxV, tfx, tcc;
    uint abe, pabe, fge, fba;
    uint asel, bsel, csel, dsel;
    uint fix, ztest, zwrite, ate;
    uint atst, aref, afail, date;
    uint datm, bilinear, fst, ct24;
    uint fbmsk, fogR, fogG, fogB;
    uint tme, sprite, iip, padMode;
};

Texture2D<uint4> gTex : register(t0);
RWTexture2D<uint2> gTarget : register(u0);

int wrapCoord(int c, int size, uint mode, uint rmin, uint rmax)
{
    if (mode == 0u)
        return int(uint(c) & uint(size - 1));
    if (mode == 1u)
        return clamp(c, 0, size - 1);
    if (mode == 2u)
        return clamp(c, int(rmin), int(rmax));
    return int((uint(c) & rmin) | rmax);
}

uint4 loadTexel(int u, int v)
{
    u = wrapCoord(u, int(texW), wrapU, minU, maxU);
    v = wrapCoord(v, int(texH), wrapV, minV, maxV);
    if (u < 0 || v < 0 || u >= int(texW) || v >= int(texH))
        return uint4(255, 0, 255, 255);
    return gTex.Load(int3(u, v, 0));
}

uint channelLerp(uint c00, uint c10, uint c01, uint c11, float fx, float fy)
{
    float top = float(c00) + (float(c10) - float(c00)) * fx;
    float bottom = float(c01) + (float(c11) - float(c01)) * fx;
    return (uint)clamp(int(top + (bottom - top) * fy + 0.5), 0, 255);
}

uint4 sampleTex(float su, float sv)
{
    if (bilinear == 0u)
        return loadTexel((int)su, (int)sv);
    float sampleU = su - 0.5;
    float sampleV = sv - 0.5;
    int u0 = (int)floor(sampleU);
    int v0 = (int)floor(sampleV);
    float fx = sampleU - float(u0);
    float fy = sampleV - float(v0);
    uint4 c00 = loadTexel(u0, v0);
    uint4 c10 = loadTexel(u0 + 1, v0);
    uint4 c01 = loadTexel(u0, v0 + 1);
    uint4 c11 = loadTexel(u0 + 1, v0 + 1);
    return uint4(
        channelLerp(c00.x, c10.x, c01.x, c11.x, fx, fy),
        channelLerp(c00.y, c10.y, c01.y, c11.y, fx, fy),
        channelLerp(c00.z, c10.z, c01.z, c11.z, fx, fy),
        channelLerp(c00.w, c10.w, c01.w, c11.w, fx, fy));
}

uint pick(uint sel, uint cs, uint cd)
{
    if (sel == 0u)
        return cs;
    if (sel == 1u)
        return cd;
    return 0u;
}

uint blendChannel(uint cs, uint cd, uint cAlpha, uint aSel, uint bSel, uint dSel)
{
    int v = (int(pick(aSel, cs, cd)) - int(pick(bSel, cs, cd))) * int(cAlpha);
    v = (v >> 7) + int(pick(dSel, cs, cd));
    return (uint)clamp(v, 0, 255);
}

bool alphaPass(uint a)
{
    if (ate == 0u)
        return true;
    if (atst == 0u)
        return false;
    if (atst == 1u)
        return true;
    if (atst == 2u)
        return a < aref;
    if (atst == 3u)
        return a <= aref;
    if (atst == 4u)
        return a == aref;
    if (atst == 5u)
        return a >= aref;
    if (atst == 6u)
        return a > aref;
    return a != aref;
}

void shade(uint2 xy, uint r, uint g, uint b, uint a, float su, float sv, float q, float zf, float fogIn)
{
    if (xy.x >= targetW || xy.y >= targetH)
        return;

    if (tme != 0u)
    {
        if (fst == 0u)
        {
            float qq = abs(q) > 1.0e-8 ? q : 1.0;
            su = su * (1.0 / qq) * float(texW);
            sv = sv * (1.0 / qq) * float(texH);
        }
        uint4 texel = sampleTex(su, sv);
        uint tr = texel.x;
        uint tg = texel.y;
        uint tb = texel.z;
        uint ta = tcc != 0u ? texel.w : a;
        if (tfx == 0u)
        {
            r = min(255u, (tr * r) >> 7);
            g = min(255u, (tg * g) >> 7);
            b = min(255u, (tb * b) >> 7);
            a = tcc != 0u ? min(255u, (ta * a) >> 7) : a;
        }
        else if (tfx == 1u)
        {
            r = tr;
            g = tg;
            b = tb;
            a = ta;
        }
        else if (tfx == 2u)
        {
            r = min(255u, ((tr * r) >> 7) + a);
            g = min(255u, ((tg * g) >> 7) + a);
            b = min(255u, ((tb * b) >> 7) + a);
            a = tcc != 0u ? min(255u, ta + a) : a;
        }
        else
        {
            r = min(255u, ((tr * r) >> 7) + a);
            g = min(255u, ((tg * g) >> 7) + a);
            b = min(255u, ((tb * b) >> 7) + a);
            a = tcc != 0u ? ta : a;
        }
    }

    if (fge != 0u)
    {
        uint fog = (uint)clamp(int(fogIn + 0.5), 0, 255);
        uint inv = 255u - fog;
        r = ((fog * r) >> 8) + ((inv * fogR) >> 8);
        g = ((fog * g) >> 8) + ((inv * fogG) >> 8);
        b = ((fog * b) >> 8) + ((inv * fogB) >> 8);
    }

    uint writeRgb = 1u;
    uint writeA = 1u;
    uint writeZ = zwrite;
    if (!alphaPass(a))
    {
        if (afail == 0u)
            return;
        if (afail == 1u)
            writeZ = 0u;
        else if (afail == 2u)
        {
            writeRgb = 0u;
            writeA = 0u;
        }
        else
        {
            writeZ = 0u;
            if (ct24 == 0u)
                writeA = 0u;
        }
    }

    uint2 dest = gTarget[xy];
    if (date != 0u && ct24 == 0u)
    {
        uint bit = (dest.x >> 31) & 1u;
        if (bit != datm)
            return;
    }

    uint z = (uint)(zf + 0.5);
    if (ztest == 0u)
        return;
    if (ztest == 2u && z < dest.y)
        return;
    if (ztest == 3u && z <= dest.y)
        return;

    if (writeRgb != 0u || writeA != 0u)
    {
        uint dr = dest.x & 255u;
        uint dg = (dest.x >> 8) & 255u;
        uint db = (dest.x >> 16) & 255u;
        uint da = ct24 != 0u ? 128u : (dest.x >> 24);
        if (abe != 0u && !(pabe != 0u && (a & 128u) == 0u))
        {
            uint cAlpha = csel == 0u ? a : (csel == 1u ? da : fix);
            r = blendChannel(r, dr, cAlpha, asel, bsel, dsel);
            g = blendChannel(g, dg, cAlpha, asel, bsel, dsel);
            b = blendChannel(b, db, cAlpha, asel, bsel, dsel);
        }
        if (fba != 0u && ct24 == 0u)
            a |= 128u;
        uint pixel = r | (g << 8) | (b << 16) | (a << 24);
        if (ct24 != 0u)
            pixel = (pixel & 0x00ffffffu) | (dest.x & 0xff000000u);
        if (fbmsk != 0u)
            pixel = (pixel & ~fbmsk) | (dest.x & fbmsk);
        if (writeA == 0u)
            pixel = (pixel & 0x00ffffffu) | (dest.x & 0xff000000u);
        if (writeRgb == 0u)
            pixel = (pixel & 0xff000000u) | (dest.x & 0x00ffffffu);
        dest.x = pixel;
    }
    if (writeZ != 0u)
        dest.y = z;
    gTarget[xy] = dest;
}

[numthreads(8, 8, 1)]
void csMain(uint3 id : SV_DispatchThreadID)
{
    int x = int(box.x) + int(id.x);
    int y = int(box.y) + int(id.y);
    if (x > int(box.z) || y > int(box.w))
        return;

    if (sprite != 0u)
    {
        float spanX = max(pos1.x - pos0.x, 1.0);
        float spanY = max(pos1.y - pos0.y, 1.0);
        float tx = (float(x) - pos0.x + 0.5) / spanX;
        float ty = (float(y) - pos0.y + 0.5) / spanY;
        shade(uint2(x, y),
              (uint)clamp(int(col0.x + 0.5), 0, 255),
              (uint)clamp(int(col0.y + 0.5), 0, 255),
              (uint)clamp(int(col0.z + 0.5), 0, 255),
              (uint)clamp(int(col0.w + 0.5), 0, 255),
              stq0.x + (stq1.x - stq0.x) * tx,
              stq0.y + (stq1.y - stq0.y) * ty,
              1.0, zf0.x, zf0.y);
        return;
    }

    float px = float(x) + 0.5;
    float py = float(y) + 0.5;
    float denom = (pos1.y - pos2.y) * (pos0.x - pos2.x) + (pos2.x - pos1.x) * (pos0.y - pos2.y);
    float inv = 1.0 / abs(denom);
    float wind = denom < 0.0 ? -1.0 : 1.0;
    float w0 = ((pos1.y - pos2.y) * (px - pos2.x) + (pos2.x - pos1.x) * (py - pos2.y)) * wind * inv;
    float w1 = ((pos2.y - pos0.y) * (px - pos2.x) + (pos0.x - pos2.x) * (py - pos2.y)) * wind * inv;
    float w2 = 1.0 - w0 - w1;
    if (w0 < -1.0e-4 || w1 < -1.0e-4 || w2 < -1.0e-4)
        return;

    float4 color = iip != 0u ? col0 * w0 + col1 * w1 + col2 * w2 : col2;
    float4 stq = stq0 * w0 + stq1 * w1 + stq2 * w2;
    float zf = zf0.x * w0 + zf1.x * w1 + zf2.x * w2;
    float fog = iip != 0u ? zf0.y * w0 + zf1.y * w1 + zf2.y * w2 : zf2.y;
    shade(uint2(x, y),
          (uint)clamp(int(color.x + 0.5), 0, 255),
          (uint)clamp(int(color.y + 0.5), 0, 255),
          (uint)clamp(int(color.z + 0.5), 0, 255),
          (uint)clamp(int(color.w + 0.5), 0, 255),
          stq.x, stq.y, stq.z, zf, fog);
}
)HLSL";

    struct GpuVertex
    {
        float x, y, pad0, pad1;
        float r, g, b, a;
        float s, t, q, pad2;
        float z, fog, pad3, pad4;
    };

    struct alignas(16) GpuCb
    {
        float pos[3][4]{};
        float col[3][4]{};
        float stq[3][4]{};
        float zf[3][4]{};
        uint32_t box[4]{};
        uint32_t targetW, targetH, texW, texH;
        uint32_t wrapU, wrapV, minU, maxU;
        uint32_t minV, maxV, tfx, tcc;
        uint32_t abe, pabe, fge, fba;
        uint32_t asel, bsel, csel, dsel;
        uint32_t fix, ztest, zwrite, ate;
        uint32_t atst, aref, afail, date;
        uint32_t datm, linear, fst, ct24;
        uint32_t fbmsk, fogR, fogG, fogB;
        uint32_t tme, sprite, iip, padMode;
    };

    struct TexKey
    {
        uint32_t tbp = 0;
        uint32_t cbp = 0;
        uint32_t wh = 0;
        uint16_t tbw = 0;
        uint8_t psm = 0;
        uint8_t cpsm = 0;
        uint8_t csa = 0;
        uint8_t csm = 0;
        bool operator==(const TexKey &other) const
        {
            return tbp == other.tbp && cbp == other.cbp && wh == other.wh && tbw == other.tbw &&
                   psm == other.psm && cpsm == other.cpsm && csa == other.csa && csm == other.csm;
        }
    };

    struct TextureSlot
    {
        bool live = false;
        TexKey key{};
        uint32_t clutGen = 0;
        uint32_t texa = 0;
        uint32_t stamp = 0;
        Range blocks{};
        Range clut{};
        ComPtr<ID3D11Texture2D> tex;
        ComPtr<ID3D11ShaderResourceView> srv;
    };

    struct TargetSlot
    {
        bool live = false;
        bool dirty = false;
        uint32_t fbp = 0, fbw = 0, fpsm = 0, zbp = 0, zpsm = 0;
        uint32_t width = 0, height = 0;
        uint32_t stamp = 0;
        int dirtyX0 = 0, dirtyY0 = 0, dirtyX1 = 0, dirtyY1 = 0;
        Range color{};
        Range depth{};
        ComPtr<ID3D11Texture2D> tex;
        ComPtr<ID3D11UnorderedAccessView> uav;
        ComPtr<ID3D11Texture2D> staging;
    };

    void noteReject(const char *reason)
    {
        static uint32_t shown = 0;
        if (shown >= 12u)
            return;
        ++shown;
        std::fprintf(stderr, "gs gpu skip: %s\n", reason);
    }
}

GsGpuRaster::GsGpuRaster() = default;

struct GsGpuRaster::Impl
{
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11ComputeShader> cs;
    ComPtr<ID3D11InputLayout> layout;
    ComPtr<ID3D11Buffer> vertices;
    ComPtr<ID3D11Buffer> constants;
    ComPtr<ID3D11RasterizerState> raster;
    ComPtr<ID3D11BlendState> blend;
    ComPtr<ID3D11DepthStencilState> depth;
    ComPtr<ID3D11Texture2D> dummy;
    ComPtr<ID3D11RenderTargetView> dummyRtv;
    ComPtr<ID3D11Texture2D> white;
    ComPtr<ID3D11ShaderResourceView> whiteSrv;
    TextureSlot textures[kMaxTextures]{};
    TargetSlot targets[kMaxTargets]{};
    uint32_t clock = 1;
    uint32_t texClock = 1;
    uint32_t clutGen = 1;
    uint64_t draws = 0;
    uint64_t rejects = 0;
    uint32_t syncs = 0;

    TargetSlot *findTarget(const GSContext &ctx, const Ops &ops, bool create);
    TextureSlot *findTexture(const GSDrawState &state, const Ops &ops, const TargetSlot &target);
    void download(TargetSlot &slot, const Ops &ops);
    void bindTarget(TargetSlot &slot);
    bool submit(const GSPrimitiveBatch &batch, const Ops &ops);
};

GsGpuRaster::GsGpuRaster(std::unique_ptr<Impl> impl)
    : m(std::move(impl))
{
}

GsGpuRaster::~GsGpuRaster() = default;

bool GsGpuRaster::PresentFrame(void *, uint32_t, uint32_t, uint32_t)
{
    return false;
}

void GsGpuRaster::SetPresentMerge(const PresentMerge &)
{
}

std::unique_ptr<GsGpuRaster> GsGpuRaster::Create()
{
    const char *env = std::getenv("PS2X_GS_GPU");
    if (env && env[0] == '0')
        return nullptr;
    const char *vkEnv = std::getenv("PS2X_GS_VULKAN");
    if (!(vkEnv && vkEnv[0] == '0'))
    {
        if (std::unique_ptr<GsGpuRaster> vk = CreateVulkanGsRaster())
            return vk;
    }

    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL level{};
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0,
                                   D3D11_SDK_VERSION, device.GetAddressOf(), &level, context.GetAddressOf());
    if (FAILED(hr))
    {
        std::fprintf(stderr, "gs gpu: device create failed\n");
        return nullptr;
    }
    if (level < D3D_FEATURE_LEVEL_11_0)
    {
        std::fprintf(stderr, "gs gpu: feature level 11 is required\n");
        return nullptr;
    }

    auto impl = std::make_unique<Impl>();
    impl->device = device;
    impl->context = context;

    ComPtr<ID3DBlob> csBlob, errors;
    if (FAILED(D3DCompile(kShader, std::strlen(kShader), "gs.hlsl", nullptr, nullptr, "csMain", "cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, csBlob.GetAddressOf(), errors.GetAddressOf())))
    {
        std::fprintf(stderr, "gs gpu: compute shader failed\n%s\n",
                     errors ? static_cast<const char *>(errors->GetBufferPointer()) : "");
        return nullptr;
    }
    if (FAILED(device->CreateComputeShader(csBlob->GetBufferPointer(), csBlob->GetBufferSize(), nullptr, impl->cs.GetAddressOf())))
    {
        std::fprintf(stderr, "gs gpu: compute shader create failed\n");
        return nullptr;
    }

    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = sizeof(GpuCb);
    cb.Usage = D3D11_USAGE_DYNAMIC;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    device->CreateBuffer(&cb, nullptr, impl->constants.GetAddressOf());

    const uint32_t whitePixel = 0xFFFFFFFFu;
    D3D11_TEXTURE2D_DESC white{};
    white.Width = 1;
    white.Height = 1;
    white.MipLevels = 1;
    white.ArraySize = 1;
    white.Format = DXGI_FORMAT_R8G8B8A8_UINT;
    white.SampleDesc.Count = 1;
    white.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA whiteData{};
    whiteData.pSysMem = &whitePixel;
    whiteData.SysMemPitch = 4;
    device->CreateTexture2D(&white, &whiteData, impl->white.GetAddressOf());
    device->CreateShaderResourceView(impl->white.Get(), nullptr, impl->whiteSrv.GetAddressOf());

    std::fprintf(stderr, "gs gpu: d3d11 compute raster enabled\n");
    return std::unique_ptr<GsGpuRaster>(new GsGpuRaster(std::move(impl)));
}

void GsGpuRaster::Impl::download(TargetSlot &slot, const Ops &ops)
{
    if (!slot.live || !slot.dirty || !ops.writePixel)
    {
        slot.dirty = false;
        return;
    }
    ID3D11UnorderedAccessView *noneUav = nullptr;
    context->CSSetUnorderedAccessViews(0, 1, &noneUav, nullptr);
    ID3D11ShaderResourceView *noneSrv = nullptr;
    context->CSSetShaderResources(0, 1, &noneSrv);
    context->CopyResource(slot.staging.Get(), slot.tex.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(slot.staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
    {
        slot.dirty = false;
        return;
    }
    const int x0 = std::max(slot.dirtyX0, 0);
    const int y0 = std::max(slot.dirtyY0, 0);
    const int x1 = std::min(slot.dirtyX1, static_cast<int>(slot.width) - 1);
    const int y1 = std::min(slot.dirtyY1, static_cast<int>(slot.height) - 1);
    const uint32_t colorBase = GSInternal::framePageBaseToBlock(slot.fbp);
    const uint32_t depthBase = GSInternal::framePageBaseToBlock(slot.zbp);
    const bool writeZ = slot.zpsm == GS_PSM_Z32 || slot.zpsm == GS_PSM_Z24 || slot.zpsm == GS_PSM_Z16 || slot.zpsm == GS_PSM_Z16S;
    for (int y = y0; y <= y1; ++y)
    {
        const auto *row = reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch);
        for (int x = x0; x <= x1; ++x)
        {
            const uint32_t color = row[static_cast<size_t>(x) * 2u];
            const uint32_t z = row[static_cast<size_t>(x) * 2u + 1u];
            ops.writePixel(ops.user, slot.fpsm, colorBase, slot.fbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y), color);
            if (writeZ)
                ops.writePixel(ops.user, slot.zpsm, depthBase, slot.fbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y), z);
        }
    }
    context->Unmap(slot.staging.Get(), 0);
    slot.dirty = false;
}

bool GsGpuRaster::Sync(const Ops &ops)
{
    if (!m)
        return false;
    bool wrote = false;
    for (TargetSlot &slot : m->targets)
    {
        if (slot.live && slot.dirty)
            wrote = true;
        m->download(slot, ops);
    }
    if ((++m->syncs % 120u) == 0u)
        std::fprintf(stderr, "gs gpu draws=%llu reject=%llu\n",
                     static_cast<unsigned long long>(m->draws),
                     static_cast<unsigned long long>(m->rejects));
    return wrote;
}

void GsGpuRaster::InvalidateAll()
{
    if (!m)
        return;
    for (TargetSlot &slot : m->targets)
        slot.live = false;
    for (TextureSlot &slot : m->textures)
        slot.live = false;
}

void GsGpuRaster::InvalidateTargets(uint32_t beginBlock, uint32_t endBlock)
{
    if (!m || beginBlock >= endBlock)
        return;
    const Range hit{beginBlock, endBlock};
    for (TargetSlot &slot : m->targets)
    {
        if (!slot.live || (!overlapsTarget(hit, slot.color) && !overlapsTarget(hit, slot.depth)))
            continue;
        slot.live = false;
    }
}

void GsGpuRaster::InvalidateTextures(uint32_t beginBlock, uint32_t endBlock)
{
    if (!m || beginBlock >= endBlock)
        return;
    const Range hit{beginBlock, endBlock};
    for (TextureSlot &slot : m->textures)
    {
        if (slot.live && (rangesOverlap(hit, slot.blocks) || rangesOverlap(hit, slot.clut)))
            slot.live = false;
    }
}

void GsGpuRaster::InvalidateRange(uint32_t beginBlock, uint32_t endBlock, const Ops &ops)
{
    if (!m || beginBlock >= endBlock)
        return;
    const Range hit{beginBlock, endBlock};
    for (TargetSlot &slot : m->targets)
    {
        if (!slot.live || (!overlapsTarget(hit, slot.color) && !overlapsTarget(hit, slot.depth)))
            continue;
        if (slot.dirty)
            m->download(slot, ops);
        slot.live = false;
    }
    InvalidateTextures(beginBlock, endBlock);
}

void GsGpuRaster::NoteClut(uint64_t)
{
    if (m)
        ++m->clutGen;
}

TargetSlot *GsGpuRaster::Impl::findTarget(const GSContext &ctx, const Ops &ops, bool create)
{
    const uint32_t fbp = ctx.frame.fbp;
    const uint32_t fbw = ctx.frame.fbw;
    const uint32_t fpsm = ctx.frame.psm;
    const uint32_t zbp = ctx.zbuf.zbp;
    const uint32_t zpsm = ctx.zbuf.psm;
    // A scissor of 2047 is "no clip", not a 2048-row buffer. Sizing the target
    // from that covers most of VRAM and makes every texture look like feedback.
    uint32_t wantH = ctx.scissor.y1 + 1u;
    if (wantH < 32u || wantH > 512u)
        wantH = 448u;
    TargetSlot *slot = nullptr;
    for (TargetSlot &candidate : targets)
    {
        if (candidate.live && candidate.fbp == fbp && candidate.fbw == fbw && candidate.fpsm == fpsm &&
            candidate.zbp == zbp && candidate.zpsm == zpsm && candidate.height >= wantH)
        {
            slot = &candidate;
            break;
        }
    }
    if (!create)
        return slot;
    if (slot == nullptr)
    {
        slot = &targets[0];
        for (TargetSlot &candidate : targets)
        {
            if (!candidate.live || candidate.stamp < slot->stamp)
                slot = &candidate;
        }
        if (slot->live && slot->dirty)
            download(*slot, ops);
        slot->live = false;
    }
    if (slot->live)
    {
        slot->stamp = ++clock;
        return slot;
    }

    const uint32_t width = fbw * 64u;
    const uint32_t height = wantH;
    if (width == 0u || width > kMaxTarget || !ops.readPixel)
        return nullptr;

    std::vector<uint32_t> pixels(static_cast<size_t>(width) * height * 2u, 0u);
    const uint32_t colorBase = GSInternal::framePageBaseToBlock(fbp);
    const uint32_t depthBase = GSInternal::framePageBaseToBlock(zbp);
    const bool readZ = zpsm == GS_PSM_Z32 || zpsm == GS_PSM_Z24 || zpsm == GS_PSM_Z16 || zpsm == GS_PSM_Z16S;
    for (uint32_t y = 0; y < height; ++y)
    {
        uint32_t *row = pixels.data() + static_cast<size_t>(y) * width * 2u;
        for (uint32_t x = 0; x < width; ++x)
        {
            row[x * 2u] = ops.readPixel(ops.user, fpsm, colorBase, fbw, x, y);
            row[x * 2u + 1u] = readZ ? ops.readPixel(ops.user, zpsm, depthBase, fbw, x, y) : 0u;
        }
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R32G32_UINT;
    desc.SampleDesc.Count = 1;
    desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    D3D11_SUBRESOURCE_DATA data{};
    data.pSysMem = pixels.data();
    data.SysMemPitch = width * 8u;
    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(device->CreateTexture2D(&desc, &data, tex.GetAddressOf())))
        return nullptr;
    ComPtr<ID3D11UnorderedAccessView> uav;
    if (FAILED(device->CreateUnorderedAccessView(tex.Get(), nullptr, uav.GetAddressOf())))
        return nullptr;
    desc.BindFlags = 0;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, staging.GetAddressOf())))
        return nullptr;

    slot->live = true;
    slot->dirty = false;
    slot->fbp = fbp;
    slot->fbw = fbw;
    slot->fpsm = fpsm;
    slot->zbp = zbp;
    slot->zpsm = zpsm;
    slot->width = width;
    slot->height = height;
    slot->stamp = ++clock;
    slot->color = targetBlocks(fbp, fbw, fpsm, height);
    slot->depth = targetBlocks(zbp, fbw, zpsm, height);
    slot->tex = tex;
    slot->uav = uav;
    slot->staging = staging;
    return slot;
}

TextureSlot *GsGpuRaster::Impl::findTexture(const GSDrawState &state, const Ops &ops, const TargetSlot &target)
{
    const GSTex0Reg &tex = state.context.tex0;
    const uint32_t width = std::max<uint32_t>(state.textureWidth, 1u);
    const uint32_t height = std::max<uint32_t>(state.textureHeight, 1u);
    if (width > 1024u || height > 1024u || !ops.expandTexture)
        return nullptr;
    const Range blocks = textureBlocks(tex, width, height);
    const Range clut = textureClut(tex);
    // Depth can share the last pages of a power-of-two texture. Writing those
    // pages back means reading the whole framebuffer on every draw. Color
    // overlap is real render-target feedback and still flushes.
    const bool feedback = colorWriteHitsTexture(target.fpsm, tex.psm) && overlapsTarget(blocks, target.color);
    if (feedback && target.dirty)
    {
        static int feedbackLogs = 0;
        if (feedbackLogs < 8)
        {
            ++feedbackLogs;
            std::fprintf(stderr,
                         "gs gpu feedback tbp=%u psm=%u %ux%u body=%u-%u fbp=%u color=%u-%u\n",
                         tex.tbp0, tex.psm, width, height, blocks.begin, blocks.end, target.fbp, target.color.begin,
                         target.color.end);
        }
        download(const_cast<TargetSlot &>(target), ops);
    }

    const uint32_t texa = static_cast<uint32_t>(state.texa.ta0) |
                          (static_cast<uint32_t>(state.texa.ta1) << 8) |
                          (state.texa.aem ? 0x10000u : 0u);
    TexKey key{};
    key.tbp = tex.tbp0;
    key.cbp = tex.cbp;
    key.wh = width | (height << 16);
    key.tbw = tex.tbw;
    key.psm = tex.psm;
    key.cpsm = tex.cpsm;
    key.csa = tex.csa;
    key.csm = tex.csm;

    if (!feedback)
    {
        for (TextureSlot &slot : textures)
        {
            if (slot.live && slot.key == key && slot.clutGen == clutGen && slot.texa == texa && slot.srv)
            {
                slot.stamp = ++texClock;
                return &slot;
            }
        }
    }

    std::vector<uint32_t> pixels(static_cast<size_t>(width) * height);
    ops.expandTexture(ops.user, state, pixels.data(), width, height);

    TextureSlot *slot = &textures[0];
    for (TextureSlot &candidate : textures)
    {
        if (!candidate.live || candidate.clutGen != clutGen || candidate.stamp < slot->stamp)
            slot = &candidate;
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UINT;
    desc.SampleDesc.Count = 1;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data{};
    data.pSysMem = pixels.data();
    data.SysMemPitch = width * 4u;
    ComPtr<ID3D11Texture2D> gpuTex;
    if (FAILED(device->CreateTexture2D(&desc, &data, gpuTex.GetAddressOf())))
        return nullptr;
    ComPtr<ID3D11ShaderResourceView> srv;
    if (FAILED(device->CreateShaderResourceView(gpuTex.Get(), nullptr, srv.GetAddressOf())))
        return nullptr;
    slot->live = !feedback;
    slot->key = key;
    slot->clutGen = clutGen;
    slot->texa = texa;
    slot->stamp = ++texClock;
    slot->blocks = blocks;
    slot->clut = clut;
    slot->tex = gpuTex;
    slot->srv = srv;
    return slot;
}

void GsGpuRaster::Impl::bindTarget(TargetSlot &slot)
{
    ID3D11UnorderedAccessView *uav = slot.uav.Get();
    context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
}

bool GsGpuRaster::Impl::submit(const GSPrimitiveBatch &batch, const Ops &ops)
{
    const GSDrawState &state = batch.state;
    const GSContext &ctx = state.context;
    const uint8_t kind = state.prim.type;
    if (kind != GS_PRIM_SPRITE && kind != GS_PRIM_TRIANGLE && kind != GS_PRIM_TRISTRIP && kind != GS_PRIM_TRIFAN)
    {
        noteReject("primitive");
        return false;
    }
    if (kind == GS_PRIM_SPRITE && batch.vertexCount < 2u)
        return false;
    if (kind != GS_PRIM_SPRITE && batch.vertexCount < 3u)
        return false;
    if (ctx.frame.psm != GS_PSM_CT32 && ctx.frame.psm != GS_PSM_CT24)
    {
        noteReject("frame format");
        return false;
    }
    if (ctx.frame.fbw == 0u || ctx.frame.fbw * 64u > kMaxTarget)
    {
        noteReject("frame width");
        return false;
    }
    const bool usesZ = depthUsed(ctx);
    if (usesZ && ctx.zbuf.psm == GS_PSM_Z32)
    {
        noteReject("z32");
        return false;
    }
    if (usesZ && ctx.zbuf.psm != GS_PSM_Z32 && ctx.zbuf.psm != GS_PSM_Z24 &&
        ctx.zbuf.psm != GS_PSM_Z16 && ctx.zbuf.psm != GS_PSM_Z16S)
    {
        noteReject("z format");
        return false;
    }
    for (uint8_t i = 0; i < batch.vertexCount && i < 3u; ++i)
    {
        if (batch.vertices[i].z > 16777215.0)
        {
            noteReject("z range");
            return false;
        }
    }

    TargetSlot *target = findTarget(ctx, ops, true);
    if (target == nullptr)
    {
        noteReject("target");
        return false;
    }
    TextureSlot *texture = nullptr;
    if (state.prim.tme)
    {
        texture = findTexture(state, ops, *target);
        if (texture == nullptr || !texture->srv)
        {
            noteReject("texture");
            return false;
        }
    }

    const int ofx = ctx.xyoffset.ofx >> 4;
    const int ofy = ctx.xyoffset.ofy >> 4;
    GpuVertex vert[6]{};
    uint32_t count = 0;
    const auto setVert = [&](GpuVertex &out, const GSVertex &src, float x, float y, float s, float t, float q)
    {
        out.x = x;
        out.y = y;
        out.r = src.r;
        out.g = src.g;
        out.b = src.b;
        out.a = src.a;
        out.s = s;
        out.t = t;
        out.q = q;
        out.z = static_cast<float>(src.z);
        out.fog = src.fog;
    };
    bool fst = state.prim.fst;
    if (kind == GS_PRIM_SPRITE)
    {
        const GSVertex &v0 = batch.vertices[0];
        const GSVertex &v1 = batch.vertices[1];
        float x0 = static_cast<float>(static_cast<int>(v0.x) - ofx);
        float y0 = static_cast<float>(static_cast<int>(v0.y) - ofy);
        float x1 = static_cast<float>(static_cast<int>(v1.x) - ofx);
        float y1 = static_cast<float>(static_cast<int>(v1.y) - ofy);
        if (x0 > x1)
            std::swap(x0, x1);
        if (y0 > y1)
            std::swap(y0, y1);
        const float texW = static_cast<float>(std::max<uint32_t>(state.textureWidth, 1u));
        const float texH = static_cast<float>(std::max<uint32_t>(state.textureHeight, 1u));
        float u0 = 0, v0u = 0, u1 = 0, v1u = 0;
        if (state.prim.fst)
        {
            u0 = static_cast<float>(v0.u >> 4);
            v0u = static_cast<float>(v0.v >> 4);
            u1 = static_cast<float>(v1.u >> 4);
            v1u = static_cast<float>(v1.v >> 4);
        }
        else
        {
            const float q0 = std::fabs(v0.q) > 1.0e-8f ? v0.q : 1.0f;
            const float q1 = std::fabs(v1.q) > 1.0e-8f ? v1.q : 1.0f;
            u0 = (v0.s / q0) * texW;
            v0u = (v0.t / q0) * texH;
            u1 = (v1.s / q1) * texW;
            v1u = (v1.t / q1) * texH;
            fst = true;
        }
        const GSVertex &color = v1;
        setVert(vert[0], color, x0, y0, u0, v0u, 1.0f);
        setVert(vert[1], color, x1, y0, u1, v0u, 1.0f);
        setVert(vert[2], color, x0, y1, u0, v1u, 1.0f);
        setVert(vert[3], color, x1, y0, u1, v0u, 1.0f);
        setVert(vert[4], color, x1, y1, u1, v1u, 1.0f);
        setVert(vert[5], color, x0, y1, u0, v1u, 1.0f);
        vert[0].z = vert[1].z = vert[2].z = vert[3].z = vert[4].z = vert[5].z = static_cast<float>(v1.z);
        count = 6;
    }
    else
    {
        const GSVertex &flat = batch.vertices[2];
        for (uint32_t i = 0; i < 3u; ++i)
        {
            const GSVertex &src = state.prim.iip ? batch.vertices[i] : flat;
            float s = 0, t = 0, q = 1;
            if (state.prim.fst)
            {
                s = static_cast<float>(batch.vertices[i].u) / 16.0f;
                t = static_cast<float>(batch.vertices[i].v) / 16.0f;
            }
            else
            {
                s = batch.vertices[i].s;
                t = batch.vertices[i].t;
                q = batch.vertices[i].q;
            }
            setVert(vert[i], src, batch.vertices[i].x - static_cast<float>(ofx), batch.vertices[i].y - static_cast<float>(ofy), s, t, q);
            vert[i].z = static_cast<float>(batch.vertices[i].z);
            vert[i].fog = state.prim.iip ? batch.vertices[i].fog : flat.fog;
        }
        count = 3;
    }

    if (kind != GS_PRIM_SPRITE)
    {
        const float denom = (vert[1].y - vert[2].y) * (vert[0].x - vert[2].x) + (vert[2].x - vert[1].x) * (vert[0].y - vert[2].y);
        if (std::fabs(denom) < 0.001f)
            return true;
    }

    int minX = 0, minY = 0, maxX = 0, maxY = 0;
    if (kind == GS_PRIM_SPRITE)
    {
        const int x1i = std::max(static_cast<int>(vert[1].x), static_cast<int>(vert[0].x) + 1);
        const int y1i = std::max(static_cast<int>(vert[4].y), static_cast<int>(vert[0].y) + 1);
        minX = std::max(static_cast<int>(vert[0].x), static_cast<int>(ctx.scissor.x0));
        minY = std::max(static_cast<int>(vert[0].y), static_cast<int>(ctx.scissor.y0));
        maxX = std::min(x1i - 1, static_cast<int>(ctx.scissor.x1));
        maxY = std::min(y1i - 1, static_cast<int>(ctx.scissor.y1));
    }
    else
    {
        const float minFx = std::min(vert[0].x, std::min(vert[1].x, vert[2].x));
        const float maxFx = std::max(vert[0].x, std::max(vert[1].x, vert[2].x));
        const float minFy = std::min(vert[0].y, std::min(vert[1].y, vert[2].y));
        const float maxFy = std::max(vert[0].y, std::max(vert[1].y, vert[2].y));
        minX = std::clamp(static_cast<int>(std::floor(minFx)), static_cast<int>(ctx.scissor.x0), static_cast<int>(ctx.scissor.x1));
        maxX = std::clamp(static_cast<int>(std::ceil(maxFx)), static_cast<int>(ctx.scissor.x0), static_cast<int>(ctx.scissor.x1));
        minY = std::clamp(static_cast<int>(std::floor(minFy)), static_cast<int>(ctx.scissor.y0), static_cast<int>(ctx.scissor.y1));
        maxY = std::clamp(static_cast<int>(std::ceil(maxFy)), static_cast<int>(ctx.scissor.y0), static_cast<int>(ctx.scissor.y1));
    }
    minX = std::max(minX, 0);
    minY = std::max(minY, 0);
    maxX = std::min(maxX, static_cast<int>(target->width) - 1);
    maxY = std::min(maxY, static_cast<int>(target->height) - 1);
    if (minX > maxX || minY > maxY)
        return true;

    GpuCb cb{};
    const uint32_t vertCount = kind == GS_PRIM_SPRITE ? 1u : 3u;
    for (uint32_t i = 0; i < vertCount; ++i)
    {
        cb.pos[i][0] = vert[i].x;
        cb.pos[i][1] = vert[i].y;
        cb.col[i][0] = vert[i].r;
        cb.col[i][1] = vert[i].g;
        cb.col[i][2] = vert[i].b;
        cb.col[i][3] = vert[i].a;
        cb.stq[i][0] = vert[i].s;
        cb.stq[i][1] = vert[i].t;
        cb.stq[i][2] = vert[i].q;
        cb.zf[i][0] = vert[i].z;
        cb.zf[i][1] = vert[i].fog;
    }
    if (kind == GS_PRIM_SPRITE)
    {
        cb.pos[1][0] = vert[4].x;
        cb.pos[1][1] = vert[4].y;
        cb.stq[1][0] = vert[4].s;
        cb.stq[1][1] = vert[4].t;
    }
    cb.box[0] = static_cast<uint32_t>(minX);
    cb.box[1] = static_cast<uint32_t>(minY);
    cb.box[2] = static_cast<uint32_t>(maxX);
    cb.box[3] = static_cast<uint32_t>(maxY);
    (void)count;
    cb.targetW = target->width;
    cb.targetH = target->height;
    cb.texW = std::max<uint32_t>(state.textureWidth, 1u);
    cb.texH = std::max<uint32_t>(state.textureHeight, 1u);
    cb.wrapU = static_cast<uint32_t>(ctx.clamp & 3u);
    cb.wrapV = static_cast<uint32_t>((ctx.clamp >> 2) & 3u);
    cb.minU = static_cast<uint32_t>((ctx.clamp >> 4) & 0x3FFu);
    cb.maxU = static_cast<uint32_t>((ctx.clamp >> 14) & 0x3FFu);
    cb.minV = static_cast<uint32_t>((ctx.clamp >> 24) & 0x3FFu);
    cb.maxV = static_cast<uint32_t>((ctx.clamp >> 34) & 0x3FFu);
    cb.tfx = ctx.tex0.tfx;
    cb.tcc = ctx.tex0.tcc;
    cb.abe = state.prim.abe ? 1u : 0u;
    cb.pabe = state.pabe ? 1u : 0u;
    cb.fge = state.prim.fge ? 1u : 0u;
    cb.fba = (ctx.fba & 1ull) != 0ull ? 1u : 0u;
    cb.asel = static_cast<uint32_t>(ctx.alpha & 3u);
    cb.bsel = static_cast<uint32_t>((ctx.alpha >> 2) & 3u);
    cb.csel = static_cast<uint32_t>((ctx.alpha >> 4) & 3u);
    cb.dsel = static_cast<uint32_t>((ctx.alpha >> 6) & 3u);
    cb.fix = static_cast<uint32_t>((ctx.alpha >> 32) & 0xFFu);
    cb.ztest = static_cast<uint32_t>((ctx.test >> 17) & 3u);
    cb.zwrite = ctx.zbuf.zmask ? 0u : 1u;
    cb.ate = static_cast<uint32_t>(ctx.test & 1u);
    cb.atst = static_cast<uint32_t>((ctx.test >> 1) & 7u);
    cb.aref = static_cast<uint32_t>((ctx.test >> 4) & 0xFFu);
    cb.afail = static_cast<uint32_t>((ctx.test >> 12) & 3u);
    cb.date = static_cast<uint32_t>((ctx.test >> 14) & 1u);
    cb.datm = static_cast<uint32_t>((ctx.test >> 15) & 1u);
    cb.linear = state.linearFilter ? 1u : 0u;
    cb.fst = fst ? 1u : 0u;
    cb.ct24 = ctx.frame.psm == GS_PSM_CT24 ? 1u : 0u;
    cb.fbmsk = ctx.frame.fbmsk;
    cb.fogR = state.fogR;
    cb.fogG = state.fogG;
    cb.fogB = state.fogB;
    cb.tme = state.prim.tme ? 1u : 0u;
    cb.sprite = kind == GS_PRIM_SPRITE ? 1u : 0u;
    cb.iip = state.prim.iip ? 1u : 0u;
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
        return false;
    std::memcpy(mapped.pData, &cb, sizeof(cb));
    context->Unmap(constants.Get(), 0);

    bindTarget(*target);
    ID3D11Buffer *constant = constants.Get();
    context->CSSetConstantBuffers(0, 1, &constant);
    context->CSSetShader(cs.Get(), nullptr, 0);
    ID3D11ShaderResourceView *srv = texture ? texture->srv.Get() : whiteSrv.Get();
    context->CSSetShaderResources(0, 1, &srv);
    const UINT groupsX = (static_cast<UINT>(maxX - minX) + 8u) / 8u;
    const UINT groupsY = (static_cast<UINT>(maxY - minY) + 8u) / 8u;
    context->Dispatch(groupsX, groupsY, 1u);

    if (!target->dirty)
    {
        target->dirtyX0 = minX;
        target->dirtyY0 = minY;
        target->dirtyX1 = maxX;
        target->dirtyY1 = maxY;
    }
    else
    {
        target->dirtyX0 = std::min(target->dirtyX0, minX);
        target->dirtyY0 = std::min(target->dirtyY0, minY);
        target->dirtyX1 = std::max(target->dirtyX1, maxX);
        target->dirtyY1 = std::max(target->dirtyY1, maxY);
    }
    target->dirty = true;
    ++draws;

    if (state.prim.tme)
    {
        for (TextureSlot &cached : textures)
        {
            if (cached.live && colorWriteHitsTexture(target->fpsm, cached.key.psm) &&
                (overlapsTarget(cached.blocks, target->color) || rangesOverlap(cached.clut, target->color)))
                cached.live = false;
        }
    }
    return true;
}

bool GsGpuRaster::Draw(const GSPrimitiveBatch &batch, const Ops &ops)
{
    if (!m)
        return false;
    if (!m->submit(batch, ops))
    {
        ++m->rejects;
        return false;
    }
    return true;
}

bool GsGpuRaster::Clear(const GSContext &context, uint32_t rgba, const Ops &ops)
{
    if (!m || context.frame.fbw == 0u)
        return false;
    if (context.frame.psm != GS_PSM_CT32 && context.frame.psm != GS_PSM_CT24)
        return false;
    GSPrimitiveBatch batch{};
    batch.vertexCount = 2;
    batch.state.context = context;
    batch.state.context.test = 1ull << 17;
    // The scene clear is not a GS primitive, so the depth buffer would otherwise
    // keep the previous view and reject the frame after the camera moves.
    batch.state.context.zbuf.zmask = false;
    batch.state.prim.type = GS_PRIM_SPRITE;
    const int ofx = context.xyoffset.ofx >> 4;
    const int ofy = context.xyoffset.ofy >> 4;
    batch.vertices[0].x = static_cast<float>(context.scissor.x0 + ofx);
    batch.vertices[0].y = static_cast<float>(context.scissor.y0 + ofy);
    batch.vertices[1].x = static_cast<float>(context.scissor.x1 + 1 + ofx);
    batch.vertices[1].y = static_cast<float>(context.scissor.y1 + 1 + ofy);
    batch.vertices[1].r = static_cast<uint8_t>(rgba);
    batch.vertices[1].g = static_cast<uint8_t>(rgba >> 8);
    batch.vertices[1].b = static_cast<uint8_t>(rgba >> 16);
    batch.vertices[1].a = static_cast<uint8_t>(rgba >> 24);
    return Draw(batch, ops);
}

#else

void GsGpuRaster::InvalidateRange(uint32_t, uint32_t, const Ops &) {}
void GsGpuRaster::InvalidateTargets(uint32_t, uint32_t) {}
void GsGpuRaster::InvalidateTextures(uint32_t, uint32_t) {}

struct GsGpuRaster::Impl
{
};

std::unique_ptr<GsGpuRaster> GsGpuRaster::Create()
{
#if defined(PS2X_X11)
    const char *env = std::getenv("PS2X_GS_GPU");
    if (!(env && env[0] == '0'))
        return CreateVulkanGsRaster();
#endif
    return nullptr;
}

GsGpuRaster::GsGpuRaster() = default;

GsGpuRaster::GsGpuRaster(std::unique_ptr<Impl> impl)
    : m(std::move(impl))
{
}

GsGpuRaster::~GsGpuRaster() = default;

bool GsGpuRaster::PresentFrame(void *, uint32_t, uint32_t, uint32_t) { return false; }
void GsGpuRaster::SetPresentMerge(const PresentMerge &) {}
bool GsGpuRaster::Sync(const Ops &) { return false; }
void GsGpuRaster::InvalidateAll() {}
void GsGpuRaster::NoteClut(uint64_t) {}
bool GsGpuRaster::Draw(const GSPrimitiveBatch &, const Ops &) { return false; }
bool GsGpuRaster::Clear(const GSContext &, uint32_t, const Ops &) { return false; }

#endif

namespace
{
std::atomic<void *> g_hostWindow{nullptr};
std::atomic<GsGpuRaster *> g_published{nullptr};
std::atomic<bool> g_presented{false};
}

void GsGpuSetHostWindow(void *window) { g_hostWindow.store(window, std::memory_order_release); }
void *GsGpuHostWindow() { return g_hostWindow.load(std::memory_order_acquire); }
void GsGpuPublish(GsGpuRaster *raster) { g_published.store(raster, std::memory_order_release); }
void GsGpuUnpublish(GsGpuRaster *raster)
{
    GsGpuRaster *expected = raster;
    g_published.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
}
GsGpuRaster *GsGpuPublished() { return g_published.load(std::memory_order_acquire); }
void GsGpuNotePresented() { g_presented.store(true, std::memory_order_release); }
bool GsGpuPresented() { return g_presented.load(std::memory_order_acquire); }
bool GsGpuTakePresented() { return g_presented.exchange(false, std::memory_order_acq_rel); }

namespace
{
    std::atomic<bool> g_overlay{false};
    std::mutex g_snapshotMutex;
    std::vector<uint8_t> g_snapshot;
    uint32_t g_snapshotWidth = 0;
    uint32_t g_snapshotHeight = 0;
    bool g_snapshotFresh = false;
}

void GsGpuSetOverlay(bool active) { g_overlay.store(active, std::memory_order_release); }
bool GsGpuOverlayActive() { return g_overlay.load(std::memory_order_acquire); }

void GsGpuPostSnapshot(const uint8_t *rgba, uint32_t width, uint32_t height)
{
    std::lock_guard<std::mutex> lock(g_snapshotMutex);
    g_snapshot.assign(rgba, rgba + static_cast<size_t>(width) * height * 4u);
    g_snapshotWidth = width;
    g_snapshotHeight = height;
    g_snapshotFresh = true;
}

bool GsGpuTakeSnapshot(std::vector<uint8_t> &rgba, uint32_t &width, uint32_t &height)
{
    std::lock_guard<std::mutex> lock(g_snapshotMutex);
    if (!g_snapshotFresh)
        return false;
    rgba = g_snapshot;
    width = g_snapshotWidth;
    height = g_snapshotHeight;
    g_snapshotFresh = false;
    return true;
}
