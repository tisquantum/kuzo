#include "iop_spu2.h"

#include <algorithm>
#include <cstring>

namespace ps2x::iop::detail
{
    namespace
    {
#include "iop_spu2_tables.inc"

        // Core register offsets.
        constexpr uint32_t kVoiceEnd = 0x180u;
        constexpr uint32_t kPitchMod = 0x180u, kNoise = 0x184u;
        constexpr uint32_t kDryLeft = 0x188u, kWetLeft = 0x18Cu, kDryRight = 0x190u, kWetRight = 0x194u;
        constexpr uint32_t kMix = 0x198u, kControl = 0x19Au, kIrqAddress = 0x19Cu;
        constexpr uint32_t kKeyOn = 0x1A0u, kKeyOff = 0x1A4u, kTransferAddress = 0x1A8u;
        constexpr uint32_t kData = 0x1ACu, kStreamControl = 0x1B0u;
        constexpr uint32_t kAddresses = 0x1C0u, kAddressesEnd = 0x2E0u;
        constexpr uint32_t kReverbStart = 0x2E0u, kReverbEnd = 0x33Cu;
        constexpr uint32_t kEnded = 0x340u, kStatus = 0x344u;
        // Reverb addresses.
        constexpr uint32_t dAPF1 = 0x2E4u, dAPF2 = 0x2E8u, mLSAME = 0x2ECu, mRSAME = 0x2F0u,
                           mLCOMB1 = 0x2F4u, mRCOMB1 = 0x2F8u, mLCOMB2 = 0x2FCu, mRCOMB2 = 0x300u,
                           dLSAME = 0x304u, dRSAME = 0x308u, mLDIFF = 0x30Cu, mRDIFF = 0x310u,
                           mLCOMB3 = 0x314u, mRCOMB3 = 0x318u, mLCOMB4 = 0x31Cu, mRCOMB4 = 0x320u,
                           dLDIFF = 0x324u, dRDIFF = 0x328u, mLAPF1 = 0x32Cu, mRAPF1 = 0x330u,
                           mLAPF2 = 0x334u, mRAPF2 = 0x338u;
        // Volumes; core 1 follows 0x28 bytes behind core 0.
        constexpr uint32_t kVolumes = 0x760u, kVolumesEnd = 0x7B0u, kVolumeStride = 0x28u;
        constexpr uint32_t kMasterLeft = 0x760u, kMasterRight = 0x762u, kReverbOutLeft = 0x764u, kReverbOutRight = 0x766u,
                           kExternalLeft = 0x768u, kExternalRight = 0x76Au, kStreamLeft = 0x76Cu, kStreamRight = 0x76Eu,
                           kMasterLeftNow = 0x770u, kMasterRightNow = 0x772u,
                           vIIR = 0x774u, vCOMB1 = 0x776u, vCOMB2 = 0x778u, vCOMB3 = 0x77Au, vCOMB4 = 0x77Cu,
                           vWALL = 0x77Eu, vAPF1 = 0x780u, vAPF2 = 0x782u, vLIN = 0x784u, vRIN = 0x786u;
        constexpr uint32_t kInterruptInfo = 0x7C2u;

        constexpr uint16_t kEnable = 0x8000u, kUnmute = 0x4000u, kReverbWrite = 0x80u, kIrqEnable = 0x40u, kTransferMode = 0x30u;
        constexpr uint16_t kReady = 0x80u, kBusy = 0x400u;

        // Mixer switches of a core.
        enum : uint16_t
        {
            kExternalWetRight = 1u << 0u,
            kExternalWetLeft = 1u << 1u,
            kExternalDryRight = 1u << 2u,
            kExternalDryLeft = 1u << 3u,
            kStreamWetRight = 1u << 4u,
            kStreamWetLeft = 1u << 5u,
            kStreamDryRight = 1u << 6u,
            kStreamDryLeft = 1u << 7u,
            kVoicesWetRight = 1u << 8u,
            kVoicesWetLeft = 1u << 9u,
            kVoicesDryRight = 1u << 10u,
            kVoicesDryLeft = 1u << 11u,
        };

        constexpr uint32_t kStreamBuffer = 0x2000u; // 0x400 words per core: left, right
        constexpr uint32_t kHalf = 0x100u;

        int32_t clamp16(int32_t value)
        {
            return std::clamp(value, -0x8000, 0x7FFF);
        }

        int32_t scale(int32_t sample, int32_t volume)
        {
            return static_cast<int32_t>((static_cast<int64_t>(sample) * volume) >> 15);
        }

        void setHalf(uint32_t &target, uint32_t offset, uint16_t value) // low half first, voice masks
        {
            target = (offset & 2u) == 0u ? (target & 0xFFFF0000u) | value
                                         : (target & 0x0000FFFFu) | (static_cast<uint32_t>(value & 0xFFu) << 16u);
        }

        void setAddress(uint32_t &target, bool high, uint16_t value)
        {
            target = high ? (target & 0xFFFFu) | (static_cast<uint32_t>(value & 0xFu) << 16u)
                          : (target & 0xF0000u) | value;
        }
    }

    IopSpu2::IopSpu2(std::span<uint8_t> iopRam)
        : m_iopRam(iopRam), m_memory(kWords)
    {
        reset();
    }

    void IopSpu2::reset()
    {
        std::fill(m_memory.begin(), m_memory.end(), uint16_t{0});
        m_registers.fill(0u);
        m_cores = {};
        m_output.clear();
        m_irqEnabled = false;
        m_interrupt = false;
        m_finishedStreams = 0u;
        m_capture = 0u;
        m_stats = {};
    }

    void IopSpu2::Ramp::step(int32_t &level, uint32_t rate, bool exponential, bool decrease, bool negative)
    {
        const uint32_t shift = rate >> 2u;
        int32_t change = 7 - static_cast<int32_t>(rate & 3u);
        if (decrease != negative)
            change = ~change;
        change *= 1 << (shift < 11u ? 11u - shift : 0u);
        uint32_t increment = 0x8000u >> (shift > 11u ? shift - 11u : 0u);
        if (exponential && !decrease && level > 0x6000)
        {
            if (shift < 10u)
                change /= 4;
            else if (shift >= 11u)
                increment >>= 2u;
            else
            {
                change /= 2;
                increment >>= 1u;
            }
        }
        else if (exponential && decrease)
            change = (change * level) >> 15;
        if (rate != 0x7Fu)
            increment = std::max(increment, 1u);
        counter += increment;
        if ((counter & 0x8000u) == 0u)
            return;
        counter = 0u;
        level += change;
        if (!decrease)
            level = clamp16(level);
        else if (negative)
            level = std::clamp(level, -0x8000, 0);
        else
            level = std::max(level, 0);
    }

    void IopSpu2::Volume::write(uint16_t value)
    {
        reg = value;
        if ((value & 0x8000u) == 0u)
            level = static_cast<int16_t>(value << 1u);
        else
            ramp.counter = 0u;
    }

    void IopSpu2::Volume::tick()
    {
        if ((reg & 0x8000u) != 0u)
            ramp.step(level, reg & 0x7Fu, (reg & 0x4000u) != 0u, (reg & 0x2000u) != 0u, (reg & 0x1000u) != 0u);
    }

    uint16_t IopSpu2::read(uint32_t offset) const
    {
        offset &= ~1u;
        if (offset >= 0x800u)
            return 0u;
        if (offset >= kVolumes)
        {
            if (offset < kVolumesEnd)
            {
                const uint32_t index = (offset - kVolumes) / kVolumeStride;
                const uint32_t which = offset - index * kVolumeStride;
                if (which == kMasterLeftNow)
                    return static_cast<uint16_t>(m_cores[index].masterLeft.level);
                if (which == kMasterRightNow)
                    return static_cast<uint16_t>(m_cores[index].masterRight.level);
            }
            return m_registers[offset >> 1u];
        }
        const Core &core = m_cores[offset >> 10u];
        const uint32_t local = offset & 0x3FFu;
        if (local < kVoiceEnd)
        {
            const Voice &voice = core.voices[local >> 4u];
            switch (local & 0xFu)
            {
            case 0xAu:
                return static_cast<uint16_t>(voice.envelope);
            case 0xCu:
                return static_cast<uint16_t>(voice.left.level);
            case 0xEu:
                return static_cast<uint16_t>(voice.right.level);
            default:
                break;
            }
        }
        else if (local >= kAddresses && local < kAddressesEnd)
        {
            const Voice &voice = core.voices[(local - kAddresses) / 12u];
            switch ((local - kAddresses) % 12u)
            {
            case 0u:
                return static_cast<uint16_t>(voice.start >> 16u);
            case 2u:
                return static_cast<uint16_t>(voice.start);
            case 4u:
                return static_cast<uint16_t>(voice.loop >> 16u);
            case 6u:
                return static_cast<uint16_t>(voice.loop);
            case 8u:
                return static_cast<uint16_t>(voice.next >> 16u);
            default:
                return static_cast<uint16_t>(voice.next);
            }
        }
        else if (local == kEnded)
            return static_cast<uint16_t>(core.ended);
        else if (local == kEnded + 2u)
            return static_cast<uint16_t>(core.ended >> 16u);
        else if (local == kStatus)
            return core.status;
        else if (local == kData)
            return m_memory[core.transferCursor];
        return m_registers[offset >> 1u];
    }

    void IopSpu2::write(uint32_t offset, uint16_t value)
    {
        offset &= ~1u;
        if (offset >= 0x800u)
            return;
        if (offset < kVolumes)
        {
            writeCore(offset >> 10u, offset & 0x3FFu, value);
            return;
        }
        m_registers[offset >> 1u] = value;
        if (offset < kVolumesEnd)
        {
            const uint32_t index = (offset - kVolumes) / kVolumeStride;
            const uint32_t which = offset - index * kVolumeStride;
            if (which == kMasterLeft)
                m_cores[index].masterLeft.write(value);
            else if (which == kMasterRight)
                m_cores[index].masterRight.write(value);
        }
    }

    void IopSpu2::writeCore(uint32_t index, uint32_t offset, uint16_t value)
    {
        Core &core = m_cores[index];
        reg(index, offset) = value;
        if (offset < kVoiceEnd)
        {
            Voice &voice = core.voices[offset >> 4u];
            switch (offset & 0xFu)
            {
            case 0x0u:
                voice.left.write(value);
                break;
            case 0x2u:
                voice.right.write(value);
                break;
            case 0x4u:
                voice.pitch = value;
                break;
            case 0x6u:
                voice.adsr1 = value;
                break;
            case 0x8u:
                voice.adsr2 = value;
                break;
            case 0xAu:
                voice.envelope = static_cast<int16_t>(value);
                break;
            default:
                break;
            }
            return;
        }
        if (offset >= kAddresses && offset < kAddressesEnd)
        {
            Voice &voice = core.voices[(offset - kAddresses) / 12u];
            const uint32_t which = (offset - kAddresses) % 12u;
            if (which < 4u)
                setAddress(voice.start, which == 0u, value);
            else if (which < 8u)
            {
                setAddress(voice.loop, which == 4u, value);
                voice.loopFixed = true;
            }
            else
                setAddress(voice.next, which == 8u, value);
            return;
        }
        if (offset >= kReverbStart && offset < kReverbStart + 4u)
        {
            core.reverb.position = 0u;
            return;
        }
        switch (offset)
        {
        case kPitchMod:
        case kPitchMod + 2u:
            setHalf(core.pitchMod, offset, value);
            break;
        case kNoise:
        case kNoise + 2u:
            setHalf(core.noise, offset, value);
            break;
        case kDryLeft:
        case kDryLeft + 2u:
            setHalf(core.dryLeft, offset, value);
            break;
        case kWetLeft:
        case kWetLeft + 2u:
            setHalf(core.wetLeft, offset, value);
            break;
        case kDryRight:
        case kDryRight + 2u:
            setHalf(core.dryRight, offset, value);
            break;
        case kWetRight:
        case kWetRight + 2u:
            setHalf(core.wetRight, offset, value);
            break;
        case kMix:
            core.mix = value;
            break;
        case kControl:
            if ((value & kEnable) == 0u)
                for (Voice &voice : core.voices)
                {
                    voice.phase = Phase::Off;
                    voice.envelope = 0;
                    voice.out = 0;
                }
            if ((value & kTransferMode) == 0u)
                core.status &= static_cast<uint16_t>(~(kReady | kBusy));
            // Switching the address interrupt off acknowledges it.
            if ((value & kIrqEnable) == 0u)
                m_registers[kInterruptInfo >> 1u] &= static_cast<uint16_t>(~(4u << index));
            core.control = value;
            m_irqEnabled = ((m_cores[0].control | m_cores[1].control) & kIrqEnable) != 0u;
            break;
        case kIrqAddress:
        case kIrqAddress + 2u:
            setAddress(core.irqAddress, offset == kIrqAddress, value);
            break;
        case kKeyOn:
            keyOn(index, value);
            break;
        case kKeyOn + 2u:
            keyOn(index, static_cast<uint32_t>(value & 0xFFu) << 16u);
            break;
        case kKeyOff:
            keyOff(index, value);
            break;
        case kKeyOff + 2u:
            keyOff(index, static_cast<uint32_t>(value & 0xFFu) << 16u);
            break;
        case kTransferAddress:
        case kTransferAddress + 2u:
            setAddress(core.transferAddress, offset == kTransferAddress, value);
            core.transferCursor = core.transferAddress;
            break;
        case kData:
            touch(core.transferCursor, 1u);
            m_memory[core.transferCursor] = value;
            core.transferCursor = (core.transferCursor + 1u) & kWordMask;
            break;
        case kStreamControl:
            core.streamControl = value;
            if ((value & (1u << index)) == 0u)
            {
                core.streamPlaying = false;
                core.streamFilled[0] = core.streamFilled[1] = false;
            }
            break;
        case kEnded: // any write clears it
        case kEnded + 2u:
            core.ended = 0u;
            break;
        case kStatus:
            core.status = value;
            break;
        default:
            break;
        }
    }

    void IopSpu2::keyOn(uint32_t index, uint32_t mask)
    {
        Core &core = m_cores[index];
        core.ended &= ~mask;
        for (uint32_t i = 0; i < kVoices; ++i)
        {
            if ((mask & (1u << i)) == 0u)
                continue;
            Voice &voice = core.voices[i];
            voice.next = voice.start & ~7u;
            voice.loopFixed = false;
            voice.endAfterBlock = false;
            voice.phase = Phase::Attack;
            voice.envelope = 0;
            voice.ramp.counter = 0u;
            voice.counter = 0u;
            voice.history1 = voice.history2 = 0;
            voice.samples.fill(0);
            ++m_stats.keyOns;
            decodeBlock(index, i);
        }
    }

    void IopSpu2::keyOff(uint32_t index, uint32_t mask)
    {
        for (uint32_t i = 0; i < kVoices; ++i)
        {
            Voice &voice = m_cores[index].voices[i];
            if ((mask & (1u << i)) != 0u && voice.phase != Phase::Off)
            {
                voice.phase = Phase::Release;
                voice.ramp.counter = 0u;
            }
        }
    }

    void IopSpu2::touch(uint32_t address, uint32_t words)
    {
        if (!m_irqEnabled)
            return;
        for (uint32_t i = 0; i < 2u; ++i)
        {
            const Core &core = m_cores[i];
            if ((core.control & kIrqEnable) == 0u || core.irqAddress - address >= words)
                continue;
            uint16_t &info = m_registers[kInterruptInfo >> 1u];
            if ((info & (4u << i)) != 0u)
                continue; // still waiting for the driver
            info |= static_cast<uint16_t>(4u << i);
            m_interrupt = true;
            ++m_stats.interrupts;
        }
    }

    void IopSpu2::store(uint32_t address, int32_t sample)
    {
        touch(address, 1u);
        m_memory[address] = static_cast<uint16_t>(clamp16(sample));
    }

    uint64_t IopSpu2::startDma(uint32_t index, uint32_t iopAddress, uint32_t bytes, bool toSpu)
    {
        Core &core = m_cores[index];
        const uint32_t ramMask = static_cast<uint32_t>(m_iopRam.size()) - 1u;
        core.dmaAddress = iopAddress & ramMask;
        core.status = static_cast<uint16_t>((core.status & ~kReady) | kBusy);
        if (toSpu && (core.streamControl & (1u << index)) != 0u)
        {
            core.streamActive = true;
            core.streamRemaining = bytes;
            if (!core.streamPlaying)
            {
                core.streamPlaying = true;
                core.streamPosition = 0u;
            }
            const uint32_t playing = core.streamPosition / kHalf;
            for (const uint32_t half : {playing, playing ^ 1u})
                if (!core.streamFilled[half])
                    fillStream(index, half);
            return 0u;
        }
        m_stats.dmaBytes += bytes;
        uint32_t cursor = core.transferCursor;
        for (uint32_t i = 0; i < bytes / 2u; ++i)
        {
            uint8_t *ram = m_iopRam.data() + ((core.dmaAddress + i * 2u) & ramMask & ~1u);
            touch(cursor, 1u);
            if (toSpu)
                std::memcpy(&m_memory[cursor], ram, 2u);
            else
                std::memcpy(ram, &m_memory[cursor], 2u);
            cursor = (cursor + 1u) & kWordMask;
        }
        core.transferCursor = cursor;
        core.dmaAddress = (core.dmaAddress + bytes) & ramMask;
        return std::max<uint64_t>(bytes / 2u, 64u);
    }

    void IopSpu2::stopDma(uint32_t core)
    {
        m_cores[core].streamActive = false;
        m_cores[core].streamRemaining = 0u;
    }

    void IopSpu2::finishDma(uint32_t core)
    {
        m_cores[core].status = static_cast<uint16_t>((m_cores[core].status & ~kBusy) | kReady);
    }

    // The stream arrives as 256 left samples, then 256 right ones.
    void IopSpu2::fillStream(uint32_t index, uint32_t half)
    {
        Core &core = m_cores[index];
        if (!core.streamActive || core.streamRemaining == 0u)
            return;
        const uint32_t ramMask = static_cast<uint32_t>(m_iopRam.size()) - 1u;
        const uint32_t base = kStreamBuffer + index * 0x400u + half * kHalf;
        const uint32_t bytes = std::min(core.streamRemaining, kHalf * 4u);
        for (uint32_t i = 0; i < kHalf * 2u; ++i)
        {
            const uint32_t target = base + (i < kHalf ? i : 0x200u + i - kHalf);
            touch(target, 1u);
            if (i * 2u < bytes)
                std::memcpy(&m_memory[target], m_iopRam.data() + ((core.dmaAddress + i * 2u) & ramMask & ~1u), 2u);
            else
                m_memory[target] = 0u;
        }
        core.dmaAddress = (core.dmaAddress + bytes) & ramMask;
        core.streamRemaining -= bytes;
        core.streamFilled[half] = true;
        m_stats.streamBytes += bytes;
        if (core.streamRemaining == 0u)
        {
            core.streamActive = false;
            m_finishedStreams |= 1u << index;
        }
    }

    void IopSpu2::decodeBlock(uint32_t index, uint32_t voiceIndex)
    {
        static constexpr int32_t kFilter1[5] = {0, 60, 115, 98, 122};
        static constexpr int32_t kFilter2[5] = {0, 0, -52, -55, -60};
        Voice &voice = m_cores[index].voices[voiceIndex];
        const uint32_t block = voice.next & kWordMask & ~7u;
        touch(block, 8u);
        const uint16_t header = m_memory[block];
        uint32_t shift = header & 0xFu;
        if (shift > 12u)
            shift = 9u;
        const uint32_t filter = std::min<uint32_t>((header >> 4u) & 0xFu, 4u);
        const uint32_t flags = header >> 8u;
        if ((flags & 4u) != 0u && !voice.loopFixed)
            voice.loop = block;

        std::copy(voice.samples.end() - 3, voice.samples.end(), voice.samples.begin());
        for (uint32_t i = 0; i < 28u; ++i)
        {
            const uint32_t nibble = (m_memory[block + 1u + i / 4u] >> ((i & 3u) * 4u)) & 0xFu;
            int32_t sample = static_cast<int16_t>(nibble << 12u) >> shift;
            sample += (voice.history1 * kFilter1[filter] + voice.history2 * kFilter2[filter] + 32) >> 6;
            sample = clamp16(sample);
            voice.history2 = voice.history1;
            voice.history1 = sample;
            voice.samples[3u + i] = static_cast<int16_t>(sample);
        }
        voice.next = (block + 8u) & kWordMask;
        voice.endAfterBlock = false;
        if ((flags & 1u) != 0u)
        {
            m_cores[index].ended |= 1u << voiceIndex;
            voice.next = voice.loop & ~7u;
            voice.endAfterBlock = (flags & 2u) == 0u;
        }
    }

    void IopSpu2::tickEnvelope(Voice &voice)
    {
        const int32_t sustainLevel = static_cast<int32_t>((voice.adsr1 & 0xFu) + 1u) * 0x800;
        switch (voice.phase)
        {
        case Phase::Attack:
            voice.ramp.step(voice.envelope, (voice.adsr1 >> 8u) & 0x7Fu, (voice.adsr1 & 0x8000u) != 0u, false, false);
            if (voice.envelope >= 0x7FFF)
            {
                // The highest sustain level is above the peak: no decay then.
                voice.phase = voice.envelope <= sustainLevel ? Phase::Sustain : Phase::Decay;
                voice.ramp.counter = 0u;
            }
            break;
        case Phase::Decay:
            voice.ramp.step(voice.envelope, ((voice.adsr1 >> 4u) & 0xFu) << 2u, true, true, false);
            if (voice.envelope <= sustainLevel)
            {
                voice.phase = Phase::Sustain;
                voice.ramp.counter = 0u;
            }
            break;
        case Phase::Sustain:
            voice.ramp.step(voice.envelope, (voice.adsr2 >> 6u) & 0x7Fu, (voice.adsr2 & 0x8000u) != 0u,
                            (voice.adsr2 & 0x4000u) != 0u, false);
            break;
        case Phase::Release:
        {
            const uint32_t shift = voice.adsr2 & 0x1Fu;
            if (shift != 0x1Fu)
                voice.ramp.step(voice.envelope, shift << 2u, (voice.adsr2 & 0x20u) != 0u, true, false);
            if (voice.envelope <= 0)
                voice.phase = Phase::Off;
            break;
        }
        case Phase::Off:
            break;
        }
    }

    void IopSpu2::tickVoice(uint32_t index, uint32_t voiceIndex, int32_t modulator)
    {
        Core &core = m_cores[index];
        Voice &voice = core.voices[voiceIndex];
        voice.left.tick();
        voice.right.tick();
        if (voice.phase == Phase::Off)
        {
            voice.out = 0;
            return;
        }

        int32_t sample;
        if ((core.noise & (1u << voiceIndex)) != 0u)
            sample = static_cast<int16_t>(core.noiseLevel);
        else
        {
            const int16_t *s = &voice.samples[voice.counter >> 12u];
            const uint32_t i = (voice.counter >> 4u) & 0xFFu;
            sample = ((kGauss[0xFFu - i] * s[0]) >> 15) + ((kGauss[0x1FFu - i] * s[1]) >> 15) +
                     ((kGauss[0x100u + i] * s[2]) >> 15) + ((kGauss[i] * s[3]) >> 15);
        }
        voice.out = scale(sample, voice.envelope);
        tickEnvelope(voice);

        int32_t step = voice.pitch;
        if (voiceIndex != 0u && (core.pitchMod & (1u << voiceIndex)) != 0u)
            step = ((static_cast<int16_t>(voice.pitch) * (modulator + 0x8000)) >> 15) & 0xFFFF;
        voice.counter += static_cast<uint32_t>(std::min(step, 0x4000));
        if (voice.counter >= 28u << 12u)
        {
            voice.counter -= 28u << 12u;
            if (voice.endAfterBlock)
            {
                voice.phase = Phase::Off;
                voice.envelope = 0;
                return;
            }
            decodeBlock(index, voiceIndex);
        }
    }

    void IopSpu2::tickNoise(Core &core)
    {
        core.noiseTimer -= 4 + ((core.control >> 8u) & 3u);
        if (core.noiseTimer >= 0)
            return;
        const uint32_t level = core.noiseLevel;
        const uint32_t parity = ((level >> 15u) ^ (level >> 12u) ^ (level >> 11u) ^ (level >> 10u) ^ 1u) & 1u;
        core.noiseLevel = static_cast<uint16_t>((level << 1u) | parity);
        const int32_t reload = 0x20000 >> ((core.control >> 10u) & 0xFu);
        core.noiseTimer += reload;
        if (core.noiseTimer < 0)
            core.noiseTimer += reload;
    }

    void IopSpu2::runReverb(uint32_t index, int32_t inLeft, int32_t inRight, int32_t &outLeft, int32_t &outRight)
    {
        Core &core = m_cores[index];
        const uint32_t start = address(index, kReverbStart);
        const uint32_t end = ((static_cast<uint32_t>(reg(index, kReverbEnd)) << 16u) | 0xFFFFu) & kWordMask;
        outLeft = outRight = 0;
        if (end <= start)
            return;
        const uint32_t size = end - start + 1u;
        uint32_t &position = core.reverb.position;
        position = position + 1u < size ? position + 1u : 0u;

        const auto at = [&](uint32_t offset, int32_t extra = 0) -> uint32_t
        {
            int64_t where = (static_cast<int64_t>(position) + offset + extra) % size;
            if (where < 0)
                where += size;
            return start + static_cast<uint32_t>(where);
        };
        const auto pointer = [&](uint32_t registerOffset)
        { return address(index, registerOffset); };
        const auto load = [&](uint32_t where)
        {
            touch(where, 1u);
            return static_cast<int32_t>(static_cast<int16_t>(m_memory[where]));
        };
        const auto volume = [&](uint32_t registerOffset)
        { return static_cast<int32_t>(static_cast<int16_t>(coreVolume(index, registerOffset))); };
        const bool writes = (core.control & kReverbWrite) != 0u;
        const auto save = [&](uint32_t where, int32_t sample)
        {
            if (writes)
                store(where, sample);
        };

        const int32_t wall = volume(vWALL), iir = volume(vIIR);
        const auto reflect = [&](uint32_t target, uint32_t source, int32_t input)
        {
            const int32_t before = load(at(pointer(target), -1));
            const int32_t sum = input + scale(load(at(pointer(source))), wall) - before;
            save(at(pointer(target)), scale(sum, iir) + before);
        };
        inLeft = scale(inLeft, volume(vLIN));
        inRight = scale(inRight, volume(vRIN));
        reflect(mLSAME, dLSAME, inLeft);
        reflect(mRSAME, dRSAME, inRight);
        reflect(mLDIFF, dRDIFF, inLeft);
        reflect(mRDIFF, dLDIFF, inRight);

        const int32_t comb[4] = {volume(vCOMB1), volume(vCOMB2), volume(vCOMB3), volume(vCOMB4)};
        const auto echo = [&](uint32_t a, uint32_t b, uint32_t c, uint32_t d)
        {
            return clamp16(scale(load(at(pointer(a))), comb[0]) + scale(load(at(pointer(b))), comb[1]) +
                           scale(load(at(pointer(c))), comb[2]) + scale(load(at(pointer(d))), comb[3]));
        };
        const auto allPass = [&](int32_t sample, uint32_t target, uint32_t distance, int32_t gain)
        {
            const int32_t delayed = load(at(pointer(target), -static_cast<int32_t>(pointer(distance))));
            sample = clamp16(sample - scale(delayed, gain));
            save(at(pointer(target)), sample);
            return clamp16(scale(sample, gain) + delayed);
        };
        const int32_t gain1 = volume(vAPF1), gain2 = volume(vAPF2);
        outLeft = allPass(allPass(echo(mLCOMB1, mLCOMB2, mLCOMB3, mLCOMB4), mLAPF1, dAPF1, gain1), mLAPF2, dAPF2, gain2);
        outRight = allPass(allPass(echo(mRCOMB1, mRCOMB2, mRCOMB3, mRCOMB4), mRAPF1, dAPF1, gain1), mRAPF2, dAPF2, gain2);
    }

    // The reverb runs at half the sample rate, behind and ahead of a filter.
    void IopSpu2::tickReverb(uint32_t index, int32_t inLeft, int32_t inRight, int32_t &outLeft, int32_t &outRight)
    {
        Reverb &reverb = m_cores[index].reverb;
        const auto put = [&](std::array<int32_t, 128> &ring, int32_t sample)
        { ring[reverb.cursor] = ring[reverb.cursor + 64u] = sample; };
        const auto filter = [&](const std::array<int32_t, 128> &ring)
        {
            // Oldest of the last 39 samples first.
            const int32_t *s = &ring[reverb.cursor + 64u - 38u];
            int64_t sum = static_cast<int64_t>(s[19]) * kReverbFir[19];
            for (uint32_t i = 0; i < 39u; i += 2u)
                sum += static_cast<int64_t>(s[i]) * kReverbFir[i];
            return static_cast<int32_t>(sum >> 15);
        };
        reverb.cursor = (reverb.cursor + 1u) & 63u;
        put(reverb.inLeft, inLeft);
        put(reverb.inRight, inRight);
        int32_t left = 0, right = 0;
        if ((reverb.cursor & 1u) == 0u)
            runReverb(index, clamp16(filter(reverb.inLeft)), clamp16(filter(reverb.inRight)), left, right);
        put(reverb.outLeft, left * 2); // every other sample is zero
        put(reverb.outRight, right * 2);
        outLeft = clamp16(filter(reverb.outLeft));
        outRight = clamp16(filter(reverb.outRight));
    }

    void IopSpu2::mixCore(uint32_t index, int32_t extLeft, int32_t extRight, int32_t &left, int32_t &right)
    {
        Core &core = m_cores[index];
        core.masterLeft.tick();
        core.masterRight.tick();
        tickNoise(core);

        int32_t dryL = 0, dryR = 0, wetL = 0, wetR = 0, modulator = 0;
        for (uint32_t i = 0; i < kVoices; ++i)
        {
            tickVoice(index, i, modulator);
            const Voice &voice = core.voices[i];
            modulator = voice.out;
            if (voice.out == 0)
                continue;
            const uint32_t bit = 1u << i;
            const int32_t l = scale(voice.out, voice.left.level), r = scale(voice.out, voice.right.level);
            dryL += (core.dryLeft & bit) != 0u ? l : 0;
            dryR += (core.dryRight & bit) != 0u ? r : 0;
            wetL += (core.wetLeft & bit) != 0u ? l : 0;
            wetR += (core.wetRight & bit) != 0u ? r : 0;
        }
        dryL = clamp16(dryL);
        dryR = clamp16(dryR);
        wetL = clamp16(wetL);
        wetR = clamp16(wetR);

        int32_t inL = 0, inR = 0;
        if (core.streamPlaying)
        {
            const uint32_t base = kStreamBuffer + index * 0x400u + core.streamPosition;
            const uint32_t half = core.streamPosition / kHalf;
            touch(base, 1u);
            touch(base + 0x200u, 1u);
            if (core.streamFilled[half])
            {
                inL = scale(static_cast<int16_t>(m_memory[base]), static_cast<int16_t>(coreVolume(index, kStreamLeft)));
                inR = scale(static_cast<int16_t>(m_memory[base + 0x200u]), static_cast<int16_t>(coreVolume(index, kStreamRight)));
            }
            core.streamPosition = (core.streamPosition + 1u) % (kHalf * 2u);
            if (core.streamPosition % kHalf == 0u)
            {
                if (!core.streamFilled[half])
                    ++m_stats.streamUnderruns;
                core.streamFilled[half] = false;
                fillStream(index, half);
                if (!core.streamFilled[0] && !core.streamFilled[1] && !core.streamActive)
                    core.streamPlaying = false;
            }
        }
        extLeft = scale(extLeft, static_cast<int16_t>(coreVolume(index, kExternalLeft)));
        extRight = scale(extRight, static_cast<int16_t>(coreVolume(index, kExternalRight)));

        const auto on = [&](uint16_t bit, int32_t sample)
        { return (core.mix & bit) != 0u ? sample : 0; };
        const int32_t voicesL = dryL, voicesR = dryR, voicesWetL = wetL, voicesWetR = wetR;
        wetL = clamp16(on(kVoicesWetLeft, wetL) + on(kStreamWetLeft, inL) + on(kExternalWetLeft, extLeft));
        wetR = clamp16(on(kVoicesWetRight, wetR) + on(kStreamWetRight, inR) + on(kExternalWetRight, extRight));
        int32_t reverbL = 0, reverbR = 0;
        tickReverb(index, wetL, wetR, reverbL, reverbR);
        left = on(kVoicesDryLeft, dryL) + on(kStreamDryLeft, inL) + on(kExternalDryLeft, extLeft) +
               scale(reverbL, static_cast<int16_t>(coreVolume(index, kReverbOutLeft)));
        right = on(kVoicesDryRight, dryR) + on(kStreamDryRight, inR) + on(kExternalDryRight, extRight) +
                scale(reverbR, static_cast<int16_t>(coreVolume(index, kReverbOutRight)));
        left = scale(clamp16(left), core.masterLeft.level);
        right = scale(clamp16(right), core.masterRight.level);
        if ((core.control & kUnmute) == 0u)
            left = right = 0;

        // The chip keeps its last 512 samples of these signals in memory.
        store(0x400u + index * 0x800u + m_capture, core.voices[1].out);
        store(0x600u + index * 0x800u + m_capture, core.voices[3].out);
        store(0x1000u + index * 0x800u + m_capture, voicesL);
        store(0x1200u + index * 0x800u + m_capture, voicesR);
        store(0x1400u + index * 0x800u + m_capture, voicesWetL);
        store(0x1600u + index * 0x800u + m_capture, voicesWetR);
    }

    void IopSpu2::tick()
    {
        int32_t left = 0, right = 0;
        mixCore(0u, 0, 0, left, right);
        store(0x800u + m_capture, left);
        store(0xA00u + m_capture, right);
        mixCore(1u, left, right, left, right);
        m_capture = (m_capture + 1u) & 0x1FFu;
        m_output.push_back(static_cast<int16_t>(left));
        m_output.push_back(static_cast<int16_t>(right));
        ++m_stats.samples;
    }

    uint32_t IopSpu2::takeFinishedStreams()
    {
        const uint32_t finished = m_finishedStreams;
        m_finishedStreams = 0u;
        return finished;
    }

    bool IopSpu2::takeInterrupt()
    {
        const bool interrupt = m_interrupt;
        m_interrupt = false;
        return interrupt;
    }
}
