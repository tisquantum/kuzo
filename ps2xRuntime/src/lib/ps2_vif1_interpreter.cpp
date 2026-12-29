// Based on Blackline Interactive implementation
#include "runtime/ps2_memory.h"
#include "ps2_vu1_stage.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <immintrin.h>
#include <vector>

extern int g_gsVifTris;
int g_kriMscalPc = 0;

enum VIFCmd : uint8_t
{
    VIF_NOP = 0x00,
    VIF_STCYCL = 0x01,
    VIF_OFFSET = 0x02,
    VIF_BASE = 0x03,
    VIF_ITOP = 0x04,
    VIF_STMOD = 0x05,
    VIF_MSKPATH3 = 0x06,
    VIF_MARK = 0x07,
    VIF_FLUSHE = 0x10,
    VIF_FLUSH = 0x11,
    VIF_FLUSHA = 0x13,
    VIF_MSCAL = 0x14,
    VIF_MSCALF = 0x15,
    VIF_MSCNT = 0x17,
    VIF_STMASK = 0x20,
    VIF_STROW = 0x30,
    VIF_STCOL = 0x31,
    VIF_MPG = 0x4A,
    VIF_DIRECT = 0x50,
    VIF_DIRECTHL = 0x51,
};

namespace
{
    constexpr uint8_t kGifFmtImage = 2u;

    uint32_t pendingGifImageQwc(const uint8_t *data, uint32_t sizeBytes)
    {
        if (!data || sizeBytes < 16u)
            return 0u;

        uint32_t offset = 0u;
        while (offset + 16u <= sizeBytes)
        {
            uint64_t tagLo = 0u;
            std::memcpy(&tagLo, data + offset, sizeof(tagLo));
            offset += 16u;

            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t payloadBytes = 0u;
            if (flg == 0u) // PACKED
            {
                payloadBytes = static_cast<uint64_t>(nloop) * nreg * 16ull;
            }
            else if (flg == 1u) // REGLIST, padded to a quadword
            {
                payloadBytes = static_cast<uint64_t>(nloop) * nreg * 8ull;
                payloadBytes = (payloadBytes + 15ull) & ~15ull;
            }
            else if (flg == kGifFmtImage || flg == 3u) // FLG=3 ("disabled" in the GS manual) behaves exactly like IMAGE: NLOOP qwords of image data.
            {
                payloadBytes = static_cast<uint64_t>(nloop) * 16ull;
                const uint64_t availableBytes = sizeBytes - offset;
                if (payloadBytes > availableBytes)
                {
                    return static_cast<uint32_t>((payloadBytes - availableBytes) / 16ull);
                }
            }
            else
            {
                return 0u;
            }

            if (payloadBytes > static_cast<uint64_t>(sizeBytes - offset))
                return 0u;
            offset += static_cast<uint32_t>(payloadBytes);
        }

        return 0u;
    }

    // Unmasked UNPACK without row addition, straight into the VU1 stage's
    // record. Gives the same qwords as vifUnpack's general loop, including the
    // zero in lanes a V2/V3 format does not carry.
    template <int kBytes>
    __m128i loadPart(const uint8_t *from)
    {
        alignas(16) uint8_t part[16] = {};
        std::memcpy(part, from, kBytes);
        return _mm_load_si128(reinterpret_cast<const __m128i *>(part));
    }

    template <int kBytes, typename Convert>
    void convertVectors(uint8_t *to, const uint8_t *from, uint32_t count, Convert convert)
    {
        for (uint32_t i = 0; i < count; ++i, to += 16, from += kBytes)
            _mm_storeu_si128(reinterpret_cast<__m128i *>(to), convert(loadPart<kBytes>(from)));
    }

    bool unpackVectors(uint8_t vn, uint8_t vl, bool zeroExtend, uint8_t *to, const uint8_t *from, uint32_t count)
    {
        const auto same = [](__m128i v) { return v; };
        const auto splat = [](__m128i v) { return _mm_shuffle_epi32(v, 0); };
        const auto s16 = [](__m128i v) { return _mm_castps_si128(_mm_cvtepi32_ps(_mm_cvtepi16_epi32(v))); };
        const auto u16 = [](__m128i v) { return _mm_castps_si128(_mm_cvtepi32_ps(_mm_cvtepu16_epi32(v))); };
        const auto s8 = [](__m128i v) { return _mm_castps_si128(_mm_cvtepi32_ps(_mm_cvtepi8_epi32(v))); };
        const auto u8 = [](__m128i v) { return _mm_castps_si128(_mm_cvtepi32_ps(_mm_cvtepu8_epi32(v))); };
        const auto s8i = [](__m128i v) { return _mm_cvtepi8_epi32(v); };
        const auto u8i = [](__m128i v) { return _mm_cvtepu8_epi32(v); };
        switch ((vl << 2) | vn)
        {
        case 0: convertVectors<4>(to, from, count, splat); return true;
        case 1: convertVectors<8>(to, from, count, same); return true;
        case 2: convertVectors<12>(to, from, count, same); return true;
        case 3: std::memcpy(to, from, static_cast<size_t>(count) * 16u); return true;
        case 4:
            if (zeroExtend)
                convertVectors<2>(to, from, count, [&](__m128i v) { return splat(u16(v)); });
            else
                convertVectors<2>(to, from, count, [&](__m128i v) { return splat(s16(v)); });
            return true;
        case 5: zeroExtend ? convertVectors<4>(to, from, count, u16) : convertVectors<4>(to, from, count, s16); return true;
        case 6: zeroExtend ? convertVectors<6>(to, from, count, u16) : convertVectors<6>(to, from, count, s16); return true;
        case 7: zeroExtend ? convertVectors<8>(to, from, count, u16) : convertVectors<8>(to, from, count, s16); return true;
        case 8:
            if (zeroExtend)
                convertVectors<1>(to, from, count, [&](__m128i v) { return splat(u8(v)); });
            else
                convertVectors<1>(to, from, count, [&](__m128i v) { return splat(s8(v)); });
            return true;
        case 9: zeroExtend ? convertVectors<2>(to, from, count, u8) : convertVectors<2>(to, from, count, s8); return true;
        case 10: zeroExtend ? convertVectors<3>(to, from, count, u8) : convertVectors<3>(to, from, count, s8); return true;
        case 11: zeroExtend ? convertVectors<4>(to, from, count, u8i) : convertVectors<4>(to, from, count, s8i); return true;
        default: return false; // V4-5 and undefined formats
        }
    }

    void unpackRuns(vu1stage::Ops &record, uint8_t vn, uint8_t vl, bool zeroExtend, uint32_t vuAddr, uint32_t qwordMask,
                    uint32_t cl, uint32_t wl, uint32_t count, const uint8_t *from, uint32_t bytesPerVector)
    {
        for (uint32_t done = 0; done < count;)
        {
            const uint32_t qword = (vuAddr + (done / wl) * cl + done % wl) & qwordMask;
            uint32_t run = cl == wl ? count - done : std::min(count - done, wl - done % wl);
            run = std::min(run, qwordMask + 1u - qword); // wraps at the end of VU memory
            unpackVectors(vn, vl, zeroExtend, record.writeRun(qword, run, 0xFFFFu), from + done * bytesPerVector, run);
            done += run;
        }
    }

    // PS2X_VIF_VERIFY=1: general loop and fast path side by side.
    struct UnpackVerify
    {
        bool on = std::getenv("PS2X_VIF_VERIFY") != nullptr;
        uint64_t checked = 0, wrong = 0, general = 0;
    };
    UnpackVerify g_unpackVerify;

    std::vector<uint8_t> flattenWrites(vu1stage::Ops &ops)
    {
        ops.closeWrites();
        std::vector<uint8_t> flat;
        if (ops.bytes.size() <= 8u)
            return flat;
        vu1stage::forEachWriteRun(ops.bytes.data() + 8u, static_cast<uint32_t>(ops.bytes.size() - 8u),
                                  [&](uint32_t qword, uint32_t count, uint16_t mask, const uint8_t *data)
                                  {
                                      for (uint32_t i = 0; i < count; ++i)
                                      {
                                          const uint32_t head[2] = {qword + i, mask};
                                          const auto *h = reinterpret_cast<const uint8_t *>(head);
                                          flat.insert(flat.end(), h, h + 8);
                                          flat.insert(flat.end(), data + i * 16u, data + i * 16u + 16u);
                                      }
                                  });
        return flat;
    }

    // Decodes one UNPACK into VU data memory and returns the source bytes it consumed.
    // Only VIF1 adds TOPS when the FLG bit is set.
    // With `record`, the qwords go to the VU1 stage instead of vuData, which
    // the stage may be running a program on.
    uint32_t vifUnpack(VIFRegisters &regs, uint8_t *vuData, uint32_t dataSize, bool addTops,
                       uint8_t opcode, uint16_t imm, uint8_t num, const uint8_t *data, uint32_t sizeBytes,
                       vu1stage::Ops *record = nullptr)
    {
        const uint32_t qwordMask = dataSize / 16u - 1u;
        uint8_t vn = (opcode >> 2) & 0x3;
        uint8_t vl = opcode & 0x3;
        const bool maskEnable = (opcode & 0x10u) != 0u;
        int components = vn + 1;
        int bitsPerComponent = 32;
        switch (vl)
        {
        case 0:
            bitsPerComponent = 32;
            break;
        case 1:
            bitsPerComponent = 16;
            break;
        case 2:
            bitsPerComponent = 8;
            break;
        case 3:
            bitsPerComponent = (vn == 3) ? 4 : 16;
            break;
        default:
            break;
        }
        int bitsPerVector = (vl == 3 && vn == 3) ? 16 : (components * bitsPerComponent);
        uint32_t bytesPerVector = (bitsPerVector + 7) / 8;
        // UNPACK semantics: NUM is 8-bit and NUM==0 means 256 vectors (writes).
        const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);

        // STCYCL controls write cycles for UNPACK.
        uint32_t cl = regs.cycle & 0xFFu;
        uint32_t wl = (regs.cycle >> 8) & 0xFFu;
        if (cl == 0u)
            cl = 1u;
        if (wl == 0u)
            wl = 1u;

        uint32_t sourceVectorCount = writeVectorCount;
        if (cl < wl)
        {
            const uint32_t fullBlocks = writeVectorCount / wl;
            uint32_t remainder = writeVectorCount % wl;
            if (remainder > cl)
                remainder = cl;
            sourceVectorCount = fullBlocks * cl + remainder;
        }

        uint32_t totalBytes = sourceVectorCount * bytesPerVector;
        totalBytes = (totalBytes + 3) & ~3u;

        uint32_t vuAddr = (uint32_t)imm & qwordMask;
        if (addTops && (imm & 0x8000u) != 0u)
            vuAddr = (vuAddr + regs.tops) & qwordMask;

        const bool zeroExtend = (imm & 0x4000u) != 0u;
        // VIF0 unpacks like the hardware: 8/16-bit fields become sign- or
        // zero-extended integers and V4-5 expands to 8-bit channels. Kri's
        // VU0 collision code reads its per-vertex S-8 bytes with ILW; as
        // floats their low 16 bits were 0, which made walls out of the
        // strips that carry them (the ruins bridge). VIF1 keeps the float
        // conversion its VU1 skinning path was tuned against.
        const bool hardwareIntegers = !addTops;
        if (g_gsVifTris)
        {
            static int noted = 0;
            if (noted < 40)
            {
                ++noted;
                std::printf("[kri] up vn %u vl %u num %u addr %u tops %u usn %u\n",
                            vn, vl, num, vuAddr, regs.tops, zeroExtend ? 1u : 0u);
            }
        }
        // 16-bit components arrive as floats. Left as an integer bit pattern,
        // a position is a denormal and every bone lands on one point.
        // V4-8 is the exception: those words are bone indices read by ILW,
        // which keeps the low 16 bits. A float 4.0 has those bits clear, so
        // every matrix pointer becomes 0 and the mesh collapses.
        auto floatBits = [](float value) -> uint32_t
        {
            uint32_t bits = 0u;
            std::memcpy(&bits, &value, sizeof(bits));
            return bits;
        };

        const bool fast = record && addTops && !maskEnable && (regs.mode == 0u || regs.mode == 3u) && cl >= wl &&
                          vl != 3u && !g_gsVifTris && vuData && totalBytes > 0 && totalBytes <= sizeBytes;
        vu1stage::Ops *const real = record;
        vu1stage::Ops viaFast, viaLoop;
        if (g_unpackVerify.on && record)
        {
            if (fast)
            {
                unpackRuns(viaFast, vn, vl, zeroExtend, vuAddr, qwordMask, cl, wl, writeVectorCount, data, bytesPerVector);
                record = &viaLoop;
            }
            else
                ++g_unpackVerify.general;
        }
        else if (fast)
        {
            unpackRuns(*record, vn, vl, zeroExtend, vuAddr, qwordMask, cl, wl, writeVectorCount, data, bytesPerVector);
            return totalBytes;
        }

        if (vuData && totalBytes > 0 && totalBytes <= sizeBytes)
        {
            const uint8_t *srcBase = data;
            uint32_t srcIndex = 0u;
            for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
            {
                const uint32_t cyclePos = writeIndex % wl;
                const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);

                uint32_t destVec = 0;
                if (cl >= wl)
                {
                    destVec = (vuAddr + (writeIndex / wl) * cl + cyclePos) & qwordMask;
                }
                else
                {
                    destVec = (vuAddr + writeIndex) & qwordMask;
                }

                uint32_t destOff = destVec * 16u;
                if (destOff + 16u > dataSize)
                {
                    if (sourceAvailable && srcIndex < sourceVectorCount)
                        ++srcIndex;
                    continue;
                }

                bool decoded = false;
                const uint8_t *srcVec = nullptr;
                if (sourceAvailable && srcIndex < sourceVectorCount)
                {
                    srcVec = srcBase + srcIndex * bytesPerVector;
                    ++srcIndex;
                    decoded = true;
                }

                // Unmasked V4-32 writes the source qword straight through.
                if (decoded && !maskEnable && vl == 0u && components == 4 &&
                    (regs.mode == 0u || regs.mode == 3u) && bytesPerVector >= 16u)
                {
                    if (record)
                    {
                        record->write(destVec, 0xFFFFu, srcVec);
                        continue;
                    }
                    const uint64_t *src64 = reinterpret_cast<const uint64_t *>(srcVec);
                    uint64_t *dst64 = reinterpret_cast<uint64_t *>(vuData + destOff);
                    dst64[0] = src64[0];
                    dst64[1] = src64[1];
                    if (g_gsVifTris && destVec == 448u)
                    {
                        static int noted = 0;
                        if (noted < 2)
                        {
                            ++noted;
                            std::printf("[kri] unpack448 v4 vn %u vl %u num %u imm %04x addr %u tops %u mode %u idx %u\n",
                                        vn, vl, num, imm, vuAddr, regs.tops, regs.mode, writeIndex);
                        }
                    }
                    continue;
                }

                uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                if (!record)
                {
                    const uint64_t *dst64 = reinterpret_cast<const uint64_t *>(vuData + destOff);
                    std::memcpy(lanes, dst64, 8u);
                    std::memcpy(lanes + 2, dst64 + 1, 8u);
                }
                uint32_t writtenLanes = 0u; // lanes given a value; the rest keep memory
                uint32_t decompressed[4] = {lanes[0], lanes[1], lanes[2], lanes[3]};

                auto extend16 = [&](uint16_t raw) -> uint32_t
                {
                    if (hardwareIntegers)
                        return zeroExtend ? raw : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw)));
                    const float value = zeroExtend ? static_cast<float>(raw)
                                                   : static_cast<float>(static_cast<int16_t>(raw));
                    return floatBits(value);
                };

                auto extend8 = [&](uint8_t raw) -> uint32_t
                {
                    const float value = zeroExtend ? static_cast<float>(raw)
                                                   : static_cast<float>(static_cast<int8_t>(raw));
                    return floatBits(value);
                };

                bool handledFormat = true;
                if (!decoded)
                {
                    handledFormat = false;
                }
                else if (vl == 0u)
                {
                    if (components == 1)
                    {
                        uint32_t scalar = 0;
                        std::memcpy(&scalar, srcVec, sizeof(scalar));
                        decompressed[0] = scalar;
                        decompressed[1] = scalar;
                        decompressed[2] = scalar;
                        decompressed[3] = scalar;
                    }
                    else
                    {
                        const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                        for (uint32_t c = 0; c < limit; ++c)
                        {
                            uint32_t scalar = 0;
                            std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                            decompressed[c] = scalar;
                        }
                    }
                }
                else if (vl == 1u)
                {
                    if (components == 1)
                    {
                        uint16_t raw = 0;
                        std::memcpy(&raw, srcVec, sizeof(raw));
                        const uint32_t scalar = extend16(raw);
                        decompressed[0] = scalar;
                        decompressed[1] = scalar;
                        decompressed[2] = scalar;
                        decompressed[3] = scalar;
                    }
                    else
                    {
                        const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                        for (uint32_t c = 0; c < limit; ++c)
                        {
                            uint16_t raw = 0;
                            std::memcpy(&raw, srcVec + c * 2u, sizeof(raw));
                            decompressed[c] = extend16(raw);
                        }
                    }
                }
                else if (vl == 2u)
                {
                    // V4-8 stays a sign- or zero-extended integer for ILW.
                    const bool integer8 = (vn == 3u) || hardwareIntegers;
                    auto store8 = [&](uint8_t raw) -> uint32_t
                    {
                        if (!integer8)
                            return extend8(raw);
                        if (zeroExtend)
                            return raw;
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(raw)));
                    };
                    if (components == 1)
                    {
                        const uint32_t scalar = store8(srcVec[0]);
                        decompressed[0] = scalar;
                        decompressed[1] = scalar;
                        decompressed[2] = scalar;
                        decompressed[3] = scalar;
                    }
                    else
                    {
                        const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                        for (uint32_t c = 0; c < limit; ++c)
                            decompressed[c] = store8(srcVec[c]);
                    }
                }
                else if (vl == 3u && vn == 3u)
                {
                    // V4-5: packed color-like format in a single 16-bit value.
                    uint16_t packed = 0;
                    std::memcpy(&packed, srcVec, sizeof(packed));
                    if (hardwareIntegers)
                    {
                        decompressed[0] = (packed & 0x1Fu) << 3;
                        decompressed[1] = ((packed >> 5) & 0x1Fu) << 3;
                        decompressed[2] = ((packed >> 10) & 0x1Fu) << 3;
                        decompressed[3] = ((packed >> 15) & 0x01u) << 7;
                    }
                    else
                    {
                    decompressed[0] = floatBits(static_cast<float>(packed & 0x1Fu));
                    decompressed[1] = floatBits(static_cast<float>((packed >> 5) & 0x1Fu));
                    decompressed[2] = floatBits(static_cast<float>((packed >> 10) & 0x1Fu));
                    decompressed[3] = floatBits(static_cast<float>((packed >> 15) & 0x01u));
                    }
                }
                else
                {
                    handledFormat = false;
                }

                // Unknown compressed format fallback: preserve legacy raw-copy behavior.
                if (!handledFormat && decoded && !maskEnable && (regs.mode == 0u || regs.mode == 3u))
                {
                    uint32_t copyBytes = (bytesPerVector < 16u) ? bytesPerVector : 16u;
                    if (record)
                    {
                        uint8_t bytes16[16] = {};
                        std::memcpy(bytes16, srcVec, copyBytes);
                        record->write(destVec, static_cast<uint16_t>((1u << copyBytes) - 1u), bytes16);
                        continue;
                    }
                    std::memcpy(vuData + destOff, srcVec, copyBytes);
                    continue;
                }

                const bool canAdd = (vl != 3u || vn != 3u);
                const uint32_t mode = regs.mode & 3u;
                const uint32_t colIdx = (cyclePos > 3u) ? 3u : cyclePos;
                const uint32_t maskCycle = (cyclePos > 3u) ? 3u : cyclePos;

                for (uint32_t field = 0u; field < 4u; ++field)
                {
                    uint32_t maskSpec = 0u;
                    if (maskEnable)
                    {
                        const uint32_t shift = ((maskCycle * 4u) + field) * 2u;
                        maskSpec = (regs.mask >> shift) & 0x3u;
                    }

                    // In fill-write cycles with suspended source reads, treat raw-data selections as row-fill.
                    if (!decoded && maskSpec == 0u)
                        maskSpec = 1u;

                    uint32_t writeVal = lanes[field];
                    if (maskSpec == 0u)
                    {
                        if (handledFormat)
                        {
                            writtenLanes |= 1u << field;
                            writeVal = decompressed[field];
                            if (canAdd && (mode == 1u || mode == 2u))
                            {
                                if (vl == 0u || (vl == 2u && vn == 3u) || hardwareIntegers)
                                {
                                    writeVal = writeVal + regs.row[field];
                                }
                                else
                                {
                                    float sum = 0.0f;
                                    float row = 0.0f;
                                    std::memcpy(&sum, &writeVal, sizeof(sum));
                                    std::memcpy(&row, &regs.row[field], sizeof(row));
                                    sum += row;
                                    std::memcpy(&writeVal, &sum, sizeof(writeVal));
                                }
                                if (mode == 2u)
                                    regs.row[field] = writeVal;
                            }
                        }
                    }
                    else if (maskSpec == 1u)
                    {
                        writtenLanes |= 1u << field;
                        writeVal = regs.row[field];
                    }
                    else if (maskSpec == 2u)
                    {
                        writtenLanes |= 1u << field;
                        writeVal = regs.col[colIdx];
                    }
                    else
                    {
                        continue; // write-protect
                    }

                    lanes[field] = writeVal;
                }

                if (record)
                {
                    uint16_t byteMask = 0u;
                    for (uint32_t field = 0u; field < 4u; ++field)
                    {
                        if ((writtenLanes >> field) & 1u)
                            byteMask |= static_cast<uint16_t>(0xFu << (field * 4u));
                    }
                    if (byteMask != 0u)
                        record->write(destVec, byteMask, reinterpret_cast<const uint8_t *>(lanes));
                    continue;
                }
                {
                    uint64_t lo = 0u;
                    uint64_t hi = 0u;
                    std::memcpy(&lo, lanes, 8u);
                    std::memcpy(&hi, lanes + 2, 8u);
                    std::memcpy(vuData + destOff, &lo, 8u);
                    std::memcpy(vuData + destOff + 8u, &hi, 8u);
                }
                if (g_gsVifTris && destVec == 448u)
                {
                    static int noted = 0;
                    if (noted < 2)
                    {
                        ++noted;
                        float out[4] = {};
                        std::memcpy(out, vuData + destOff, sizeof(out));
                        std::printf("[kri] unpack448 dec vn %u vl %u comp %d num %u imm %04x addr %u tops %u mode %u cl %u wl %u idx %u usn %u mask %u\n",
                                    vn, vl, components, num, imm, vuAddr, regs.tops, regs.mode, cl, wl, writeIndex,
                                    zeroExtend ? 1u : 0u, maskEnable ? 1u : 0u);
                        if (srcVec != nullptr)
                        {
                            const uint32_t n = bytesPerVector < 16u ? bytesPerVector : 16u;
                            std::printf("[kri] unpack448 src");
                            for (uint32_t b = 0; b < n; ++b)
                                std::printf(" %02x", srcVec[b]);
                            std::printf("\n");
                        }
                        std::printf("[kri] unpack448 out %g %g %g %g\n", out[0], out[1], out[2], out[3]);
                    }
                }
            }
        }
        if (real != record)
        {
            const std::vector<uint8_t> expected = flattenWrites(viaLoop);
            UnpackVerify &v = g_unpackVerify;
            const bool differs = expected != flattenWrites(viaFast);
            v.wrong += differs ? 1u : 0u;
            if (differs && v.wrong <= 10u)
                std::fprintf(stderr, "[vif verify] MISMATCH vn %u vl %u num %u cl %u wl %u usn %u\n", vn, vl, num, cl, wl, zeroExtend ? 1u : 0u);
            if (++v.checked % 200000u == 0u)
                std::fprintf(stderr, "[vif verify] %llu unpacks equal but %llu, %llu through the general loop\n",
                             static_cast<unsigned long long>(v.checked), static_cast<unsigned long long>(v.wrong),
                             static_cast<unsigned long long>(v.general));
            for (size_t i = 0; i + 24u <= expected.size(); i += 24u)
            {
                uint32_t head[2];
                std::memcpy(head, expected.data() + i, sizeof(head));
                real->write(head[0], static_cast<uint16_t>(head[1]), expected.data() + i + 8u);
            }
        }
        return totalBytes;
    }
}

void PS2Memory::processVIF0Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF0Data(m_rdram + srcPhys, sizeBytes);
}

void PS2Memory::processVIF0Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes == 0u)
        return;

    uint32_t pos = 0;
    while (pos + 4 <= sizeBytes)
    {
        uint32_t cmd = 0u;
        std::memcpy(&cmd, data + pos, sizeof(cmd));
        pos += 4u;

        const uint8_t opcode = static_cast<uint8_t>((cmd >> 24) & 0x7Fu);
        const uint16_t imm = static_cast<uint16_t>(cmd & 0xFFFFu);
        const uint8_t num = static_cast<uint8_t>((cmd >> 16) & 0xFFu);
        const bool irq = (cmd & 0x80000000u) != 0u;

        vif0_regs.code = cmd;
        vif0_regs.num = num;
        if (irq)
            vif0_regs.stat |= (1u << 11);

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif0_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            vif0_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif0_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif0_regs.mark = imm;
            vif0_regs.stat |= (1u << 6);
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4u > sizeBytes)
                break;
            std::memcpy(&vif0_regs.mask, data + pos, sizeof(vif0_regs.mask));
            pos += 4u;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.row, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.col, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            const uint32_t destAddr = static_cast<uint32_t>(imm & 0x1FFu) * 8u;
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            uint32_t copyBytes = 0u;
            if (m_vu0Code && destAddr < PS2_VU0_CODE_SIZE && mpgBytes > 0u)
            {
                copyBytes = mpgBytes;
                if (destAddr + copyBytes > PS2_VU0_CODE_SIZE)
                    copyBytes = PS2_VU0_CODE_SIZE - destAddr;
                if (pos + copyBytes <= sizeBytes)
                {
                    std::memcpy(m_vu0Code + destAddr, data + pos, copyBytes);
                    markVU0CodeModified();
                }
            }

            pos += mpgBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else if (opcode == VIF_MSCAL || opcode == VIF_MSCALF)
        {
            vif0_regs.itop = vif0_regs.itops & 0x3FFu;
            if (m_vu0MscalCallback)
                m_vu0MscalCallback(static_cast<uint32_t>(imm) * 8u, vif0_regs.itop);
            continue;
        }
        else if (opcode == VIF_MSCNT)
        {
            vif0_regs.itop = vif0_regs.itops & 0x3FFu;
            if (m_vu0MscntCallback)
                m_vu0MscntCallback(vif0_regs.itop);
            continue;
        }
        else if ((opcode & 0x60u) == 0x60u)
        {
            pos += vifUnpack(vif0_regs, m_vu0Data, PS2_VU0_DATA_SIZE, false, opcode, imm, num, data + pos, sizeBytes - pos);
            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            continue;
        }
    }
}

void PS2Memory::processVIF1Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF1Data(m_rdram + srcPhys, sizeBytes);
}

void PS2Memory::processVIF1Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes == 0u)
        return;

    static int hierChains = 0;
    const bool countHier = g_gsVifTris != 0 && hierChains < 4;
    bool hierLogMatrix = false;
    if (countHier)
    {
        static int matrixCalls = 0;
        hierLogMatrix = matrixCalls < 4;
        if (hierLogMatrix)
            ++matrixCalls;
    }
    int hierOps[128] = {};
    int hierMscalPc[8] = {};
    int hierMscalN = 0;
    int hierMscalTotal = 0;
    int hierUnpacks = 0;
    int hierDirects = 0;

    uint32_t pos = 0;

    // DIRECT data to PATH2. A GIF IMAGE transfer may run on past the DIRECT
    // that opened it; the next DIRECT's data (after its VIFcodes) continues it.
    const auto sendDirect = [&](const uint8_t *src, uint32_t qw, bool directHl)
    {
        while (qw != 0u && m_vif1PendingPath2ImageQwc != 0u)
        {
            const uint32_t chunkQw = std::min<uint32_t>(m_vif1PendingPath2ImageQwc, qw);
            std::vector<uint8_t> imagePacket(16u + static_cast<size_t>(chunkQw) * 16u, 0u);
            const uint64_t imageTag =
                static_cast<uint64_t>(chunkQw & 0x7FFFu) |
                ((m_vif1PendingPath2ImageQwc == chunkQw) ? (1ull << 15) : 0ull) |
                (static_cast<uint64_t>(kGifFmtImage) << 58);
            std::memcpy(imagePacket.data(), &imageTag, sizeof(imageTag));
            std::memcpy(imagePacket.data() + 16u, src, static_cast<size_t>(chunkQw) * 16u);
            submitGifPacket(GifPathId::Path2, imagePacket.data(), static_cast<uint32_t>(imagePacket.size()), true, m_vif1PendingPath2DirectHl);

            src += chunkQw * 16u;
            qw -= chunkQw;
            m_vif1PendingPath2ImageQwc -= chunkQw;
            if (m_vif1PendingPath2ImageQwc == 0u)
            {
                m_vif1PendingPath2DirectHl = false;
            }
        }
        if (qw == 0u)
            return;
        submitGifPacket(GifPathId::Path2, src, qw * 16u, true, directHl);
        const uint32_t pendingImageQw = pendingGifImageQwc(src, qw * 16u);
        if (pendingImageQw != 0u)
        {
            m_vif1PendingPath2ImageQwc = pendingImageQw;
            m_vif1PendingPath2DirectHl = directHl;
        }
    };

    while (pos + 4 <= sizeBytes)
    {
        // A DIRECT cut off at the end of the previous transfer: its data
        // continues here, before any VIFcode.
        if (m_vif1PendingDirectQwc != 0u)
        {
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            if (availableQw == 0u)
            {
                break;
            }

            const uint32_t chunkQw = std::min<uint32_t>(m_vif1PendingDirectQwc, availableQw);
            sendDirect(data + pos, chunkQw, m_vif1PendingDirectHl);
            pos += chunkQw * 16u;
            m_vif1PendingDirectQwc -= chunkQw;
            continue;
        }

        uint32_t cmd;
        memcpy(&cmd, data + pos, 4);
        pos += 4;

        uint8_t opcode = (cmd >> 24) & 0x7F;
        uint16_t imm = cmd & 0xFFFF;
        uint8_t num = (cmd >> 16) & 0xFF;
        const bool irq = (cmd & 0x80000000u) != 0u;
        if (countHier)
        {
            if ((opcode & 0x60) == 0x60)
                ++hierUnpacks;
            else if (opcode == VIF_DIRECT || opcode == VIF_DIRECTHL)
                ++hierDirects;
            else if (opcode < 128u)
                ++hierOps[opcode];
            if (opcode == VIF_MSCAL || opcode == VIF_MSCALF || opcode == VIF_MSCNT)
            {
                ++hierMscalTotal;
                const int pc = (opcode == VIF_MSCNT) ? -1 : static_cast<int>(imm) * 8;
                bool known = false;
                for (int i = 0; i < hierMscalN; ++i)
                    known = known || hierMscalPc[i] == pc;
                if (!known && hierMscalN < 8)
                    hierMscalPc[hierMscalN++] = pc;
            }
        }

        // Track most-recent command for VIFn_CODE emulation.
        vif1_regs.code = cmd;
        vif1_regs.num = num;
        if (irq)
            vif1_regs.stat |= (1u << 11); // INT

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif1_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_OFFSET)
        {
            // VIF double-buffer setup. OFFSET clears DBF and resets TOPS to BASE.
            // Do not rewrite BASE from the previous TOPS value.
            vif1_regs.ofst = imm & 0x3FFu;
            vif1_regs.tops = vif1_regs.base & 0x3FFu;
            vif1_regs.stat &= ~(1u << 7); // clear DBF
            continue;
        }
        else if (opcode == VIF_BASE)
        {
            // BASE only updates the base register. TOPS changes on OFFSET/MSCAL.
            vif1_regs.base = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            // ITOP VIFcode writes pending ITOPS; VU XITOP observes it after MSCAL/MSCNT.
            vif1_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif1_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MSKPATH3)
        {
            if (vu1stage::Ops *record = vu1stage::t_record)
            {
                const uint8_t masked = (imm & 0x8000u) != 0u ? 1u : 0u;
                record->put(vu1stage::kMskPath3, &masked, 1u);
                continue;
            }
            // VIF command docs: MSKPATH3 uses IMMEDIATE bit 15.
            const bool wasMasked = m_path3Masked;
            m_path3Masked = (imm & 0x8000u) != 0u;
            if (wasMasked && !m_path3Masked)
                flushMaskedPath3Packets();
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif1_regs.mark = imm;
            vif1_regs.stat |= (1u << 6); // MRK
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_MSCAL || opcode == VIF_MSCALF)
        {
            uint32_t startPC = (uint32_t)imm * 8u;

            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            if (hierLogMatrix)
            {
                hierLogMatrix = false;
                float m[16] = {};
                const uint32_t byte = (runTop & 0x3FFu) * 16u;
                if (m_vu1Data && byte + sizeof(m) <= PS2_VU1_DATA_SIZE)
                    std::memcpy(m, m_vu1Data + byte, sizeof(m));
                std::printf("[kri] hier mscal pc %u top %u itop %u\n", startPC, runTop, runItop);
                for (int row = 0; row < 4; ++row)
                    std::printf("[kri] hier row %d %g %g %g %g\n", row, m[row * 4], m[row * 4 + 1], m[row * 4 + 2], m[row * 4 + 3]);
                if (m_vu1Code && startPC == 0u)
                {
                    static int codeDumped = 0;
                    if (codeDumped++ == 0)
                    {
                        int divs = 0, kicks = 0, mulqs = 0, ftois = 0;
                        for (uint32_t pc = 0; pc + 8u <= PS2_VU1_CODE_SIZE; pc += 8u)
                        {
                            uint32_t lower = 0u, upper = 0u;
                            std::memcpy(&lower, m_vu1Code + pc, 4u);
                            std::memcpy(&upper, m_vu1Code + pc + 4u, 4u);
                            const uint32_t opHi = (lower >> 25) & 0x7Fu;
                            if (opHi == 0x40u && (lower & 0x3Fu) == 0x38u && divs < 12)
                            {
                                std::printf("[kri] vu div %u\n", pc);
                                ++divs;
                            }
                            if (opHi == 0x40u && (lower & 0x3Fu) == 0x3Bu && divs < 20)
                                std::printf("[kri] vu waitq %u\n", pc);
                            if (opHi == 0x40u && (lower & 0x3Fu) == 0x6Cu && kicks < 8)
                            {
                                std::printf("[kri] vu kick %u\n", pc);
                                ++kicks;
                            }
                            if ((upper & 0x3Fu) == 0x1Cu && mulqs < 12)
                            {
                                std::printf("[kri] vu mulq %u %08x\n", pc, upper);
                                ++mulqs;
                            }
                            const uint32_t uop = upper & 0x3Fu;
                            if (uop >= 0x3Cu && ftois < 12)
                            {
                                const uint32_t special = (upper & 0x3u) | ((upper >> 4) & 0x7Cu);
                                if (special >= 0x14u && special <= 0x17u)
                                {
                                    std::printf("[kri] vu ftoi %u %u\n", pc, special);
                                    ++ftois;
                                }
                            }
                        }
                        for (uint32_t i = 0; i < 220u; ++i)
                        {
                            const uint32_t pc = 2960u + i * 8u;
                            uint32_t lower = 0u, upper = 0u;
                            if (pc + 8u <= PS2_VU1_CODE_SIZE)
                            {
                                std::memcpy(&lower, m_vu1Code + pc, 4u);
                                std::memcpy(&upper, m_vu1Code + pc + 4u, 4u);
                            }
                            std::printf("[kri] vu %u %08x %08x\n", pc, lower, upper);
                        }
                    }
                }
            }
            g_kriMscalPc = static_cast<int>(startPC);
            if (vu1stage::Ops *record = vu1stage::t_record)
            {
                const uint32_t args[3] = {startPC, runTop, runItop};
                record->put(vu1stage::kMscal, args, sizeof(args));
                ++record->programs;
                vu1stage::noteProgram();
                continue;
            }
            if (m_vu1MscalCallback)
                m_vu1MscalCallback(startPC, runTop, runItop);
            continue;
        }
        else if (opcode == VIF_MSCNT)
        {
            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            if (vu1stage::Ops *record = vu1stage::t_record)
            {
                const uint32_t args[2] = {runTop, runItop};
                record->put(vu1stage::kMscnt, args, sizeof(args));
                ++record->programs;
                vu1stage::noteProgram();
                continue;
            }
            if (m_vu1MscntCallback)
                m_vu1MscntCallback(runTop, runItop);
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4 > sizeBytes)
                break;
            uint32_t maskValue = 0;
            std::memcpy(&maskValue, data + pos, sizeof(maskValue));
            vif1_regs.mask = maskValue;
            pos += 4;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(vif1_regs.row, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(vif1_regs.col, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            uint32_t destAddr = (uint32_t)imm * 8u;
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            if (m_vu1Code && destAddr < PS2_VU1_CODE_SIZE && mpgBytes > 0)
            {
                uint32_t copyBytes = mpgBytes;
                if (destAddr + copyBytes > PS2_VU1_CODE_SIZE)
                    copyBytes = PS2_VU1_CODE_SIZE - destAddr;
                if (pos + copyBytes <= sizeBytes)
                {
                    if (vu1stage::Ops *record = vu1stage::t_record)
                    {
                        const size_t at = record->begin(vu1stage::kMpg);
                        record->append(&destAddr, sizeof(destAddr));
                        record->append(data + pos, copyBytes);
                        record->end(at);
                    }
                    else
                    {
                        std::memcpy(m_vu1Code + destAddr, data + pos, copyBytes);
                        markVU1CodeModified();
                    }
                }
            }
            pos += mpgBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else if (opcode == VIF_DIRECT || opcode == VIF_DIRECTHL)
        {
            uint32_t qwCount = imm;
            if (qwCount == 0)
                qwCount = 65536;
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            const bool truncated = qwCount > availableQw;
            const bool directHl = (opcode == VIF_DIRECTHL);
            if (truncated)
            {
                m_vif1PendingDirectQwc = qwCount - availableQw;
                m_vif1PendingDirectHl = directHl;
                qwCount = availableQw;
            }

            if (qwCount > 0)
                sendDirect(data + pos, qwCount, directHl);

            pos += qwCount * 16;
            if (truncated)
            {
                pos = sizeBytes;
                break;
            }
            continue;
        }
        else if ((opcode & 0x60) == 0x60)
        {
            pos += vifUnpack(vif1_regs, m_vu1Data, PS2_VU1_DATA_SIZE, true, opcode, imm, num, data + pos, sizeBytes - pos,
                             vu1stage::t_record);
            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            continue;
        }
    }
    if (countHier)
    {
        ++hierChains;
        std::printf("[kri] hier vif unpack %d direct %d mscal %d pcs", hierUnpacks, hierDirects, hierMscalTotal);
        for (int i = 0; i < hierMscalN; ++i)
            std::printf(" %d", hierMscalPc[i]);
        std::printf(" mpg %d\n", hierOps[VIF_MPG]);
    }
}
