#pragma once

#include <cstddef>
#include <cstdint>

// Plays the sound chip's output (48 kHz stereo) through raylib's audio device.
namespace ps2x::sound
{
    void start(); // after InitAudioDevice
    void stop();  // before CloseAudioDevice

    // One producer at a time: the IOP.
    void push(const int16_t *samples, size_t frames);
}
