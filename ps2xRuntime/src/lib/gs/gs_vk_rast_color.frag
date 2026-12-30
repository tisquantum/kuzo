#version 450
#extension GL_ARB_fragment_shader_interlock : enable
#extension GL_GOOGLE_include_directive : enable
layout(pixel_interlock_ordered) in;
#ifdef GS_EARLY
layout(early_fragment_tests) in;
#endif
struct GsCb {
    vec4 pos0, pos1, pos2;
    vec4 col0, col1, col2;
    vec4 stq0, stq1, stq2;
    vec4 zf0, zf1, zf2;
    uvec4 box;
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
    uint tail[36];
};
layout(std430, set = 0, binding = 0) readonly buffer GsPrims { GsCb prims[]; };
#define GS prims[vPrim]
#define targetW GS.targetW
#define targetH GS.targetH
#define texW GS.texW
#define texH GS.texH
#define wrapU GS.wrapU
#define wrapV GS.wrapV
#define minU GS.minU
#define maxU GS.maxU
#define minV GS.minV
#define maxV GS.maxV
#define tfx GS.tfx
#define tcc GS.tcc
#define abe GS.abe
#define pabe GS.pabe
#define fge GS.fge
#define fba GS.fba
#define asel GS.asel
#define bsel GS.bsel
#define csel GS.csel
#define dsel GS.dsel
#define fix GS.fix
#define ztest GS.ztest
#define zwrite GS.zwrite
#define ate GS.ate
#define atst GS.atst
#define aref GS.aref
#define afail GS.afail
#define date GS.date
#define datm GS.datm
#define bilinear GS.bilinear
#define fst GS.fst
#define ct24 GS.ct24
#define fbmsk GS.fbmsk
#define fogR GS.fogR
#define fogG GS.fogG
#define fogB GS.fogB
#define tme GS.tme
// Internal resolution: gl_FragCoord is in target pixels times this.
#define gsScale max(GS.tail[0], 1u)
// coherent: the interlock orders overlapping fragments, but without it a
// store from one invocation need not be visible to the next one's load
// (different SM caches), which left random stale colour/depth pixels.
layout(set = 0, binding = 1, rg32ui) coherent uniform uimage2D gTarget;
layout(set = 0, binding = 2) uniform usampler2D gTex;
layout(location = 0) noperspective in vec4 vColor;
layout(location = 1) noperspective in vec4 vStq;
layout(location = 2) noperspective in vec2 vZf;
layout(location = 3) flat in uint vPrim;
layout(location = 0) out vec4 outColor;

int wrapCoord(int c, int size, uint mode, uint rmin, uint rmax) {
    if (mode == 0u) return int(uint(c) & uint(size - 1));
    if (mode == 1u) return clamp(c, 0, size - 1);
    if (mode == 2u) return clamp(c, int(rmin), int(rmax));
    return int((uint(c) & rmin) | rmax);
}

uvec4 loadTexel(int u, int v) {
    u = wrapCoord(u, int(texW), wrapU, minU, maxU);
    v = wrapCoord(v, int(texH), wrapV, minV, maxV);
    if (u < 0 || v < 0 || u >= int(texW) || v >= int(texH))
        return uvec4(255, 0, 255, 255);
    return texelFetch(gTex, ivec2(u, v), 0);
}

uint channelLerp(uint c00, uint c10, uint c01, uint c11, float fx, float fy) {
    float top = float(c00) + (float(c10) - float(c00)) * fx;
    float bottom = float(c01) + (float(c11) - float(c01)) * fx;
    return uint(clamp(int(top + (bottom - top) * fy + 0.5), 0, 255));
}

uvec4 sampleTex(float su, float sv) {
    if (bilinear == 0u)
        return loadTexel(int(su), int(sv));
    float sampleU = su - 0.5;
    float sampleV = sv - 0.5;
    int u0 = int(floor(sampleU));
    int v0 = int(floor(sampleV));
    float fx = sampleU - float(u0);
    float fy = sampleV - float(v0);
    uvec4 c00 = loadTexel(u0, v0);
    uvec4 c10 = loadTexel(u0 + 1, v0);
    uvec4 c01 = loadTexel(u0, v0 + 1);
    uvec4 c11 = loadTexel(u0 + 1, v0 + 1);
    return uvec4(
        channelLerp(c00.x, c10.x, c01.x, c11.x, fx, fy),
        channelLerp(c00.y, c10.y, c01.y, c11.y, fx, fy),
        channelLerp(c00.z, c10.z, c01.z, c11.z, fx, fy),
        channelLerp(c00.w, c10.w, c01.w, c11.w, fx, fy));
}

#include "gs_vk_bump.glsl"

bool alphaPass(uint a) {
    if (ate == 0u) return true;
    if (atst == 0u) return false;
    if (atst == 1u) return true;
    if (atst == 2u) return a < aref;
    if (atst == 3u) return a <= aref;
    if (atst == 4u) return a == aref;
    if (atst == 5u) return a >= aref;
    if (atst == 6u) return a > aref;
    return a != aref;
}

void main() {
    ivec2 xy = ivec2(gl_FragCoord.xy);
    bool inside = uint(xy.x) < targetW * gsScale && uint(xy.y) < targetH * gsScale;
    uint r = uint(clamp(int(vColor.x + 0.5), 0, 255));
    uint g = uint(clamp(int(vColor.y + 0.5), 0, 255));
    uint b = uint(clamp(int(vColor.z + 0.5), 0, 255));
    uint a = uint(clamp(int(vColor.w + 0.5), 0, 255));
    if (tme != 0u) {
        float su = vStq.x;
        float sv = vStq.y;
        if (fst == 0u) {
            float qq = abs(vStq.z) > 1.0e-8 ? vStq.z : 1.0;
            su = su * (1.0 / qq) * float(texW);
            sv = sv * (1.0 / qq) * float(texH);
        }
        uvec4 texel = sampleTex(su, sv);
        uint tr = texel.x;
        uint tg = texel.y;
        uint tb = texel.z;
        // tcc above 1: alpha from TEXA, see gs_vk_rast.frag.
        uint ta = tcc > 1u ? ((tcc & 0x10000u) != 0u && (tr | tg | tb) == 0u ? 0u : (tcc >> 8) & 255u)
                           : tcc != 0u ? texel.w : a;
        if (GS.tail[1] != 0u) {
            vec2 uv = vec2(su, sv);
            float shade = bumpShade(uv, dFdx(uv), dFdy(uv), texel);
            tr = uint(clamp(float(tr) * shade + 0.5, 0.0, 255.0));
            tg = uint(clamp(float(tg) * shade + 0.5, 0.0, 255.0));
            tb = uint(clamp(float(tb) * shade + 0.5, 0.0, 255.0));
        }
        if (tfx == 0u) {
            r = min(255u, (tr * r) >> 7);
            g = min(255u, (tg * g) >> 7);
            b = min(255u, (tb * b) >> 7);
            a = tcc != 0u ? min(255u, (ta * a) >> 7) : a;
        } else if (tfx == 1u) {
            r = tr; g = tg; b = tb; a = ta;
        } else if (tfx == 2u) {
            r = min(255u, ((tr * r) >> 7) + a);
            g = min(255u, ((tg * g) >> 7) + a);
            b = min(255u, ((tb * b) >> 7) + a);
            a = tcc != 0u ? min(255u, ta + a) : a;
        } else {
            r = min(255u, ((tr * r) >> 7) + a);
            g = min(255u, ((tg * g) >> 7) + a);
            b = min(255u, ((tb * b) >> 7) + a);
            a = tcc != 0u ? ta : a;
        }
    }
    if (fge != 0u) {
        uint fog = uint(clamp(int(vZf.y + 0.5), 0, 255));
        uint inv = 255u - fog;
        r = ((fog * r) >> 8) + ((inv * fogR) >> 8);
        g = ((fog * g) >> 8) + ((inv * fogG) >> 8);
        b = ((fog * b) >> 8) + ((inv * fogB) >> 8);
    }
    if (fba != 0u)
        a |= 128u;
    bool pass = inside && alphaPass(a);
    uint z = uint(clamp(vZf.x + 0.5, 0.0, 16777215.0));
    beginInvocationInterlockARB();
    uvec4 dest = inside ? imageLoad(gTarget, xy) : uvec4(0);
#ifndef GS_EARLY
    const bool depthFail = ztest == 2u && z < dest.y || ztest == 3u && z <= dest.y;
    if (ztest == 0u || depthFail)
        pass = false;
#endif
    if (pass) {
        dest.x = r | (g << 8) | (b << 16) | (a << 24);
        if (zwrite != 0u)
            dest.y = z;
        imageStore(gTarget, xy, dest);
    }
    endInvocationInterlockARB();
    if (!pass)
        discard;
    outColor = vec4(float(r), float(g), float(b), float(a)) / 255.0;
}
