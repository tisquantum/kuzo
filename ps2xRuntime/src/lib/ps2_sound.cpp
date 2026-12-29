#include "runtime/ps2_sound.h"

#include "runtime/ps2_settings.h"

#include <raylib.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

// The game makes sound in bursts: a frame's worth when it waits for the
// screen, more after a slow frame. The buffer between it and the device holds
// just enough to cover that, and playback runs up to half a percent faster or
// slower to keep it there.
namespace ps2x::sound
{
    namespace
    {
        constexpr uint32_t kRate = 48000u;
        constexpr uint32_t kRing = 1u << 15u; // frames
        constexpr double kMinTarget = 0.030 * kRate, kMaxTarget = 0.120 * kRate;

        int16_t g_ring[kRing][2];
        std::atomic<uint64_t> g_written{0};
        std::atomic<uint64_t> g_read{0};
        std::atomic<bool> g_playing{false};
        AudioStream g_stream{};

        // Counters for PS2X_SOUND_LOG.
        std::atomic<uint32_t> g_underruns{0}, g_dropped{0};
        std::atomic<float> g_fill{0.0f}, g_target{0.0f};

        struct Player
        {
            bool running = false;
            double fraction = 0.0;
            double fill = 0.0; // smoothed
            double target = kMinTarget;
            float last[2] = {0.0f, 0.0f};
            float gain = 0.0f; // ramps in after a gap
            float volume = 1.0f;
        } g_player;

        float cubic(float a, float b, float c, float d, float t)
        {
            return b + 0.5f * t * (c - a + t * (2.0f * a - 5.0f * b + 4.0f * c - d + t * (3.0f * (b - c) + d - a)));
        }

        // Audio thread.
        void play(void *buffer, unsigned int frames)
        {
            Player &p = g_player;
            float *out = static_cast<float *>(buffer);
            const float wanted = settings::get().volume;
            uint64_t read = g_read.load(std::memory_order_relaxed);
            const uint64_t written = g_written.load(std::memory_order_acquire);
            uint64_t available = written - read;

            if (available > kRing / 2u) // a long stall ended in a burst
            {
                const uint64_t keep = static_cast<uint64_t>(p.target) + frames;
                g_dropped.fetch_add(static_cast<uint32_t>(available - keep), std::memory_order_relaxed);
                read = written - keep;
                available = keep;
                p.fill = static_cast<double>(keep);
                p.gain = 0.0f;
            }
            if (!p.running && available >= static_cast<uint64_t>(p.target) + frames)
            {
                p.running = true;
                p.fill = static_cast<double>(available);
                p.gain = 0.0f;
            }
            p.fill += (static_cast<double>(available) - p.fill) * 0.05;
            const double step = 1.0 + std::clamp((p.fill - p.target - frames) / kRate * 0.25, -0.005, 0.005);

            for (unsigned int i = 0; i < frames; ++i)
            {
                p.volume += (wanted - p.volume) * 0.002f;
                if (p.running && written - read < 4u)
                {
                    p.running = false;
                    p.target = std::min(p.target * 1.25, kMaxTarget);
                    g_underruns.fetch_add(1u, std::memory_order_relaxed);
                }
                if (!p.running)
                {
                    // Fade out from the last sample instead of clicking.
                    p.last[0] *= 0.995f;
                    p.last[1] *= 0.995f;
                    *out++ = p.last[0];
                    *out++ = p.last[1];
                    continue;
                }
                const float t = static_cast<float>(p.fraction);
                p.gain = std::min(p.gain + 1.0f / 256.0f, 1.0f);
                for (int c = 0; c < 2; ++c)
                {
                    const auto s = [&](uint64_t k)
                    { return static_cast<float>(g_ring[(read + k) & (kRing - 1u)][c]); };
                    p.last[c] = cubic(s(0), s(1), s(2), s(3), t) * (p.volume * p.gain / 32768.0f);
                    *out++ = p.last[c];
                }
                p.fraction += step;
                const uint64_t whole = static_cast<uint64_t>(p.fraction);
                read += whole;
                p.fraction -= static_cast<double>(whole);
            }
            // Give latency back slowly once the gaps are over.
            p.target = std::max(p.target - 0.02 * frames / 1000.0 * 10.0, kMinTarget);
            g_read.store(read, std::memory_order_release);
            g_fill.store(static_cast<float>(p.fill), std::memory_order_relaxed);
            g_target.store(static_cast<float>(p.target), std::memory_order_relaxed);
        }

        // PS2X_SOUND_WAV=<file>: what the chip produced, before the device.
        struct WavFile
        {
            std::FILE *file = nullptr;
            uint32_t bytes = 0;
            explicit WavFile(const char *path) : file(path ? std::fopen(path, "wb") : nullptr) { header(); }
            void header()
            {
                if (!file)
                    return;
                uint8_t h[44] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 2, 0};
                const uint32_t riff = bytes + 36u, rate = kRate, perSecond = kRate * 4u;
                std::memcpy(h + 4, &riff, 4);
                std::memcpy(h + 24, &rate, 4);
                std::memcpy(h + 28, &perSecond, 4);
                h[32] = 4;
                h[34] = 16;
                std::memcpy(h + 36, "data", 4);
                std::memcpy(h + 40, &bytes, 4);
                std::fseek(file, 0, SEEK_SET);
                std::fwrite(h, 1, sizeof(h), file);
                std::fseek(file, 0, SEEK_END);
            }
            void write(const int16_t *samples, size_t frames)
            {
                if (!file)
                    return;
                std::fwrite(samples, 4u, frames, file);
                const uint32_t before = bytes;
                bytes += static_cast<uint32_t>(frames * 4u);
                if (before / (kRate * 4u) != bytes / (kRate * 4u)) // valid even when the game is killed
                {
                    header();
                    std::fflush(file);
                }
            }
        };

        void logRate(size_t frames)
        {
            static const bool enabled = std::getenv("PS2X_SOUND_LOG") != nullptr;
            if (!enabled)
                return;
            static auto since = std::chrono::steady_clock::now();
            static uint64_t count = 0u;
            count += frames;
            const auto now = std::chrono::steady_clock::now();
            const double seconds = std::chrono::duration<double>(now - since).count();
            if (seconds < 1.0)
                return;
            std::cerr << "[sound] made " << static_cast<int>(count / seconds) << " Hz, buffered "
                      << g_fill.load() * 1000.0f / kRate << " ms (target " << g_target.load() * 1000.0f / kRate
                      << "), gaps " << g_underruns.load() << ", dropped " << g_dropped.load() << std::endl;
            since = now;
            count = 0u;
        }
    }

    void push(const int16_t *samples, size_t frames)
    {
        static WavFile wav(std::getenv("PS2X_SOUND_WAV"));
        wav.write(samples, frames);
        logRate(frames);
        if (!g_playing.load(std::memory_order_acquire))
            return;
        const uint64_t written = g_written.load(std::memory_order_relaxed);
        const uint64_t space = kRing - (written - g_read.load(std::memory_order_acquire));
        if (frames > space)
        {
            g_dropped.fetch_add(static_cast<uint32_t>(frames - space), std::memory_order_relaxed);
            frames = static_cast<size_t>(space);
        }
        for (size_t i = 0; i < frames; ++i)
            std::memcpy(g_ring[(written + i) & (kRing - 1u)], samples + i * 2u, 4u);
        g_written.store(written + frames, std::memory_order_release);
    }

    void start()
    {
        if (!IsAudioDeviceReady() || g_playing.load())
            return;
        SetAudioStreamBufferSizeDefault(480);
        g_stream = LoadAudioStream(kRate, 32, 2);
        SetAudioStreamBufferSizeDefault(0);
        SetAudioStreamCallback(g_stream, play);
        g_playing.store(true, std::memory_order_release);
        PlayAudioStream(g_stream);
    }

    void stop()
    {
        if (!g_playing.exchange(false))
            return;
        StopAudioStream(g_stream);
        UnloadAudioStream(g_stream);
    }
}
