// Native replacements for hot VU1 microprograms (HLE).
//
// Mark of Kri draws its world strips with one VU1 program. Every entry ends up
// at 0x48 (MSCNT resumes at the "B 0x48" each path stops in front of). The
// control qword at TOP picks a path: ST scrolling (0x17e8) first, then the
// clipping path (0x48) or the unclipped two-vertex path (0x12e0), each with a
// fog variant (0x360, 0x14c8) that writes a distance term into the alpha. Each
// projects the vertices, builds a GIF packet of STQ / RGBA / XYZ qwords next
// to the input and kicks it. About half of all VU1 time went there. The C++
// below does the same work with the interpreter's arithmetic (normalized
// operands, round-toward-zero MXCSR set by run()), writes the same bytes and
// kicks the same packets. A triangle that needs clipping runs the real program.
//
// PS2X_VU1_HLE=0 turns it off. PS2X_VU1_HLE_VERIFY=1 computes the output, runs
// the real program and compares the bytes it wrote.

#include "runtime/ps2_vu1.h"
#include "runtime/ps2_memory.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <emmintrin.h>
#include <limits>
#include <utility>

namespace
{
    constexpr uint32_t kWorldLoop = 0x48u;
    constexpr uint32_t kWorldCodeBytes = 0x1898u - kWorldLoop; // through the ST scroll routine
    constexpr uint32_t kWorldCodeHash = 0xfba2b7d5u;
    // TPC after each path's E bit; all of them hold "B 0x48".
    constexpr uint32_t kWorldEnd = 0x298u;
    constexpr uint32_t kWorldFogEnd = 0x5b0u;
    constexpr uint32_t kWorldFastFogEnd = 0x16a8u;
    constexpr uint32_t kFogQword = 917u;        // fog (w threshold, scale, bias)
    constexpr uint32_t kQwords = 1024u;         // VU1 data memory
    constexpr uint32_t kMaxVertices = 77u;      // the output sits 234 qwords on

    uint32_t fnv1a(const uint8_t *data, uint32_t size)
    {
        uint32_t hash = 2166136261u;
        for (uint32_t i = 0; i < size; ++i)
            hash = (hash ^ data[i]) * 16777619u;
        return hash;
    }

    // The interpreter clamps every operand and result (exponent 255 to the
    // largest float, denormals to zero). Under run()'s MXCSR (round toward
    // zero, FTZ, DAZ) sums and products of finite floats are never infinite,
    // NaN or denormal, so only values read from outside need the clamp.
    __m128 clampInput(__m128 v)
    {
        const __m128i exponent = _mm_set1_epi32(0x7F800000);
        const __m128i sign = _mm_set1_epi32(static_cast<int>(0x80000000u));
        const __m128i bits = _mm_castps_si128(v);
        const __m128i exp = _mm_and_si128(bits, exponent);
        const __m128i zero = _mm_cmpeq_epi32(exp, _mm_setzero_si128());
        const __m128i huge = _mm_cmpeq_epi32(exp, exponent);
        const __m128i special = _mm_or_si128(zero, huge);
        const __m128i fixed = _mm_or_si128(_mm_and_si128(bits, sign), _mm_and_si128(huge, _mm_set1_epi32(0x7F7FFFFF)));
        return _mm_castsi128_ps(_mm_or_si128(_mm_andnot_si128(special, bits), _mm_and_si128(special, fixed)));
    }

    // FTOI: truncates and saturates.
    __m128i vuFtoi(__m128 v)
    {
        const __m128 high = _mm_cmpge_ps(v, _mm_set1_ps(2147483648.0f));
        return _mm_xor_si128(_mm_cvttps_epi32(v), _mm_castps_si128(high));
    }

    __m128 loadPs(const uint8_t *data)
    {
        return _mm_loadu_ps(reinterpret_cast<const float *>(data));
    }

    template <int I>
    __m128 splat(__m128 v)
    {
        return _mm_shuffle_ps(v, v, _MM_SHUFFLE(I, I, I, I));
    }

    bool hleEnabled()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_VU1_HLE");
            return !(value && value[0] == '0');
        }();
        return enabled;
    }

    bool hleVerify()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_VU1_HLE_VERIFY");
            return value && value[0] == '1';
        }();
        return enabled;
    }

    struct HleStats
    {
        std::atomic<uint64_t> native{0}, clipped{0}, size{0};
        std::atomic<uint64_t> checked{0}, mismatched{0};
    };
    HleStats g_hleStats;

    const uint8_t *qword(const uint8_t *data, uint32_t index)
    {
        return data + (index & (kQwords - 1u)) * 16u;
    }

    int32_t lowHalf(const uint8_t *data, uint32_t index, uint32_t lane)
    {
        int32_t word = 0;
        std::memcpy(&word, qword(data, index) + lane * 4u, 4u);
        return static_cast<int16_t>(word & 0xFFFF);
    }
}

// Result of the world program for one strip: the qwords it stores from the
// output address on, the ST values it scrolls in place, the packets it kicks
// and where its E bit leaves TPC.
struct VuWorldStrip
{
    uint32_t out = 0u;
    uint32_t qwords = 0u;    // compared by PS2X_VU1_HLE_VERIFY (the GIF packet)
    uint32_t written = 0u;   // stored (the fast path's odd tail vertex included)
    bool prefix = false;
    uint32_t endPc = 0u;
    uint32_t scrollAt = 0u;  // first ST qword, when scrolled
    uint32_t scrolled = 0u;
    std::array<uint32_t, 4u * (1u + 3u * (kMaxVertices + 1u))> words{};
    std::array<float, 2u * kMaxVertices> st{};
};

bool VU1Interpreter::computeWorldStrip(const uint8_t *vuData, VuWorldStrip &strip, uint32_t &reason) const
{
    const uint32_t top = m_state.top & (kQwords - 1u);
    const int32_t control = lowHalf(vuData, top, 3u);
    const bool fast = lowHalf(vuData, top, 0u) != 0; // 0x12e0: no clipping
    const bool fog = (control & 1) != 0;
    // The unfogged fast path does two vertices a loop; its fog variant one.
    const bool paired = fast && !fog;
    strip.prefix = lowHalf(vuData, top, 1u) == 0;

    const uint32_t header = top + 1u;
    const uint32_t count = static_cast<uint32_t>(lowHalf(vuData, header, 0u)) & 0x7FFFu;
    if (count == 0u || count > kMaxVertices)
    {
        reason = 5u;
        return false;
    }
    const uint32_t positions = header + 1u;
    const uint32_t colors = positions + count;
    const uint32_t sts = colors + count;
    const uint32_t out = header + 234u;

    // Control w bit 1: BAL 0x17e8 adds the xy at TOP+428 to every ST first.
    strip.scrolled = 0u;
    if ((control & 2) != 0)
    {
        const __m128 offset = clampInput(loadPs(qword(vuData, top + 428u)));
        for (uint32_t i = 0; i < count; ++i)
        {
            const __m128 st = _mm_add_ps(clampInput(loadPs(qword(vuData, sts + i))), offset);
            _mm_storel_pi(reinterpret_cast<__m64 *>(&strip.st[2u * i]), st);
        }
        strip.scrollAt = sts;
        strip.scrolled = count;
    }
    alignas(16) float fogTerm[4];
    _mm_store_ps(fogTerm, clampInput(loadPs(qword(vuData, kFogQword))));

    __m128 screen[4], clip[4];
    for (int row = 0; row < 4; ++row)
    {
        screen[row] = clampInput(_mm_loadu_ps(m_state.vf[1 + row]));
        clip[row] = clampInput(_mm_loadu_ps(m_state.vf[13 + row]));
    }
    // One FMAC per row, as the program orders them (each step rounds). The
    // paired fast loop starts from w, then x, y, z; the others add w (vf0w = 1)
    // last.
    const auto transformXyzw = [](const __m128 m[4], __m128 p)
    {
        __m128 acc = _mm_mul_ps(m[0], splat<0>(p));
        acc = _mm_add_ps(acc, _mm_mul_ps(m[1], splat<1>(p)));
        acc = _mm_add_ps(acc, _mm_mul_ps(m[2], splat<2>(p)));
        return _mm_add_ps(acc, m[3]);
    };
    const auto transformWxyz = [](const __m128 m[4], __m128 p)
    {
        __m128 acc = _mm_add_ps(m[3], _mm_mul_ps(m[0], splat<0>(p)));
        acc = _mm_add_ps(acc, _mm_mul_ps(m[1], splat<1>(p)));
        return _mm_add_ps(acc, _mm_mul_ps(m[2], splat<2>(p)));
    };
    // CLIP with FCAND mask 0x2f: x and y against +-w, z against -w only.
    const auto outside = [](__m128 v)
    {
        const __m128i bits = _mm_castps_si128(v);
        const __m128i w = _mm_shuffle_epi32(bits, _MM_SHUFFLE(3, 3, 3, 3));
        const __m128i magnitude = _mm_and_si128(w, _mm_set1_epi32(0x7FFFFFFF));
        const __m128i tiny = _mm_cmpeq_epi32(_mm_and_si128(w, _mm_set1_epi32(0x7F800000)), _mm_setzero_si128());
        const __m128i limit = _mm_or_si128(_mm_andnot_si128(tiny, magnitude), _mm_and_si128(tiny, _mm_set1_epi32(0x007FFFFF)));
        const __m128i flipped = _mm_xor_si128(bits, _mm_set1_epi32(static_cast<int>(0x80000000u)));
        const int above = _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(bits, limit)));
        const int below = _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(flipped, limit)));
        return ((above & 3) | (below & 7)) != 0;
    };
    const __m128 one = _mm_set1_ps(1.0f);
    const __m128 sixteen = _mm_set1_ps(16.0f);
    const __m128 maskXy = _mm_castsi128_ps(_mm_setr_epi32(-1, -1, 0, 0));
    const __m128 maskXyz = _mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0));
    const __m128 oneZ = _mm_setr_ps(0.0f, 0.0f, 1.0f, 0.0f);

    strip.out = out;
    strip.qwords = 1u + 3u * count;
    strip.endPc = paired ? kWorldLoop : fast ? kWorldFastFogEnd : fog ? kWorldFogEnd : kWorldEnd;
    std::memcpy(&strip.words[0], qword(vuData, header), 16u);

    // The fast loop runs in pairs, so an odd strip computes one vertex more
    // (from whatever follows the positions) and stores it past the packet.
    const uint32_t computed = paired ? (count + 1u) & ~1u : count;
    strip.written = 1u + 3u * computed;
    int32_t history[3] = {-2, -2, -2};
    for (uint32_t i = 0; i < computed; ++i)
    {
        const __m128 p = clampInput(loadPs(qword(vuData, positions + i)));
        const bool stripBreak = (lowHalf(vuData, positions + i, 0u) & 1) != 0;

        const __m128 projected = paired ? transformWxyz(screen, p) : transformXyzw(screen, p);
        if (!fast)
        {
            history[0] = history[1];
            history[1] = history[2];
            history[2] = outside(transformXyzw(clip, p)) ? 1 : 0;
            if (!stripBreak && history[0] + history[1] + history[2] > 0)
            {
                reason = 4u; // the real program clips this triangle
                return false;
            }
        }
        // DIV Q, vf0w, vfNw: a zero divisor gives the largest float.
        const __m128 w = splat<3>(projected);
        const __m128 isZero = _mm_cmpeq_ps(w, _mm_setzero_ps());
        const __m128 signedMax = _mm_or_ps(_mm_and_ps(w, _mm_set1_ps(-0.0f)), _mm_set1_ps(std::numeric_limits<float>::max()));
        const __m128 q = _mm_or_ps(_mm_andnot_ps(isZero, _mm_div_ps(one, w)), _mm_and_ps(isZero, signedMax));

        uint32_t *dst = &strip.words[4u * (1u + 3u * i)];
        // MULq.xyz: w keeps what the register held before the program (vf28
        // on the plain path; vf23 / vf8 for the fast path's even / odd vertex).
        const uint32_t stqReg = !paired ? 28u : ((i & 1u) == 0u ? 23u : 8u);
        const __m128 st = i < strip.scrolled
                              ? _mm_loadl_pi(_mm_setzero_ps(), reinterpret_cast<const __m64 *>(&strip.st[2u * i]))
                              : clampInput(loadPs(qword(vuData, sts + i)));
        const __m128 stq = _mm_mul_ps(_mm_or_ps(_mm_and_ps(st, maskXy), oneZ), q);
        _mm_storeu_ps(reinterpret_cast<float *>(dst),
                      _mm_or_ps(_mm_and_ps(maskXyz, stq), _mm_andnot_ps(maskXyz, _mm_loadu_ps(m_state.vf[stqReg]))));

        __m128i rgba = _mm_loadu_si128(reinterpret_cast<const __m128i *>(qword(vuData, colors + i)));
        if (fast && fog)
        {
            // ITOF0.xyz then FTOI0.xyz on the color.
            const __m128i xyzMask = _mm_castps_si128(maskXyz);
            rgba = _mm_or_si128(_mm_and_si128(xyzMask, vuFtoi(_mm_cvtepi32_ps(rgba))), _mm_andnot_si128(xyzMask, rgba));
        }
        _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + 4), rgba);
        if (fog)
        {
            // From w + 1 (an ADD with vf0): alpha = FTOI0(max(w1 * scale + bias, 0)),
            // unless the SUB.w against the threshold sets S (the clipping path
            // compares w + 1, the fast path w).
            const __m128 w1 = _mm_add_ss(w, one);
            const __m128 distance = _mm_sub_ss(fast ? w : w1, _mm_set_ss(fogTerm[3]));
            if ((_mm_movemask_ps(distance) & 1) == 0)
            {
                const __m128 term = _mm_add_ss(_mm_mul_ss(w1, _mm_set_ss(fogTerm[0])), _mm_set_ss(fogTerm[1]));
                dst[7] = _mm_cvtss_f32(term) > 0.0f ? static_cast<uint32_t>(_mm_cvtsi128_si32(vuFtoi(term))) : 0u;
            }
        }

        _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + 8), vuFtoi(_mm_mul_ps(_mm_mul_ps(projected, q), sixteen)));
        if (fast)
            dst[11] = stripBreak ? 0x8000u : 0u; // ISW.w on every vertex
        else if (stripBreak)
            dst[11] = 0x8000u; // ISW.w vi14: ADC, the triangle ending here is not drawn
    }
    return true;
}

// ---------------------------------------------------------------------------
// Characters. Four entries (0x138 two bones, 0x178 / 0x208 up to four, 0x298
// one) skin the vertices in place and share one loop: 0x3a0 lights, fogs and
// clips, 0x650 draws them in one colour (shadows and the like). Two thirds of
// the VU1 time of a fight. The C++ keeps the program's order of operations and
// leaves the registers and scratch memory as it does: later programs read
// some of them (matrices, the last three screen positions, clip flags).
namespace
{
    constexpr uint32_t kCharCode = 0x138u;
    constexpr uint32_t kCharCodeBytes = 0x1380u - kCharCode;
    constexpr uint64_t kCharCodeHash = 0x321440eadf2f2232ull;
    constexpr uint32_t kCharMaxVertices = 50u; // the input arrays are 50 apart
    constexpr uint32_t kCharOut = 259u;

    uint64_t hashWords(const uint8_t *data, uint32_t size)
    {
        uint64_t hash = 0xCBF29CE484222325ull;
        for (uint32_t i = 0; i + 8u <= size; i += 8u)
        {
            uint64_t word = 0u;
            std::memcpy(&word, data + i, 8u);
            hash = (hash ^ word) * 0x100000001B3ull;
            hash ^= hash >> 29;
        }
        return hash;
    }

    struct CharMatrix
    {
        __m128 c[4];
    };

    __m128 loadRaw(const uint8_t *data, uint32_t index)
    {
        return loadPs(data + (index & (kQwords - 1u)) * 16u);
    }

    void storeRaw(uint8_t *data, uint32_t index, __m128 v)
    {
        _mm_storeu_ps(reinterpret_cast<float *>(data + (index & (kQwords - 1u)) * 16u), v);
    }

    int32_t halfOf(__m128 v, int lane)
    {
        alignas(16) int32_t words[4];
        _mm_store_si128(reinterpret_cast<__m128i *>(words), _mm_castps_si128(v));
        return static_cast<int16_t>(words[lane] & 0xFFFF);
    }

    // xyz of a, w of b
    __m128 xyzOf(__m128 a, __m128 b)
    {
        const __m128 mask = _mm_castsi128_ps(_mm_set_epi32(0, -1, -1, -1));
        return _mm_or_ps(_mm_and_ps(mask, a), _mm_andnot_ps(mask, b));
    }

    CharMatrix boneAt(const uint8_t *data, int32_t index)
    {
        CharMatrix m;
        for (uint32_t i = 0; i < 4u; ++i)
            m.c[i] = clampInput(loadRaw(data, 848u + static_cast<uint32_t>(index) + i));
        return m;
    }

    CharMatrix registers(const VU1State &s, uint32_t first)
    {
        CharMatrix m;
        for (uint32_t i = 0; i < 4u; ++i)
            m.c[i] = clampInput(_mm_loadu_ps(s.vf[first + i]));
        return m;
    }

    // MULAx, MADDAy, MADDAz[, MADDw vf0w]
    inline __m128 rotate(const CharMatrix &m, __m128 v)
    {
        return _mm_add_ps(_mm_add_ps(_mm_mul_ps(m.c[0], splat<0>(v)), _mm_mul_ps(m.c[1], splat<1>(v))),
                          _mm_mul_ps(m.c[2], splat<2>(v)));
    }
    inline __m128 transform(const CharMatrix &m, __m128 v)
    {
        return _mm_add_ps(rotate(m, v), m.c[3]);
    }

    void setVf(VU1State &s, uint32_t reg, __m128 v)
    {
        _mm_storeu_ps(s.vf[reg], v);
    }
    void setVfXyz(VU1State &s, uint32_t reg, __m128 v)
    {
        setVf(s, reg, xyzOf(v, _mm_loadu_ps(s.vf[reg])));
    }

    const __m128 kUnitW = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);

    // 0x8d0: every vertex names its bones; 255 ends the list.
    void skinPerVertex(VU1State &s, uint8_t *data, uint32_t top, uint32_t count)
    {
        for (uint32_t i = 0; i < 4u; ++i)
            storeRaw(data, 977u + i, _mm_loadu_ps(s.vf[28u + i]));
        int32_t bones[4]{};
        __m128 position{}, normal{}, weights{}, point{}, sum{}, sumNormal{};
        for (uint32_t v = 0; v < count; ++v)
        {
            const __m128 list = loadRaw(data, top + 153u + v);
            for (int b = 0; b < 4; ++b)
                bones[b] = halfOf(list, b);
            position = loadRaw(data, top + 3u + v);
            weights = loadRaw(data, top + 203u + v);
            normal = loadRaw(data, top + 53u + v);
            const __m128 p = clampInput(position), n = clampInput(normal), w = clampInput(weights);
            CharMatrix m = boneAt(data, bones[0]);
            point = transform(m, p);
            sum = _mm_mul_ps(point, splat<0>(w));
            sumNormal = _mm_mul_ps(rotate(m, n), splat<0>(w));
            if (bones[1] != 255)
            {
                m = boneAt(data, bones[1]);
                point = transform(m, p);
                sum = _mm_add_ps(_mm_mul_ps(point, splat<1>(w)), sum);
                sumNormal = _mm_add_ps(_mm_mul_ps(rotate(m, n), splat<1>(w)), sumNormal);
                if (bones[2] != 255)
                {
                    m = boneAt(data, bones[2]);
                    point = transform(m, p);
                    sum = _mm_add_ps(_mm_mul_ps(point, splat<2>(w)), sum);
                    sumNormal = _mm_add_ps(_mm_mul_ps(rotate(m, n), splat<2>(w)), sumNormal);
                    if (bones[3] != 255)
                    {
                        m = boneAt(data, bones[3]);
                        point = transform(m, p);
                        sum = _mm_add_ps(_mm_mul_ps(point, splat<3>(w)), sum);
                        sumNormal = _mm_add_ps(_mm_mul_ps(rotate(m, n), splat<3>(w)), sumNormal);
                    }
                }
            }
            sumNormal = xyzOf(sumNormal, kUnitW);
            storeRaw(data, top + 3u + v, sum);
            storeRaw(data, top + 53u + v, sumNormal);
        }
        // vf24-27: the third bone once the second was used, else the first.
        const int32_t held = bones[1] != 255 ? bones[2] : bones[0];
        // The LQs beside the second bone's maths load the third even when the
        // list ends there.
        for (uint32_t i = 0; i < 4u; ++i)
            setVf(s, 24u + i, loadRaw(data, 848u + static_cast<uint32_t>(held) + i));
        if (bones[1] == 255)
            setVf(s, 24u, loadRaw(data, 848u + static_cast<uint32_t>(bones[2])));
        setVf(s, 13u, sum);
        setVf(s, 18u, sumNormal);
        setVfXyz(s, 20u, normal);
        setVf(s, 21u, point);
        setVf(s, 22u, weights);
        setVfXyz(s, 23u, position);
        for (int b = 0; b < 4; ++b)
            s.vi[10 + b] = bones[b];
        s.vi[7] = 255;
        for (uint32_t i = 0; i < 4u; ++i)
            setVf(s, 28u + i, loadRaw(data, 977u + i));
        setVf(s, 5u, loadRaw(data, 840u));
    }

    // 0xc38 (four bones), 0x11e8 (two), 0xf68 (four, no normals): the first
    // vertex names the bones for all; zero weights are skipped.
    template <int Bones, bool Normals>
    void skinShared(VU1State &s, uint8_t *data, uint32_t top, uint32_t count)
    {
        for (uint32_t i = 0; i < 4u; ++i)
            storeRaw(data, 977u + i, _mm_loadu_ps(s.vf[28u + i]));
        if (Bones == 4)
        {
            for (uint32_t i = 0; i < 4u; ++i)
                storeRaw(data, 981u + i, _mm_loadu_ps(s.vf[1u + i]));
            for (uint32_t i = 0; i < 4u; ++i)
                storeRaw(data, 985u + i, _mm_loadu_ps(s.vf[9u + i]));
        }
        const __m128 list = loadRaw(data, top + 153u);
        CharMatrix m[4];
        for (int b = 0; b < Bones; ++b)
        {
            s.vi[10 + b] = halfOf(list, b);
            m[b] = boneAt(data, s.vi[10 + b]);
        }
        for (uint32_t i = 0; i < 4u; ++i)
            setVf(s, 24u + i, loadRaw(data, 848u + static_cast<uint32_t>(s.vi[10]) + i));
        __m128 position{}, normal{}, weights{}, point{}, sum{}, sumNormal{}, third{};
        for (uint32_t v = 0; v < count; ++v)
        {
            position = loadRaw(data, top + 3u + v);
            weights = loadRaw(data, top + 203u + v);
            const __m128 p = clampInput(position), w = clampInput(weights);
            __m128 n{};
            if (Normals)
            {
                normal = loadRaw(data, top + 53u + v);
                n = clampInput(normal);
            }
            sum = _mm_setzero_ps();
            sumNormal = _mm_setzero_ps();
            const __m128i zeroHalf = _mm_cmpeq_epi32(_mm_slli_epi32(_mm_castps_si128(weights), 16), _mm_setzero_si128());
            const int skip = _mm_movemask_ps(_mm_castsi128_ps(zeroHalf));
            if (Normals || (skip & 1) == 0 || (skip & 2) != 0)
                point = transform(m[0], p);
            if ((skip & 1) == 0)
            {
                sum = _mm_mul_ps(point, splat<0>(w));
                if (Normals)
                    sumNormal = _mm_mul_ps(rotate(m[0], n), splat<0>(w));
            }
            if ((skip & 2) == 0 || !Normals)
            {
                point = transform(m[1], p);
                if ((skip & 2) == 0)
                {
                    sum = _mm_add_ps(_mm_mul_ps(point, splat<1>(w)), sum);
                    if (Normals)
                        sumNormal = _mm_add_ps(_mm_mul_ps(rotate(m[1], n), splat<1>(w)), sumNormal);
                }
            }
            if (Bones == 4)
            {
                if ((skip & 4) == 0 || !Normals)
                {
                    third = transform(m[2], p);
                    if (Normals)
                        point = third;
                    if ((skip & 4) == 0)
                    {
                        sum = _mm_add_ps(_mm_mul_ps(third, splat<2>(w)), sum);
                        if (Normals)
                            sumNormal = _mm_add_ps(_mm_mul_ps(rotate(m[2], n), splat<2>(w)), sumNormal);
                    }
                }
                if ((skip & 8) == 0)
                {
                    point = transform(m[3], p);
                    sum = _mm_add_ps(_mm_mul_ps(point, splat<3>(w)), sum);
                    if (Normals)
                        sumNormal = _mm_add_ps(_mm_mul_ps(rotate(m[3], n), splat<3>(w)), sumNormal);
                }
            }
            storeRaw(data, top + 3u + v, sum);
            if (Normals)
            {
                sumNormal = xyzOf(sumNormal, kUnitW);
                storeRaw(data, top + 53u + v, sumNormal);
            }
        }
        setVf(s, 13u, sum);
        if (Normals)
        {
            setVf(s, 18u, sumNormal);
            setVfXyz(s, 20u, normal);
        }
        else
            setVf(s, 6u, third);
        setVf(s, 21u, point);
        setVf(s, 22u, weights);
        setVfXyz(s, 23u, position);
        s.vi[4] = halfOf(weights, 2);
        s.vi[6] = halfOf(weights, Normals ? 3 : 1);
        if (Bones == 4)
            s.vi[7] = halfOf(weights, 3);
        for (uint32_t i = 0; i < 4u; ++i)
            setVf(s, 28u + i, loadRaw(data, 977u + i));
        if (Bones == 4)
        {
            for (uint32_t i = 0; i < 4u; ++i)
                setVf(s, 1u + i, loadRaw(data, 981u + i));
            for (uint32_t i = 0; i < 4u; ++i)
                setVf(s, 9u + i, loadRaw(data, 985u + i));
        }
        setVf(s, 5u, loadRaw(data, 840u));
    }

    // 0xb08: one bone per vertex, positions only.
    void skinRigidPerVertex(VU1State &s, uint8_t *data, uint32_t top, uint32_t count)
    {
        __m128 point{};
        int32_t bone = 0;
        for (uint32_t v = 0; v < count; ++v)
        {
            bone = lowHalf(data, (top + 153u + v) & (kQwords - 1u), 0u);
            point = transform(boneAt(data, bone), clampInput(loadRaw(data, top + 3u + v)));
            storeRaw(data, top + 3u + v, point);
        }
        for (uint32_t i = 0; i < 4u; ++i)
            setVf(s, 24u + i, loadRaw(data, 848u + static_cast<uint32_t>(bone) + i));
        s.vi[10] = lowHalf(data, (top + 153u + count) & (kQwords - 1u), 0u);
        setVf(s, 21u, point);
        setVfXyz(s, 23u, loadRaw(data, top + 3u + count));
        setVf(s, 5u, loadRaw(data, 840u));
    }

    // 0xb90: one bone for all.
    void skinRigid(VU1State &s, uint8_t *data, uint32_t top, uint32_t count)
    {
        s.vi[7] = lowHalf(data, (top + 153u) & (kQwords - 1u), 0u);
        const CharMatrix m = boneAt(data, s.vi[7]);
        __m128 position{}, normal{}, sumNormal{};
        for (uint32_t v = 0; v < count; ++v)
        {
            const __m128 p = clampInput(loadRaw(data, top + 3u + v));
            normal = loadRaw(data, top + 53u + v);
            position = _mm_add_ps(_mm_add_ps(_mm_add_ps(m.c[3], _mm_mul_ps(m.c[0], splat<0>(p))),
                                             _mm_mul_ps(m.c[1], splat<1>(p))),
                                  _mm_mul_ps(m.c[2], splat<2>(p)));
            sumNormal = xyzOf(rotate(m, clampInput(normal)), kUnitW);
            storeRaw(data, top + 3u + v, position);
            storeRaw(data, top + 53u + v, sumNormal);
        }
        for (uint32_t i = 0; i < 4u; ++i)
            setVf(s, 24u + i, loadRaw(data, 848u + static_cast<uint32_t>(s.vi[7]) + i));
        setVf(s, 13u, position);
        setVf(s, 18u, sumNormal);
        setVfXyz(s, 20u, normal);
        setVfXyz(s, 23u, loadRaw(data, top + 3u + count));
        s.vi[1] = s.vi[15];
    }

    __m128 divide(__m128 w)
    {
        // DIV Q, vf0w, w: one lane, x / 0 is the largest float.
        const __m128 one = _mm_set_ss(1.0f);
        const __m128 den = clampInput(w);
        if (_mm_cvtss_f32(den) == 0.0f)
            return _mm_set1_ps(std::signbit(_mm_cvtss_f32(den)) ? -std::numeric_limits<float>::max()
                                                               : std::numeric_limits<float>::max());
        const __m128 q = clampInput(_mm_div_ss(one, den));
        return splat<0>(q);
    }

    // 0x308-0x648: lit, fogged, clipped.
    void drawLit(VU1State &s, uint8_t *data, uint32_t top, uint32_t count)
    {
        const CharMatrix screen = registers(s, 1u);
        const CharMatrix light = registers(s, 5u);
        const CharMatrix tint = registers(s, 9u);
        const CharMatrix clipSpace = registers(s, 14u);
        storeRaw(data, top + kCharOut, loadRaw(data, top + 2u));
        const __m128 ambient = loadRaw(data, 976u);
        const __m128 colour = xyzOf(_mm_cvtepi32_ps(_mm_castps_si128(ambient)), ambient);
        const __m128 params = loadRaw(data, top);
        const __m128 rim = clampInput(params);
        const bool rimOn = halfOf(params, 2) != 0;
        int32_t cull = halfOf(_mm_loadu_ps(s.vf[9]), 3) & 1;
        if ((halfOf(params, 1) & 1) != 0)
            cull = 0;
        const __m128 white = _mm_set1_ps(255.0f);
        const __m128 absMask = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
        const __m128 signBits = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(0x80000000u)));
        __m128 older = loadRaw(data, 977u), old = loadRaw(data, 978u), last = loadRaw(data, 979u);
        uint32_t clip = s.clip;
        uint32_t special = 990u; // vertices with a colour of their own
        int32_t specialAt = 0;
        float parity = 1.0f;
        __m128 position{}, st{}, xyz{}, rgba{}, area{}, edge{}, eye{}, power{}, own = last;
        __m128 q{};
        uint32_t out = top + kCharOut + 1u;
        int32_t vi9 = 0;
        for (uint32_t v = 0; v < count; ++v)
        {
            const __m128 p = clampInput(loadRaw(data, top + 3u + v));
            const __m128 n = clampInput(loadRaw(data, top + 53u + v));
            const __m128 uv = clampInput(loadRaw(data, top + 103u + v));
            older = old;
            old = last;
            position = transform(screen, p);
            q = divide(splat<3>(position));
            eye = transform(clipSpace, p);
            // n.w counts here: MADDw with the normal's w.
            __m128 shade = _mm_add_ps(rotate(light, n), _mm_mul_ps(light.c[3], splat<3>(n)));
            // MAX with zero, on the bits
            shade = _mm_castsi128_ps(_mm_andnot_si128(_mm_srai_epi32(_mm_castps_si128(shade), 31), _mm_castps_si128(shade)));
            const __m128 c0 = clampInput(older), c1 = clampInput(old);
            edge = _mm_sub_ps(c1, c0);
            position = _mm_mul_ps(position, q);
            st = _mm_mul_ps(_mm_movelh_ps(uv, _mm_set_ps(0.0f, 0.0f, 0.0f, 1.0f)), q);
            // CLIPw: x, -x, y, -y, z, -z beyond |w|
            {
                const __m128i limit = _mm_castps_si128(_mm_and_ps(splat<3>(eye), absMask));
                const uint32_t over = static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(_mm_castps_si128(eye), limit))));
                const uint32_t under = static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(_mm_castps_si128(_mm_xor_ps(eye, signBits)), limit))));
                clip = ((clip << 6) | (over & 1u) | ((under & 1u) << 1) | ((over & 2u) << 1) | ((under & 2u) << 2) |
                        ((over & 4u) << 2) | ((under & 4u) << 3)) & 0xFFFFFFu;
            }
            xyz = _mm_castsi128_ps(vuFtoi(_mm_mul_ps(position, _mm_set1_ps(16.0f))));
            area = _mm_sub_ps(position, c1);
            if ((clip & 0x3FFFFu) != 0u)
                xyz = xyzOf(xyz, _mm_castsi128_ps(_mm_set1_epi32(-32768)));
            power = _mm_mul_ps(shade, shade);
            last = position;
            if (rimOn)
            {
                const __m128 scaled = _mm_mul_ps(shade, splat<3>(rim));
                power = _mm_mul_ps(power, power);
                power = _mm_mul_ps(power, power);
                power = _mm_mul_ps(power, splat<2>(rim));
                shade = xyzOf(_mm_add_ps(power, scaled), shade);
            }
            __m128 lit = _mm_add_ps(rotate(tint, shade), _mm_mul_ps(tint.c[3], splat<3>(shade)));
            // OPMULA / OPMSUB: this edge x the last one
            {
                const __m128 aYzx = _mm_shuffle_ps(area, area, _MM_SHUFFLE(3, 0, 2, 1));
                const __m128 aZxy = _mm_shuffle_ps(area, area, _MM_SHUFFLE(3, 1, 0, 2));
                const __m128 eYzx = _mm_shuffle_ps(edge, edge, _MM_SHUFFLE(3, 0, 2, 1));
                const __m128 eZxy = _mm_shuffle_ps(edge, edge, _MM_SHUFFLE(3, 1, 0, 2));
                area = _mm_sub_ps(_mm_mul_ps(aYzx, eZxy), _mm_mul_ps(eYzx, aZxy));
            }
            const int32_t left = static_cast<int32_t>(count - v);
            specialAt = lowHalf(data, special & (kQwords - 1u), 3u);
            // The loads beside the compare happen either way.
            own = loadRaw(data, special);
            lit = _mm_mul_ps(lit, clampInput(colour));
            if (specialAt == left)
            {
                ++special;
                lit = _mm_mul_ps(lit, clampInput(own));
            }
            // Backface: strips flip every vertex.
            alignas(16) float cross[4];
            _mm_store_ps(cross, area);
            cross[2] = _mm_cvtss_f32(_mm_mul_ss(_mm_set_ss(cross[2]), _mm_set_ss(parity)));
            area = _mm_load_ps(cross);
            lit = xyzOf(lit, shade);
            lit = _mm_min_ps(lit, white);
            vi9 = 32;
            if (v >= 2u && cull != 0)
            {
                parity = -parity;
                vi9 = 32767;
                if (std::signbit(cross[2]))
                {
                    vi9 = -32768;
                    xyz = xyzOf(xyz, _mm_castsi128_ps(_mm_set1_epi32(-32768)));
                }
            }
            rgba = _mm_castsi128_ps(vuFtoi(lit));
            storeRaw(data, out, st);
            storeRaw(data, out + 1u, xyzOf(rgba, colour));
            storeRaw(data, out + 2u, xyz);
            out += 3u;
        }
        storeRaw(data, 977u, older);
        storeRaw(data, 978u, old);
        storeRaw(data, 979u, last);
        setVf(s, 13u, xyzOf(area, _mm_set1_ps(-1.0f)));
        setVf(s, 18u, edge);
        setVf(s, 19u, colour);
        setVf(s, 20u, st);
        setVf(s, 21u, eye);
        setVf(s, 22u, params);
        setVf(s, 23u, xyzOf(power, _mm_set1_ps(parity)));
        setVf(s, 24u, position);
        setVf(s, 25u, xyz);
        setVf(s, 26u, xyzOf(own, old));
        setVf(s, 27u, rgba);
        _mm_store_ss(&s.q, q);
        s.i = 255.0f;
        s.clip = clip;
        s.vi[6] = cull;
        s.vi[10] = specialAt;
        s.vi[11] = static_cast<int32_t>(special);
        s.vi[12] = static_cast<int32_t>(count) - 3;
        s.vi[3] = static_cast<int32_t>(top + count);
        s.vi[4] = static_cast<int32_t>(out);
        s.pc = 0x650u;
    }

    // 0x650-0x798: one colour, no clipping.
    void drawFlat(VU1State &s, uint8_t *data, uint32_t top, uint32_t count)
    {
        const CharMatrix screen = registers(s, 1u);
        const __m128 ambient = loadRaw(data, 976u);
        __m128 colour = _mm_cvtepi32_ps(_mm_castps_si128(ambient));
        colour = _mm_mul_ps(_mm_add_ps(colour, colour), clampInput(_mm_loadu_ps(s.vf[12])));
        const __m128 rgba = xyzOf(_mm_castsi128_ps(vuFtoi(colour)), ambient);
        const __m128 tag = loadRaw(data, top + 2u);
        __m128 q{}, xyz{};
        uint32_t out = top + kCharOut + 1u;
        const __m128 one = _mm_set_ps(0.0f, 0.0f, 0.0f, 1.0f);
        for (uint32_t v = 0; v < count; ++v)
        {
            const __m128 position = transform(screen, clampInput(loadRaw(data, top + 3u + v)));
            q = divide(splat<3>(position));
            xyz = _mm_castsi128_ps(vuFtoi(_mm_mul_ps(_mm_mul_ps(position, q), _mm_set1_ps(16.0f))));
            storeRaw(data, out, _mm_movelh_ps(loadRaw(data, top + 103u + v), one));
            storeRaw(data, out + 1u, rgba);
            storeRaw(data, out + 2u, xyz);
            out += 3u;
        }
        // The loop reads one vertex ahead.
        const __m128 ahead = loadRaw(data, top + 3u + count);
        setVfXyz(s, 13u, ahead);
        setVf(s, 19u, rgba);
        setVf(s, 20u, _mm_movelh_ps(loadRaw(data, top + 103u + count), one));
        setVfXyz(s, 21u, colour);
        setVf(s, 24u, transform(screen, clampInput(ahead)));
        setVf(s, 25u, xyz);
        setVf(s, 27u, tag);
        storeRaw(data, top + kCharOut, tag);
        _mm_store_ss(&s.q, q);
        s.vi[3] = static_cast<int32_t>(top + count + 1u);
        s.vi[4] = static_cast<int32_t>(out);
        s.pc = 0x7a0u;
    }

    // Runs the character program at start; prefix says whether the packet in
    // front of the vertices is kicked too. False: not covered, nothing done.
    bool runCharacter(VU1State &s, uint8_t *data, uint32_t start, bool &prefix)
    {
        const uint32_t top = s.top & (kQwords - 1u);
        const uint32_t count = static_cast<uint32_t>(lowHalf(data, (top + 2u) & (kQwords - 1u), 0u)) & 0x7FFFu;
        if (count == 0u || count > kCharMaxVertices || top + kCharOut + 1u + 3u * count > 840u)
            return false;
        const int32_t mode = halfOf(_mm_loadu_ps(s.vf[9]), 3);
        const bool flat = (mode & 2) != 0;
        // No level tried so far draws this way, so the C++ for it has never been
        // compared with the real program: only PS2X_VU1_HLE_VERIFY runs it.
        if (flat && !hleVerify())
            return false;
        s.vi[5] = static_cast<int32_t>(top);
        s.vi[13] = 32767;
        s.vi[3] = static_cast<int32_t>(top + count);
        switch (start)
        {
        case 0x138u:
            s.vi[15] = 0x168 / 8;
            skinShared<2, true>(s, data, top, count);
            break;
        case 0x178u:
            s.vi[15] = (flat ? 0x1d8 : 0x1f8) / 8;
            flat ? skinShared<4, false>(s, data, top, count) : skinShared<4, true>(s, data, top, count);
            break;
        case 0x208u:
            s.vi[15] = (flat ? 0x268 : 0x288) / 8;
            flat ? skinRigidPerVertex(s, data, top, count) : skinPerVertex(s, data, top, count);
            break;
        default:
            s.vi[15] = 0x2c8 / 8;
            skinRigid(s, data, top, count);
            break;
        }
        flat ? drawFlat(s, data, top, count) : drawLit(s, data, top, count);
        s.vi[1] = lowHalf(data, top, 0u);
        s.vi[2] = 0;
        s.vi[9] = static_cast<int32_t>(top + kCharOut);
        prefix = s.vi[1] != 0;
        s.ebit = false;
        return true;
    }

    struct CharCheck
    {
        bool pending = false;
        uint32_t start = 0u;
        VU1State state{};
        std::array<uint8_t, kQwords * 16u> data{};
    };
    thread_local CharCheck t_charCheck;
    uint64_t g_charStarts[4]{};
    uint64_t g_charChecked[2]{}, g_charBadData = 0u, g_charBadState = 0u, g_charRun = 0u, g_charSkipped = 0u;

    void compareCharacter(const VU1State &real, const uint8_t *data)
    {
        const CharCheck &c = t_charCheck;
        if (real.pc != c.state.pc)
        {
            std::fprintf(stderr, "[vu1:char] start %03x ended at %04x, expected %04x\n", c.start, real.pc, c.state.pc);
            ++g_charBadState;
            return;
        }
        ++g_charChecked[c.state.pc == 0x7a0u];
        ++g_charStarts[c.start == 0x138u ? 0 : c.start == 0x178u ? 1 : c.start == 0x208u ? 2 : 3];
        const uint32_t top = real.top & (kQwords - 1u);
        if (std::memcmp(data, c.data.data(), c.data.size()) != 0)
        {
            if (++g_charBadData <= 30u)
            {
                for (uint32_t q = 0; q < kQwords; ++q)
                {
                    uint32_t a[4], b[4];
                    std::memcpy(a, data + q * 16u, 16u);
                    std::memcpy(b, c.data.data() + q * 16u, 16u);
                    if (std::memcmp(a, b, 16u) == 0)
                        continue;
                    std::fprintf(stderr, "[vu1:char] start %03x pc %03x top %u qword %u (top%+d): real %08x %08x %08x %08x ours %08x %08x %08x %08x\n",
                                 c.start, c.state.pc, top, q, static_cast<int>(q) - static_cast<int>(top), a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3]);
                    break;
                }
            }
        }
        bool bad = false;
        static uint64_t lines = 0u;
        for (uint32_t r = 1; r < 32u; ++r)
        {
            if (std::memcmp(real.vf[r], c.state.vf[r], 16u) == 0)
                continue;
            bad = true;
            uint32_t a[4], b[4];
            std::memcpy(a, real.vf[r], 16u);
            std::memcpy(b, c.state.vf[r], 16u);
            if (++lines <= 60u)
                std::fprintf(stderr, "[vu1:char] start %03x pc %03x vf%u: real %08x %08x %08x %08x ours %08x %08x %08x %08x\n", c.start, c.state.pc, r,
                             a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3]);
        }
        for (uint32_t r = 1; r < 16u; ++r)
        {
            if (static_cast<int16_t>(real.vi[r]) == static_cast<int16_t>(c.state.vi[r]))
                continue;
            bad = true;
            if (++lines <= 60u)
                std::fprintf(stderr, "[vu1:char] start %03x pc %03x vi%u: real %d ours %d\n", c.start, c.state.pc, r, real.vi[r], c.state.vi[r]);
        }
        if (std::memcmp(&real.q, &c.state.q, 4u) != 0 || real.clip != c.state.clip || std::memcmp(&real.i, &c.state.i, 4u) != 0)
        {
            bad = true;
            if (++lines <= 60u)
                std::fprintf(stderr, "[vu1:char] start %03x pc %03x q %g/%g clip %06x/%06x i %g/%g\n", c.start, c.state.pc, real.q, c.state.q, real.clip,
                             c.state.clip, real.i, c.state.i);
        }
        if (bad)
            ++g_charBadState;
        if (((g_charChecked[0] + g_charChecked[1]) % 50000u) == 0u)
            std::fprintf(stderr, "[vu1:char] checked lit %llu flat %llu, memory differs %llu, registers differ %llu, not covered %llu | 138: %llu 178: %llu 208: %llu 298: %llu\n",
                         static_cast<unsigned long long>(g_charChecked[0]), static_cast<unsigned long long>(g_charChecked[1]),
                         static_cast<unsigned long long>(g_charBadData), static_cast<unsigned long long>(g_charBadState),
                         static_cast<unsigned long long>(g_charSkipped), static_cast<unsigned long long>(g_charStarts[0]),
                         static_cast<unsigned long long>(g_charStarts[1]), static_cast<unsigned long long>(g_charStarts[2]),
                         static_cast<unsigned long long>(g_charStarts[3]));
    }
}

bool VU1Interpreter::tryNativeProgram(uint8_t *vuCode, uint32_t codeSize, uint8_t *vuData, uint32_t dataSize,
                                      GS &gs, PS2Memory *memory)
{
    if (m_unit != Unit::VU1 || !hleEnabled() || dataSize != kQwords * 16u || codeSize < kWorldLoop + kWorldCodeBytes)
        return false;
    if (m_programStart == 0x138u || m_programStart == 0x178u || m_programStart == 0x208u || m_programStart == 0x298u)
    {
        static const bool charactersOn = []
        {
            const char *value = std::getenv("PS2X_VU1_HLE_CHAR");
            return !(value && value[0] == '0');
        }();
        static thread_local uint64_t s_checked = ~0ull;
        static thread_local bool s_matches = false;
        const uint64_t generation = memory ? memory->getVU1CodeGeneration() : 0u;
        if (generation != s_checked || memory == nullptr)
        {
            s_checked = generation;
            s_matches = hashWords(vuCode + kCharCode, kCharCodeBytes) == kCharCodeHash;
        }
        if (s_matches && charactersOn)
        {
            m_activeVuData = vuData;
            m_activeVuDataSize = dataSize;
            m_activeGs = &gs;
            m_activeMemory = memory;
            while (pipelinesPending())
                advanceOneCycle();
            while (m_xgkick.active)
            {
                m_xgkick.cycleCredit = 0x7FFFFFFFu;
                drainXgkick();
            }
            bool prefix = false;
            if (hleVerify())
            {
                CharCheck &check = t_charCheck;
                check.state = m_state;
                check.start = m_programStart;
                std::memcpy(check.data.data(), vuData, check.data.size());
                check.pending = runCharacter(check.state, check.data.data(), m_programStart, prefix);
                if (!check.pending)
                    ++g_charSkipped;
                // PS2X_VU1_HLE_VERIFY_TEST=1: a wrong bit now and then, which
                // the comparison has to report.
                static const bool selfTest = std::getenv("PS2X_VU1_HLE_VERIFY_TEST") != nullptr;
                static uint32_t s_tests = 0u;
                if (selfTest && check.pending && (++s_tests % 10000u) == 0u)
                {
                    if ((s_tests / 10000u) & 1u)
                        check.data[((m_state.top + kCharOut + 3u) & (kQwords - 1u)) * 16u] ^= 1u;
                    else
                        reinterpret_cast<uint8_t *>(check.state.vf[24])[0] ^= 1u;
                }
                return false;
            }
            if (!runCharacter(m_state, vuData, m_programStart, prefix))
                return false;
            m_workingClip = m_state.clip;
            const uint32_t top = m_state.top;
            for (const uint32_t offset : {253u, kCharOut})
            {
                if (offset == 253u && !prefix)
                    continue;
                startXgkick((top + offset) & (kQwords - 1u));
                while (m_xgkick.active)
                {
                    m_xgkick.cycleCredit = 0x7FFFFFFFu;
                    drainXgkick();
                }
            }
            ++g_hleStats.native;
            return true;
        }
    }
    if (m_programStart != kWorldLoop && m_programStart != kWorldEnd && m_programStart != kWorldFogEnd &&
        m_programStart != kWorldFastFogEnd)
        return false;
    if (m_programStart != kWorldLoop)
    {
        // Each path's end is "B 0x48" followed by its delay slot.
        uint32_t branch = 0u;
        std::memcpy(&branch, vuCode + m_programStart, 4u);
        if (branch != 0x40000000u + (((kWorldLoop - (m_programStart + 8u)) / 8u) & 0x7FFu))
            return false;
    }
    const uint64_t generation = memory ? memory->getVU1CodeGeneration() : 0u;
    if (generation != m_hleCheckedGeneration)
    {
        m_hleCheckedGeneration = generation;
        m_hleWorldMatches = fnv1a(vuCode + kWorldLoop, kWorldCodeBytes) == kWorldCodeHash;
    }
    if (!m_hleWorldMatches)
        return false;

    m_activeVuData = vuData;
    m_activeVuDataSize = dataSize;
    m_activeGs = &gs;
    m_activeMemory = memory;
    // Land what the last program left in flight first.
    while (pipelinesPending())
        advanceOneCycle();
    while (m_xgkick.active)
    {
        m_xgkick.cycleCredit = 0x7FFFFFFFu;
        drainXgkick();
    }

    static thread_local VuWorldStrip strip;
    uint32_t reason = 0u;
    const bool covered = computeWorldStrip(vuData, strip, reason);
    if (!covered)
    {
        switch (reason)
        {
        case 4u: ++g_hleStats.clipped; break;
        default: ++g_hleStats.size; break;
        }
        return false;
    }

    if (hleVerify())
    {
        // Let the real program run, then compare what it stored.
        static thread_local VuWorldStrip expected;
        expected = strip;
        m_hleVerifyPending = true;
        m_hleVerifyStrip = &expected;
        return false;
    }

    const uint32_t mask = kQwords - 1u;
    for (uint32_t i = 0; i < strip.scrolled; ++i)
        std::memcpy(vuData + ((strip.scrollAt + i) & mask) * 16u, &strip.st[2u * i], 2u * sizeof(float));
    for (uint32_t i = 0; i < strip.written; ++i)
        std::memcpy(vuData + ((strip.out + i) & mask) * 16u, &strip.words[4u * i], 16u);
    // MULx vf31, vf31, vf0x
    for (int lane = 0; lane < 4; ++lane)
        m_state.vf[31][lane] = m_state.vf[31][lane] * 0.0f;

    const auto kick = [&](uint32_t address)
    {
        startXgkick(address & mask);
        while (m_xgkick.active)
        {
            m_xgkick.cycleCredit = 0x7FFFFFFFu;
            drainXgkick();
        }
    };
    if (strip.prefix)
        kick(strip.out - 6u);
    kick(strip.out);

    m_state.pc = strip.endPc;
    m_state.ebit = false;
    ++g_hleStats.native;
    return true;
}

void VU1Interpreter::checkNativeProgram(const uint8_t *vuData)
{
    if (t_charCheck.pending)
    {
        t_charCheck.pending = false;
        while (pipelinesPending())
            advanceOneCycle();
        compareCharacter(m_state, vuData);
    }
    if (!m_hleVerifyPending || !m_hleVerifyStrip)
        return;
    m_hleVerifyPending = false;
    const VuWorldStrip &strip = *m_hleVerifyStrip;
    const uint32_t mask = kQwords - 1u;
    ++g_hleStats.checked;
    for (uint32_t i = 0; i < strip.qwords; ++i)
    {
        if (std::memcmp(vuData + ((strip.out + i) & mask) * 16u, &strip.words[4u * i], 16u) != 0)
        {
            const uint64_t bad = ++g_hleStats.mismatched;
            if (bad <= 20u)
            {
                uint32_t real[4];
                std::memcpy(real, vuData + ((strip.out + i) & mask) * 16u, 16u);
                const uint32_t *mine = &strip.words[4u * i];
                std::fprintf(stderr, "[vu1:hle] MISMATCH qword %u/%u (kind %u): real %08x %08x %08x %08x hle %08x %08x %08x %08x\n",
                             i, strip.qwords, i == 0u ? 9u : (i - 1u) % 3u, real[0], real[1], real[2], real[3],
                             mine[0], mine[1], mine[2], mine[3]);
            }
            break;
        }
    }
}

void vu1HleReport()
{
    // Only with PS2X_VU1_HLE_VERIFY or PS2X_VU_NATIVE_STATS: it prints
    // several lines a second.
    static const bool wanted = std::getenv("PS2X_VU1_HLE_VERIFY") != nullptr || std::getenv("PS2X_VU_NATIVE_STATS") != nullptr;
    if (!wanted)
        return;
    static uint64_t last = 0u;
    const uint64_t total = g_hleStats.native +
                           g_hleStats.clipped + g_hleStats.size + g_hleStats.checked;
    if (total - last < 50000u)
        return;
    last = total;
    std::fprintf(stderr, "[vu1:hle] native %llu fallback clipped %llu size %llu | verified %llu mismatched %llu\n",
                 static_cast<unsigned long long>(g_hleStats.native.load()),
                 static_cast<unsigned long long>(g_hleStats.clipped.load()),
                 static_cast<unsigned long long>(g_hleStats.size.load()),
                 static_cast<unsigned long long>(g_hleStats.checked.load()),
                 static_cast<unsigned long long>(g_hleStats.mismatched.load()));
}

// ---------------------------------------------------------------------------
// VU0 program 0: a ray (vf1 origin, vf3 direction, bounds vf22 / vf23) against
// the triangle strip in VU0 memory from qword 2. Every ground, wall and camera
// test runs it, and its delayed flag reads kept it out of native blocks
// (45 us a call). The registers and memory end up as the program leaves them;
// MAC and status do not, and nothing in the game reads those afterwards.
// PS2X_VU0_HLE=0 turns it off, PS2X_VU0_VERIFY=1 compares it.
namespace
{
    constexpr uint64_t kRayCodeHash = 0x79f4288280ac958aull;

    // The VU compares floats as sign-magnitude integers.
    __m128 greaterMask(__m128 a, __m128 b)
    {
        const auto ordered = [](__m128 v)
        {
            const __m128i x = _mm_castps_si128(v);
            return _mm_xor_si128(x, _mm_and_si128(_mm_srai_epi32(x, 31), _mm_set1_epi32(0x7FFFFFFF)));
        };
        return _mm_castsi128_ps(_mm_cmpgt_epi32(ordered(a), ordered(b)));
    }
    __m128 pick(__m128 mask, __m128 a, __m128 b)
    {
        return _mm_or_ps(_mm_and_ps(mask, a), _mm_andnot_ps(mask, b));
    }
    __m128 vuMaxOf(__m128 a, __m128 b) { return pick(greaterMask(a, b), a, b); }
    __m128 vuMinOf(__m128 a, __m128 b) { return pick(greaterMask(a, b), b, a); }
    __m128 yzx(__m128 v) { return _mm_shuffle_ps(v, v, _MM_SHUFFLE(3, 0, 2, 1)); }
    __m128 zxy(__m128 v) { return _mm_shuffle_ps(v, v, _MM_SHUFFLE(3, 1, 0, 2)); }
    __m128 crossFirst(__m128 a, __m128 b) { return _mm_mul_ps(yzx(a), zxy(b)); }
    __m128 dotX(__m128 a, __m128 b)
    {
        const __m128 m = _mm_mul_ps(a, b);
        return _mm_add_ss(_mm_add_ss(m, splat<1>(m)), splat<2>(m));
    }
    bool negativeX(__m128 v) { return (_mm_movemask_ps(v) & 1) != 0; }
}

bool ps2xVu0RayStrip(VU1State &s, const uint8_t *code, uint8_t *data, uint64_t generation)
{
    static const bool on = []
    {
        const char *value = std::getenv("PS2X_VU0_HLE");
        return !(value && value[0] == '0');
    }();
    static uint64_t checked = ~0ull;
    static bool matches = false;
    if (!on)
        return false;
    if (generation != checked)
    {
        checked = generation;
        matches = hashWords(code, 0x2D8u) == kRayCodeHash;
    }
    if (!matches)
        return false;

    const unsigned previousCsr = _mm_getcsr();
    _mm_setcsr(previousCsr | 0xE040u);
    const auto qw = [data](uint32_t index) { return loadPs(data + (index & 0xFFu) * 16u); };
    const auto half = [data](uint32_t index)
    {
        int32_t word = 0;
        std::memcpy(&word, data + (index & 0xFFu) * 16u, 4u);
        return static_cast<int32_t>(static_cast<int16_t>(word & 0xFFFF));
    };
    const auto reg = [&s](uint32_t r) { return _mm_loadu_ps(s.vf[r]); };
    const __m128 origin = clampInput(reg(1)), ray = clampInput(reg(3));
    const __m128 low = clampInput(reg(22)), high = clampInput(reg(23));
    const __m128 epsilon = clampInput(reg(20));
    __m128 vf4 = qw(2), vf5 = qw(3), vf6 = qw(4);
    __m128 vf7 = reg(7), vf8 = reg(8), vf9 = reg(9), vf10 = reg(10), vf11 = reg(11), vf12 = reg(12), vf13 = reg(13);
    __m128 vf14 = reg(14), vf15 = reg(15), vf18 = reg(18), vf21 = reg(21), vf24{}, vf25{}, vf26 = reg(26), vf27 = reg(27);
    __m128 vf28{}, vf29 = reg(29), vf30 = reg(30), acc = _mm_loadu_ps(s.acc);
    __m128 q = _mm_load_ss(&s.q);
    int32_t vi3 = 5, vi5 = 0, vi7 = 0, vi9 = 0, vi15 = s.vi[15];
    int32_t vi6 = static_cast<int16_t>(half(1) - 2);
    const auto setX = [](__m128 v, __m128 x) { return _mm_move_ss(v, x); };
    const __m128 one = _mm_set_ss(1.0f);
    for (;;)
    {
        vi6 = static_cast<int16_t>(vi6 - 1);
        vf28 = vf4;
        vf25 = vf5;
        vf24 = vf6;
        vf27 = xyzOf(vuMaxOf(vuMaxOf(vf4, vf5), vf6), vf27);
        vf26 = xyzOf(vuMinOf(vuMinOf(vf4, vf5), vf6), vf26);
        vf4 = vf5;
        vf5 = vf6;
        vi7 = 224;
        const __m128 above = _mm_sub_ps(clampInput(vf27), low);
        const __m128 below = _mm_sub_ps(high, clampInput(vf26));
        vf30 = xyzOf(below, vf30);
        vf6 = qw(static_cast<uint32_t>(vi3));
        ++vi3;
        do
        {
            const __m128 a = clampInput(vf28);
            const int outAbove = _mm_movemask_ps(above) & 7;
            // FMAND: x is MAC bit 7
            const auto macBits = [](int m) { return ((m & 1) << 7) | ((m & 2) << 5) | ((m & 4) << 3); };
            vi5 = macBits(outAbove);
            vf7 = xyzOf(_mm_sub_ps(clampInput(vf25), a), vf7);
            if (outAbove != 0)
                break;
            vf8 = xyzOf(_mm_sub_ps(clampInput(vf24), a), vf8);
            const int outBelow = _mm_movemask_ps(below) & 7;
            vi5 = macBits(outBelow);
            const __m128 e1 = clampInput(vf7), e2 = clampInput(vf8);
            acc = xyzOf(crossFirst(ray, e2), acc);
            vi7 = half(static_cast<uint32_t>(vi3 - 2));
            if (outBelow != 0)
                break;
            const __m128 p = _mm_sub_ps(crossFirst(ray, e2), crossFirst(e2, ray));
            vf9 = xyzOf(p, vf9);
            vi15 = 1;
            {
                const __m128 m = _mm_mul_ps(p, e1);
                vf10 = xyzOf(setX(m, dotX(p, e1)), vf10);
            }
            vi7 &= 1;
            vf29 = setX(vf29, _mm_and_ps(vf10, _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF))));
            if (vi7 != 0)
                break;
            vf30 = setX(vf30, _mm_sub_ss(vf29, epsilon));
            const __m128 t = _mm_sub_ps(origin, a);
            vf11 = xyzOf(t, vf11);
            q = divide(splat<0>(vf10));
            vi5 = negativeX(vf30) ? 128 : 0;
            {
                // The MUL shares the branch's pair, its first ADD the delay slot.
                const __m128 m = _mm_mul_ps(t, p);
                vf29 = xyzOf(setX(m, _mm_add_ss(m, splat<1>(m))), vf29);
            }
            if (vi5 != 0)
                break;
            vf29 = setX(vf29, _mm_add_ss(vf29, splat<2>(vf29)));
            vf12 = setX(vf12, _mm_mul_ss(vf29, q));
            vi5 = negativeX(vf12) ? 128 : 0;
            vf30 = setX(vf30, _mm_sub_ss(vf12, one));
            if (vi5 != 0)
                break;
            acc = xyzOf(crossFirst(t, e1), acc);
            const __m128 r = _mm_sub_ps(crossFirst(t, e1), crossFirst(e1, t));
            vf13 = xyzOf(r, vf13);
            vi5 = negativeX(vf30) ? 128 : 0;
            {
                const __m128 m = _mm_mul_ps(ray, r);
                vf29 = xyzOf(setX(m, _mm_add_ss(m, splat<1>(m))), vf29);
            }
            if (vi5 == 0)
                break;
            vf29 = setX(vf29, _mm_add_ss(vf29, splat<2>(vf29)));
            vf14 = setX(vf14, _mm_mul_ss(vf29, q));
            vi5 = negativeX(vf14) ? 128 : 0;
            vf30 = setX(vf30, _mm_sub_ss(_mm_add_ss(vf12, vf14), one));
            if (vi5 != 0)
                break;
            vi5 = negativeX(vf30) ? 128 : 0;
            {
                const __m128 m = _mm_mul_ps(e2, r);
                vf29 = xyzOf(m, vf29);
            }
            if (vi5 == 0)
                break;
            vf29 = setX(vf29, _mm_add_ss(_mm_add_ss(vf29, splat<1>(vf29)), splat<2>(vf29)));
            vf15 = setX(vf15, _mm_mul_ss(vf29, q));
            vi5 = negativeX(vf15) ? 128 : 0;
            vf30 = setX(vf30, _mm_sub_ss(vf15, one));
            if (vi5 != 0)
                break;
            vi5 = negativeX(vf30) ? 128 : 0;
            vf30 = setX(vf30, _mm_sub_ss(vf15, splat<3>(clampInput(vf21))));
            if (vi5 == 0)
                break;
            vi5 = negativeX(vf30) ? 128 : 0;
            acc = xyzOf(crossFirst(e1, e2), acc);
            vf29 = xyzOf(vf29, qw(0));
            if (vi5 == 0)
                break;
            // Nearest hit so far.
            const __m128 at = splat<0>(vf15);
            vi5 = vi9 & 1;
            vf30 = xyzOf(_mm_add_ps(_mm_mul_ps(ray, at), origin), vf30);
            const int32_t left = vi6;
            std::memcpy(data + 255u * 16u + 8u, &left, 4u);
            vf21 = xyzOf(vf30, at);
            std::memcpy(data + 255u * 16u + 12u, data + 12u, 4u);
            __m128 normal = _mm_sub_ps(crossFirst(e1, e2), crossFirst(e2, e1));
            if (vi5 != 0)
                normal = _mm_sub_ps(_mm_setzero_ps(), normal);
            vf18 = xyzOf(normal, vf18);
        } while (false);
        ++vi9;
        if (vi6 == 0)
            break;
    }
    const std::pair<uint32_t, __m128> results[] = {
        {4u, vf4}, {5u, vf5}, {6u, vf6}, {7u, vf7}, {8u, vf8}, {9u, vf9}, {10u, vf10}, {11u, vf11}, {12u, vf12}, {13u, vf13},
        {14u, vf14}, {15u, vf15}, {18u, vf18}, {21u, vf21}, {24u, vf24}, {25u, vf25}, {26u, vf26}, {27u, vf27}, {28u, vf28},
        {29u, vf29}, {30u, vf30}};
    for (const auto &[r, v] : results)
        setVf(s, r, v);
    _mm_storeu_ps(s.acc, acc);
    _mm_store_ss(&s.q, q);
    s.vi[3] = static_cast<int16_t>(vi3);
    s.vi[4] = 128;
    s.vi[5] = vi5;
    s.vi[6] = vi6;
    s.vi[7] = vi7;
    s.vi[9] = static_cast<int16_t>(vi9);
    s.vi[15] = vi15;
    s.pc = 0x2D8u;
    s.ebit = false;
    _mm_setcsr(previousCsr);
    return true;
}
