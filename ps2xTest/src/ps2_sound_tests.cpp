#include "MiniTest.h"
#include "emulator/core/iop_memory.h"
#include "emulator/core/iop_spu2.h"
#include "emulator/imports/iop_format.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace
{
    using ps2x::iop::detail::IopCallArguments;
    using ps2x::iop::detail::iopFormat;
    using ps2x::iop::detail::IopMemory;

    constexpr uint32_t kData = 0x00130000u; // in IOP memory
    constexpr uint32_t kSample = 0x5000u;   // in sound memory, in words

    // The sound chip as an IOP driver sees it: registers and DMA. Uses core 1,
    // the one that feeds the speakers.
    struct Chip
    {
        std::unique_ptr<IopMemory> memory = std::make_unique<IopMemory>();

        void core(uint32_t offset, uint16_t value) { memory->write16(IopMemory::Spu2Base + 0x400u + offset, value); }
        void volume(uint32_t offset, uint16_t value) { memory->write16(IopMemory::Spu2Base + 0x788u + offset, value); }
        [[nodiscard]] uint16_t readCore(uint32_t offset) const { return memory->read16(IopMemory::Spu2Base + 0x400u + offset); }

        Chip()
        {
            core(0x19Au, 0xC000u); // on, not muted
            volume(0x0u, 0x3FFFu); // master
            volume(0x2u, 0x3FFFu);
        }

        std::optional<IopMemory::DmaStart> transfer(uint32_t bytes)
        {
            memory->write32(0x1F801500u, kData);
            memory->write32(0x1F801504u, (bytes / 64u) << 16u | 16u);
            memory->write32(0x1F801508u, 0x01000201u);
            return memory->takeDmaStart();
        }

        void upload(const std::vector<uint8_t> &data, uint32_t target)
        {
            (void)memory->writeRam(kData, data.data(), data.size());
            core(0x1A8u, static_cast<uint16_t>(target >> 16u));
            core(0x1AAu, static_cast<uint16_t>(target));
            (void)transfer(static_cast<uint32_t>((data.size() + 63u) & ~size_t{63u}));
            memory->spu2().finishDma(1u);
        }

        void play(uint16_t pitch, uint16_t adsr1, uint16_t adsr2)
        {
            core(0x0u, 0x3FFFu); // left full, right silent
            core(0x2u, 0u);
            core(0x4u, pitch);
            core(0x6u, adsr1);
            core(0x8u, adsr2);
            core(0x1C0u, static_cast<uint16_t>(kSample >> 16u));
            core(0x1C2u, static_cast<uint16_t>(kSample));
            core(0x188u, 1u);
            core(0x190u, 1u);
            core(0x198u, 0x0C00u);
            core(0x1A0u, 1u);
        }

        std::vector<int16_t> run(size_t samples)
        {
            memory->spu2().output().clear();
            for (size_t i = 0; i < samples; ++i)
                memory->spu2().tick();
            return memory->spu2().output();
        }
    };

    std::vector<uint8_t> block(uint8_t header, uint8_t flags, uint8_t nibbles)
    {
        std::vector<uint8_t> data(16u, nibbles);
        data[0] = header;
        data[1] = flags;
        return data;
    }

    bool near(int value, int wanted, int tolerance)
    {
        return std::abs(value - wanted) <= tolerance;
    }
}

void register_ps2_sound_tests()
{
    MiniTest::Case("PS2Sound", [](TestCase &tc)
    {
        tc.Run("a looping voice plays its sample and fades when released", [](TestCase &t)
        {
            Chip chip;
            std::vector<uint8_t> sample = block(0x01u, 0x04u, 0x44u); // loop start; 0x4000 >> 1
            const std::vector<uint8_t> end = block(0x01u, 0x03u, 0x44u);
            sample.insert(sample.end(), end.begin(), end.end());
            chip.upload(sample, kSample);
            t.Equals(static_cast<uint32_t>(chip.memory->spu2().memory()[kSample + 1u]), 0x4444u, "DMA should reach sound memory");

            chip.play(0x1000u, 0x000Fu, 0x1FC0u); // fastest attack, full sustain, fastest release
            const std::vector<int16_t> sound = chip.run(400u);
            t.IsTrue(near(sound[2u * 300u], 0x2000, 64), "the voice should reach its sample's level, got " + std::to_string(sound[600u]));
            t.IsTrue(std::all_of(sound.begin() + 200, sound.end(), [&, i = 0](int16_t value) mutable
                                 { return (i++ & 1) != 0 ? value == 0 : near(value, 0x2000, 64); }),
                     "a constant sample should loop without a seam, on the left only");
            t.Equals(static_cast<uint32_t>(chip.readCore(0x340u) & 1u), 1u, "passing the sample's end should set its flag");

            chip.core(0x1A4u, 1u);
            t.Equals(static_cast<int>(chip.run(200u)[398u]), 0, "a released voice should fall silent");
        });

        tc.Run("ADPCM prediction and the end of a sample", [](TestCase &t)
        {
            Chip chip;
            std::vector<uint8_t> sample = block(0x1Cu, 0x00u, 0x00u); // filter 1: each sample is 60/64 of the last
            sample[0] = 0x10u;
            sample[2] = 0x04u; // 0x4000, then nothing
            const std::vector<uint8_t> end = block(0x0Cu, 0x01u, 0x00u);
            sample.insert(sample.end(), end.begin(), end.end());
            chip.upload(sample, kSample);
            chip.play(0x1000u, 0x000Fu, 0x1FC0u);
            const std::vector<int16_t> sound = chip.run(300u);

            // The interpolator spreads the first sample; from there on the
            // ratio of neighbours is that of the filter.
            size_t peak = 0u;
            for (size_t i = 0; i < 150u; ++i)
                if (sound[i * 2u] > sound[peak * 2u])
                    peak = i;
            t.IsTrue(sound[peak * 2u] > 0x3000, "the first sample should be heard");
            bool decays = true;
            for (size_t i = peak + 3u; i < peak + 20u; ++i)
                decays = decays && near(sound[i * 2u + 2u], sound[i * 2u] * 60 / 64, 6);
            t.IsTrue(decays, "filter 1 should decay by 60/64 per sample");
            t.Equals(static_cast<int>(sound[598u]), 0, "a sample without a loop should end");
        });

        tc.Run("streamed input plays 256 left samples, then 256 right ones", [](TestCase &t)
        {
            Chip chip;
            std::vector<int16_t> pcm(1024u);
            for (int i = 0; i < 1024; ++i)
                pcm[i] = static_cast<int16_t>((i & 0x100) != 0 ? -1000 - (i & 0xFF) : 1000 + (i & 0xFF) + (i >> 9) * 256);
            (void)chip.memory->writeRam(kData, pcm.data(), 2048u);
            chip.volume(0xCu, 0x7FFFu);
            chip.volume(0xEu, 0x7FFFu);
            chip.core(0x198u, 0x00C0u);
            chip.core(0x1B0u, 2u);
            t.IsFalse(chip.transfer(2048u).has_value(), "a stream should finish when it has played, not after a delay");

            const std::vector<int16_t> sound = chip.run(512u);
            bool left = true, right = true;
            for (int i = 0; i < 512; ++i)
            {
                left = left && near(sound[i * 2], 1000 + i, 2);
                right = right && near(sound[i * 2 + 1], -1000 - (i & 0xFF), 2);
            }
            t.IsTrue(left, "the left channel should play in order");
            t.IsTrue(right, "the right channel should play in order");
            t.Equals(chip.memory->spu2().takeFinishedStreams(), 2u, "the core should report the finished stream");
            t.Equals(chip.memory->spu2().takeFinishedStreams(), 0u, "and report it once");
        });

        tc.Run("playing past the marked address raises the interrupt", [](TestCase &t)
        {
            Chip chip;
            std::vector<uint8_t> sample = block(0x0Cu, 0x00u, 0x00u);
            const std::vector<uint8_t> end = block(0x0Cu, 0x01u, 0x00u);
            sample.insert(sample.end(), end.begin(), end.end());
            chip.upload(sample, kSample);
            (void)chip.memory->spu2().takeInterrupt();
            chip.core(0x19Cu, 0u);
            chip.core(0x19Eu, static_cast<uint16_t>(kSample + 8u));
            chip.core(0x19Au, 0xC040u);
            chip.play(0x1000u, 0x000Fu, 0x1FC0u);
            (void)chip.run(10u);
            t.IsFalse(chip.memory->spu2().takeInterrupt(), "the first block should not raise it");
            (void)chip.run(40u);
            t.IsTrue(chip.memory->spu2().takeInterrupt(), "the marked second block should");
        });

        tc.Run("IOP memory is reused after it is freed", [](TestCase &t)
        {
            IopMemory memory;
            const uint32_t total = memory.totalFreeMemory();
            const uint32_t half = memory.maxFreeMemory() / 2u;
            for (int i = 0; i < 20; ++i)
            {
                const uint32_t block = memory.allocate(half + 0x1000u);
                t.IsTrue(block != 0u, "a freed block should be available again");
                t.IsTrue(memory.freeAllocation(block), "an allocated block should be freeable");
            }
            const uint32_t first = memory.allocate(0x100u), second = memory.allocate(0x100u), third = memory.allocate(0x100u);
            t.IsTrue(first < second && second < third, "blocks should be handed out lowest first");
            (void)memory.freeAllocation(second);
            t.Equals(memory.allocate(0x100u), second, "a gap between blocks should be filled");
            for (const uint32_t block : {first, second, third})
                (void)memory.freeAllocation(block);
            t.Equals(memory.totalFreeMemory(), total, "nothing should be lost");
        });

        tc.Run("IOP printf formats its arguments", [](TestCase &t)
        {
            IopMemory memory;
            const char format[] = "%s: %d %5u|%-4x|%04X %c %%", name[] = "snd";
            (void)memory.writeRam(0x1000u, format, sizeof(format));
            (void)memory.writeRam(0x2000u, name, sizeof(name));
            const uint32_t values[] = {0x2000u, static_cast<uint32_t>(-7), 42u, 0xABu, 0xCDu, 'k'};
            (void)memory.writeRam(0x3000u, values, sizeof(values));
            t.Equals(iopFormat(memory, 0x1000u, IopCallArguments(memory, 0x3000u)), std::string("snd: -7    42|ab  |00CD k %"),
                     "the text should match the C library's");
        });
    });
}
