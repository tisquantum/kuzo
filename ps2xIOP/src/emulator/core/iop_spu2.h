#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace ps2x::iop::detail
{
    // The SPU2 sound chip: 2 MB of sound memory and two cores of 24 ADPCM
    // voices, each core with a reverb unit and one streamed PCM input. Core 0
    // plays into core 1, whose output is the speaker signal at 48 kHz.
    // Addresses inside the chip count 16-bit words.
    class IopSpu2
    {
    public:
        static constexpr uint32_t SampleRate = 48000u;
        static constexpr uint32_t CyclesPerSample = 768u; // of the 36.864 MHz IOP clock
        static constexpr int Irq = 9;

        explicit IopSpu2(std::span<uint8_t> iopRam);

        void reset();

        // Offsets are relative to 0x1F900000.
        [[nodiscard]] uint16_t read(uint32_t offset) const;
        void write(uint32_t offset, uint16_t value);

        // Starts a transfer of one core's DMA channel. Returns the cycles until
        // it completes, or 0 when the core pulls the data as it plays (completion
        // then shows up in takeFinishedStreams).
        [[nodiscard]] uint64_t startDma(uint32_t core, uint32_t iopAddress, uint32_t bytes, bool toSpu);
        void stopDma(uint32_t core);
        // The transfer's completion interrupt is being delivered.
        void finishDma(uint32_t core);
        [[nodiscard]] bool streaming(uint32_t core) const { return m_cores[core].streamActive; }
        [[nodiscard]] uint32_t dmaAddress(uint32_t core) const { return m_cores[core].dmaAddress; }

        void tick(); // one output sample

        [[nodiscard]] uint32_t takeFinishedStreams(); // bit per core
        [[nodiscard]] bool takeInterrupt();
        [[nodiscard]] std::vector<int16_t> &output() { return m_output; } // left, right, ...
        [[nodiscard]] std::span<const uint16_t> memory() const { return m_memory; }

        struct Stats
        {
            uint64_t samples = 0, keyOns = 0, dmaBytes = 0, streamBytes = 0, streamUnderruns = 0, interrupts = 0;
        };
        [[nodiscard]] const Stats &stats() const { return m_stats; }

    private:
        static constexpr uint32_t kWords = 1024u * 1024u;
        static constexpr uint32_t kWordMask = kWords - 1u;
        static constexpr uint32_t kVoices = 24u;

        // One step of the chip's volume generator, shared by the voice envelope
        // and the volume sweeps.
        struct Ramp
        {
            uint32_t counter = 0;
            void step(int32_t &level, uint32_t rate, bool exponential, bool decrease, bool negative);
        };

        struct Volume
        {
            uint16_t reg = 0;
            int32_t level = 0;
            Ramp ramp;
            void write(uint16_t value);
            void tick();
        };

        enum class Phase : uint8_t
        {
            Off,
            Attack,
            Decay,
            Sustain,
            Release,
        };

        struct Voice
        {
            Volume left, right;
            uint16_t pitch = 0, adsr1 = 0, adsr2 = 0;
            uint32_t start = 0, loop = 0, next = 0;
            bool loopFixed = false; // the loop address was set by the driver, not by the sample
            bool endAfterBlock = false;
            Phase phase = Phase::Off;
            int32_t envelope = 0;
            Ramp ramp;
            uint32_t counter = 0;            // 1/4096 samples into the block
            int32_t history1 = 0, history2 = 0;
            std::array<int16_t, 31> samples{}; // the last 3 of the previous block, then 28
            int32_t out = 0;
        };

        struct Reverb
        {
            uint32_t position = 0;
            std::array<int32_t, 128> inLeft{}, inRight{}, outLeft{}, outRight{}; // 64-entry rings, stored twice
            uint32_t cursor = 0;
        };

        struct Core
        {
            std::array<Voice, kVoices> voices;
            uint32_t pitchMod = 0, noise = 0, ended = 0;
            uint32_t dryLeft = 0, dryRight = 0, wetLeft = 0, wetRight = 0;
            uint16_t mix = 0, control = 0, status = 0, streamControl = 0;
            uint32_t irqAddress = 0, transferAddress = 0, transferCursor = 0;
            Volume masterLeft, masterRight;
            Reverb reverb;
            int32_t noiseTimer = 0;
            uint16_t noiseLevel = 1;

            uint32_t dmaAddress = 0;
            bool streamActive = false;
            uint32_t streamRemaining = 0;
            uint32_t streamPosition = 0;
            bool streamFilled[2] = {false, false};
            bool streamPlaying = false;
        };

        [[nodiscard]] uint16_t &reg(uint32_t core, uint32_t offset) { return m_registers[(core * 0x400u + offset) >> 1u]; }
        [[nodiscard]] uint16_t reg(uint32_t core, uint32_t offset) const { return m_registers[(core * 0x400u + offset) >> 1u]; }
        [[nodiscard]] uint16_t &coreVolume(uint32_t core, uint32_t offset) { return m_registers[(core * 0x28u + offset) >> 1u]; }
        [[nodiscard]] uint32_t address(uint32_t core, uint32_t offset) const
        {
            return ((static_cast<uint32_t>(reg(core, offset)) << 16u) | reg(core, offset + 2u)) & kWordMask;
        }

        void writeCore(uint32_t core, uint32_t offset, uint16_t value);
        void keyOn(uint32_t core, uint32_t mask);
        void keyOff(uint32_t core, uint32_t mask);
        void touch(uint32_t address, uint32_t words); // raises the address interrupt
        void store(uint32_t address, int32_t sample);
        void fillStream(uint32_t core, uint32_t half);
        void decodeBlock(uint32_t core, uint32_t index);
        void tickVoice(uint32_t core, uint32_t index, int32_t modulator);
        void tickEnvelope(Voice &voice);
        void tickNoise(Core &core);
        void tickReverb(uint32_t core, int32_t inLeft, int32_t inRight, int32_t &outLeft, int32_t &outRight);
        void runReverb(uint32_t core, int32_t inLeft, int32_t inRight, int32_t &outLeft, int32_t &outRight);
        void mixCore(uint32_t core, int32_t extLeft, int32_t extRight, int32_t &left, int32_t &right);

        std::span<uint8_t> m_iopRam;
        std::vector<uint16_t> m_memory;
        std::array<uint16_t, 0x400> m_registers{};
        std::array<Core, 2> m_cores;
        std::vector<int16_t> m_output;
        bool m_irqEnabled = false;
        bool m_interrupt = false;
        uint32_t m_finishedStreams = 0;
        uint32_t m_capture = 0;     // position in the 512-word output buffers
        Stats m_stats;
    };
}
