#pragma once

#include <cstddef>
#include <cstdint>

// The parts of a DualSense that XInput and raylib do not reach: touchpad,
// adaptive triggers, motors, and over USB the actuators as an audio device
// (ps2_dualsense.cpp). A worker thread finds the pad and talks to it; buttons
// and sticks still come from raylib. PS2X_DUALSENSE=0 turns it off.
namespace ps2x::dualsense
{
    enum class Trigger : uint8_t
    {
        Off,
        Click,   // free travel, a wall, then it gives way
        Soft,    // light even resistance
        Firm,    // strong even resistance
    };

    struct Touch
    {
        bool down = false;
        uint8_t id = 0;   // changes with every new touch
        float x = 0.0f;   // 0..1, left to right
        float y = 0.0f;   // 0..1, top to bottom
    };

    void start(); // safe to call every frame
    bool connected();
    Touch touch();
    void setTriggers(Trigger left, Trigger right);
    // 0..1 each. With haptics (USB only) they become short pulses on the
    // actuators; otherwise the pad imitates two motors.
    void vibrate(float heavy, float light, bool haptics);

    // The wire format, apart from the device so it can be checked.
    struct Output
    {
        float heavy = 0.0f;
        float light = 0.0f;
        bool motors = true; // false leaves the actuators to the audio device
        Trigger left = Trigger::Off;
        Trigger right = Trigger::Off;
    };
    size_t buildReport(const Output &output, bool bluetooth, uint8_t sequence, uint8_t *report, size_t size);
    bool parseTouch(const uint8_t *report, size_t size, Touch &touch);
}
