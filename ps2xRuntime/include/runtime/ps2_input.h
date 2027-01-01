#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "runtime/ps2_settings.h"

// Player input between the devices and the game (ps2_pad.cpp): bindings, dead
// zone, and where the right stick goes. The PS2 pad only ever sees the result;
// the modern camera is read by the game hooks (main.cpp).
namespace ps2x::input
{
    struct Camera
    {
        float stickX = 0.0f; // -1..1, right and down positive, after speed and inversion
        float stickY = 0.0f;
        float mouseX = 0.0f; // radians to turn since the last call
        float mouseY = 0.0f;
        bool moving = false;   // the left stick is in use
        bool recenter = false; // pressed since the last call
    };
    // The camera input gathered since the last call (game thread).
    Camera takeCamera();

    struct Stick
    {
        float x = 0.0f; // -1..1, right and down positive
        float y = 0.0f;
        float length() const;
    };
    // Where sticks go, by what the settings say each one drives.
    struct Routed
    {
        Stick move, camera, targeter;
    };
    // `aiming`: the targeter modifier is on. Of several sticks with the same
    // job, the one pushed furthest counts.
    Routed route(const settings::Controls &controls, const Stick &left, const Stick &right, const Stick &touch, bool aiming);

    // Turns of the mouse wheel, up positive (main thread, every frame).
    void addWheel(float notches);

    // True while the script (PS2X_PAD_PRESS) or a level shortcut drives the
    // game: focus changes must not pause it.
    bool scripted();

    // Rumble request of the game: the small motor is on/off, the large 0..255.
    void setRumble(bool small, uint8_t large);
    // Stops or resumes the motors without forgetting the request.
    void muteRumble(bool mute);

    // The mouse currently drives the game (the cursor should be hidden).
    bool mouseCaptured();
}

// Host services without raylib (ps2_input_host.cpp): raylib and windows.h
// cannot share a file.
namespace ps2x::host
{
    bool windowFocused();
    // Movement since the last call in pixels, then puts the cursor back in the
    // middle of the window. The first call after a pause returns 0.
    void takeMouse(float &x, float &y);
    void releaseMouse();
    bool mouseButtonDown(int button); // raylib MouseButton
    // 0..1 each: the slow heavy motor and the fast light one.
    void vibrate(float heavy, float light);

    // Start-up (ps2_launch.cpp) and the launcher window.
    std::filesystem::path environmentPath(const char *name);
    std::filesystem::path programFolder();
    std::vector<std::filesystem::path> arguments(int argc, char *argv[]);
    // Without a console or a redirect, output goes to a new file in `folder`.
    void logTo(const char *folder);
    // Empty: cancelled. False when this system has no window for picking a file.
    bool pickDiscImage(std::filesystem::path &picked);
    std::filesystem::path systemFont(bool bold); // for the launcher; empty when there is none
    void openFolder(const std::filesystem::path &folder);
    void showMessage(const std::string &text);
}
