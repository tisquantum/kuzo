#pragma once

#include <string>

// User settings that can change while the game runs (the F2 options menu).
// Loaded once from ps2x_settings.ini in the working directory; environment
// variables override the file (PS2X_GS_SCALE, PS2X_ASPECT, PS2X_KRI_FPS).
// Every change is written back to the file.
namespace ps2x::settings
{
    struct Values
    {
        int gsScale = 1;                // internal resolution multiplier, 1..8
        double aspect = 4.0 / 3.0;      // display aspect of the presented frame
        double fps = 60.0;              // frame rate cap for games that pace by vblank
        bool flickerFilter = false;     // the game's one-line display blend (softens the image)
        int showPerf = 0;               // on-screen counter (F3): 0 off, 1 fps, 2 with stage times
        bool showCollision = false;     // debug: the game's own collision overlay (not saved)
        bool ambientOcclusion = false;  // darker corners and contact shadows (gs_vk_occlusion.comp)
        bool bumpMaps = false;          // relief from the textures' own light and dark (gs_vk_bump.glsl)
        bool rayTracing = false;        // with RTX Remix, where that is installed (ps2_remix.h)
        bool fullscreen = false;        // borderless window over the whole monitor (Alt+Enter, F11)
        bool skipIntro = false;         // no logos and intro movie at startup
        bool skipLevelMovies = false;   // no story movies before levels
        bool pauseUnfocused = true;     // hold the game while another window has the focus
        bool pauseInMenu = true;        // hold the game while the options menu is open
        bool checkUpdates = true;       // the launcher looks for new versions
        float volume = 1.0f;            // 0..1
    };

    // What a binding can drive. The first 16 are the PS2 pad's buttons.
    enum Action
    {
        kUp, kDown, kLeft, kRight, kCross, kCircle, kSquare, kTriangle,
        kL1, kR1, kL2, kR2, kL3, kR3, kStart, kSelect,
        kMoveUp, kMoveDown, kMoveLeft, kMoveRight, // left stick from keys
        kLookUp, kLookDown, kLookLeft, kLookRight, // right stick from keys
        kTargetHold,                               // right stick (or mouse) sweeps the targeter while held
        kSweepLeft, kSweepRight,                   // turn the targeter without a stick
        kRecenter,                                 // camera back behind the player
        kCameraUp, kCameraDown, kCameraLeft, kCameraRight, // whatever the sticks do
        kAimUp, kAimDown, kAimLeft, kAimRight,             // the targeter, the same way
        kActionCount
    };
    struct ActionInfo
    {
        const char *id;    // in the settings file
        const char *label; // in the options menu
    };
    const ActionInfo &actionInfo(int action);

    struct Binding
    {
        int pad = 0;          // raylib GamepadButton, or kPadAxis + 2 * GamepadAxis (+ 1: right or down); 0 none
        int key[2] = {0, 0};  // raylib KeyboardKey, or kMouseButton + MouseButton
    };
    constexpr int kPadAxis = 100;
    constexpr int kPadAxisEnd = kPadAxis + 8; // the two sticks
    constexpr int kMouseButton = 1000;
    constexpr int kWheelUp = 1100;
    constexpr int kWheelDown = 1101;

    // What a stick, the mouse or the touchpad drives.
    enum class Use
    {
        Nothing,
        Move,
        Camera,
        Targeter,
        Both, // the camera, and the targeter while kTargetHold is on
        Count
    };

    // Kept apart from Values, which is copied on every GS draw.
    struct Controls
    {
        Binding bind[kActionCount];
        float deadZone = 0.10f;        // both sticks, 0..0.5
        Use leftStick = Use::Move;
        Use rightStick = Use::Targeter;
        Use mouse = Use::Nothing;      // never Move; its buttons and wheel work unless this is Nothing
        Use touchpad = Use::Targeter;  // DualSense: a finger on it is a stick
        bool targetToggle = false;     // kTargetHold: press to switch instead of hold
        float cameraSpeed = 1.0f;      // 0.25..3, stick
        bool invertX = false;
        bool invertY = false;
        float cameraDistance = 1.0f;   // 0.7..1.6
        float recenterSeconds = 3.0f;  // walking this long without camera input returns to the game's camera; 0 never
        float sweepSpeed = 1.0f;       // 0.25..3, kSweepLeft/Right
        float mouseSpeed = 1.0f;       // 0.1..5
        float rumble = 1.0f;           // 0..1
        bool haptics = true;           // DualSense over USB: pulses on the actuators instead of motors
        bool triggers = true;          // DualSense: resistance on L2/R2 by what is bound there
        int prompts = 0;               // button pictures: 0 the device in use, 1 PlayStation, 2 Xbox, 3 keyboard

        bool usesCamera() const;       // something turns the camera
    };
    Controls defaultControls();
    Controls controls();
    void setControls(const Controls &controls);

    // The controls' lines of the settings file. Bindings are written with
    // RecompLauncher's names, which sets them too (recomplauncher.json).
    std::string writeControls(const Controls &controls);
    // Takes files of every version; what is missing keeps its default.
    Controls readControls(const std::string &text);

    Values get();
    void set(const Values &values);

    // "16:9" or "1.7778" -> ratio, 0 when unreadable.
    double parseAspect(const char *text);
}
