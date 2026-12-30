#include "runtime/ps2_pad.h"
#include "ps2_host_backend.h"
#include "runtime/gs/gs_gpu.h"
#include "runtime/ps2_dualsense.h"
#include "runtime/ps2_input.h"
#include "runtime/ps2_prompts.h"
#include "runtime/ps2_settings.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace
{
    constexpr uint8_t kPadAnalogMarker = 0x73;
    constexpr uint8_t kPadStickCenter = 0x80;

    constexpr uint16_t PAD_LEFT = 0x0080u;
    constexpr uint16_t PAD_DOWN = 0x0040u;
    constexpr uint16_t PAD_RIGHT = 0x0020u;
    constexpr uint16_t PAD_UP = 0x0010u;
    constexpr uint16_t PAD_START = 0x0008u;
    constexpr uint16_t PAD_R3 = 0x0004u;
    constexpr uint16_t PAD_L3 = 0x0002u;
    constexpr uint16_t PAD_SELECT = 0x0001u;
    constexpr uint16_t PAD_SQUARE = 0x8000u;
    constexpr uint16_t PAD_CROSS = 0x4000u;
    constexpr uint16_t PAD_CIRCLE = 0x2000u;
    constexpr uint16_t PAD_TRIANGLE = 0x1000u;
    constexpr uint16_t PAD_R1 = 0x0800u;
    constexpr uint16_t PAD_L1 = 0x0400u;
    constexpr uint16_t PAD_R2 = 0x0200u;
    constexpr uint16_t PAD_L2 = 0x0100u;

    // PS2X_PAD_PRESS=<button>@<seconds>[,...] (testing): holds a button for a
    // quarter second that long after the first pad read. Buttons: start,
    // select, cross, circle, square, triangle, up, down, left, right, l1, r1;
    // lup, ldown, lleft, lright push the left stick fully that way, rup,
    // rdown, rleft, rright the right stick (before it is sent to the
    // targeter or the camera); aim, sweepl, sweepr, recenter: the extra
    // bindings.
    uint64_t g_port0Reads = 0u; // pad reads of port 0, one per game frame

    uint32_t scriptedButtons()
    {
        struct Press
        {
            uint32_t mask;
            double at;
        };
        static const std::vector<Press> presses = []()
        {
            std::vector<Press> out;
            const char *value = std::getenv("PS2X_PAD_PRESS");
            if (!value)
                return out;
            const struct
            {
                const char *name;
                uint32_t mask;
            } names[] = {{"lup", 0x10000u}, {"ldown", 0x20000u}, {"lleft", 0x40000u}, {"lright", 0x80000u},
                         {"rup", 0x100000u}, {"rdown", 0x200000u}, {"rleft", 0x400000u}, {"rright", 0x800000u}, {"aim", 0x1000000u}, {"sweepl", 0x2000000u}, {"sweepr", 0x4000000u},
                         {"recenter", 0x8000000u}, {"l2", PAD_L2}, {"r2", PAD_R2}, {"l3", PAD_L3}, {"r3", PAD_R3}, {"start", PAD_START}, {"select", PAD_SELECT}, {"cross", PAD_CROSS}, {"circle", PAD_CIRCLE},
                         {"square", PAD_SQUARE}, {"triangle", PAD_TRIANGLE}, {"up", PAD_UP}, {"down", PAD_DOWN},
                         {"left", PAD_LEFT}, {"right", PAD_RIGHT}, {"l1", PAD_L1}, {"r1", PAD_R1}};
            std::string list(value);
            size_t start = 0;
            while (start < list.size())
            {
                const size_t end = std::min(list.find(',', start), list.size());
                const std::string item = list.substr(start, end - start);
                const size_t at = item.find('@');
                if (at != std::string::npos)
                {
                    for (const auto &entry : names)
                    {
                        if (item.compare(0, at, entry.name) == 0 && std::strlen(entry.name) == at)
                            out.push_back({entry.mask, std::atof(item.c_str() + at + 1)});
                    }
                }
                start = end + 1;
            }
            return out;
        }();
        if (presses.empty())
            return 0u;
        // PS2X_PAD_BY_READS=1 counts pad reads (one per game frame) at 60 a
        // second instead of the wall clock, so a script lands in the same
        // place whatever the frame rate.
        static const bool byReads = []()
        {
            const char *value = std::getenv("PS2X_PAD_BY_READS");
            return value && value[0] == '1';
        }();
        static const auto first = std::chrono::steady_clock::now();
        const double now = byReads ? static_cast<double>(g_port0Reads) / 60.0
                                   : std::chrono::duration<double>(std::chrono::steady_clock::now() - first).count();
        uint32_t held = 0u;
        for (const Press &press : presses)
        {
            if (now >= press.at && now < press.at + 0.25)
                held |= press.mask;
        }
        return held;
    }

    using ps2x::settings::Controls;
    using Clock = std::chrono::steady_clock;

    constexpr float kPi = 3.14159265f;

    struct Stick
    {
        float x = 0.0f;
        float y = 0.0f;
        float length() const { return std::sqrt(x * x + y * y); }
    };

    bool padLog()
    {
        static const bool on = std::getenv("PS2X_PAD_LOG") != nullptr;
        return on;
    }

    // With several pads plugged in, the one last used. Rumble goes there too.
    std::atomic<bool> g_dualsenseInUse{false};
    bool g_playstationPad = false; // DualShock or DualSense
    bool g_keyboardInUse = false;

    int activeGamepad()
    {
        static int active = -1;
        auto touched = [](int pad)
        {
            for (int button = GAMEPAD_BUTTON_LEFT_FACE_UP; button <= GAMEPAD_BUTTON_RIGHT_THUMB; ++button)
            {
                if (IsGamepadButtonDown(pad, button))
                    return true;
            }
            for (int axis = GAMEPAD_AXIS_LEFT_X; axis <= GAMEPAD_AXIS_RIGHT_Y; ++axis)
            {
                if (std::fabs(GetGamepadAxisMovement(pad, axis)) > 0.4f)
                    return true;
            }
            return false;
        };
        int pick = active >= 0 && IsGamepadAvailable(active) ? active : -1;
        for (int i = 0; i < 4; ++i)
        {
            if (IsGamepadAvailable(i) && (pick < 0 || (i != pick && !touched(pick) && touched(i))))
                pick = i;
        }
        if (pick != active)
        {
            active = pick;
            const char *name = pick >= 0 ? GetGamepadName(pick) : nullptr;
            // Windows calls a DualSense just "Wireless Controller" over Bluetooth.
            g_dualsenseInUse = name && (std::strstr(name, "PS5") || std::strstr(name, "DualSense") || std::strstr(name, "Wireless Controller"));
            g_playstationPad = g_dualsenseInUse || (name && (std::strstr(name, "PS4") || std::strstr(name, "PS3") || std::strstr(name, "DualShock")));
            std::fprintf(stderr, "pad: using %d (%s)\n", pick, name ? name : "none");
        }
        return active;
    }

    // Radial: nothing inside the zone, then the full range from its edge.
    Stick deadZone(Stick stick, float zone)
    {
        const float length = stick.length();
        if (length <= zone || length <= 0.0f)
            return {};
        const float scale = std::min((length - zone) / std::max(0.05f, 0.95f - zone), 1.0f) / length;
        return {stick.x * scale, stick.y * scale};
    }

    uint8_t axisByte(float value)
    {
        return static_cast<uint8_t>(std::clamp(128.0f + value * 128.0f, 0.0f, 255.0f));
    }

    std::mutex g_cameraMutex;
    ps2x::input::Camera g_camera;
    std::atomic<bool> g_mouseCaptured{false};

    std::mutex g_rumbleMutex;
    bool g_rumbleSmall = false;
    uint8_t g_rumbleLarge = 0;
    bool g_rumbleMuted = false;

    void sendRumble()
    {
        const Controls controls = ps2x::settings::controls();
        const float strength = g_rumbleMuted ? 0.0f : controls.rumble;
        static float lastHeavy = 0.0f;
        static float lastLight = 0.0f;
        static bool lastDualsense = false;
        const bool dualsense = g_dualsenseInUse && ps2x::dualsense::connected();
        const float heavy = strength * static_cast<float>(g_rumbleLarge) / 255.0f;
        const float light = g_rumbleSmall ? strength * 0.7f : 0.0f;
        if (heavy == lastHeavy && light == lastLight && dualsense == lastDualsense)
            return;
        if (dualsense != lastDualsense) // quiet the one no longer used
        {
            if (lastDualsense)
                ps2x::dualsense::vibrate(0.0f, 0.0f, controls.haptics);
            else
                ps2x::host::vibrate(0.0f, 0.0f);
        }
        lastDualsense = dualsense;
        if (padLog())
            std::fprintf(stderr, "pad: rumble heavy %.2f light %.2f to %s\n", heavy, light, dualsense ? "DualSense" : "XInput");
        lastHeavy = heavy;
        lastLight = light;
        if (dualsense)
            ps2x::dualsense::vibrate(heavy, light, controls.haptics);
        else
            ps2x::host::vibrate(heavy, light);
    }

    // The feel of a DualSense trigger follows the action bound to it.
    void updateTriggers(const Controls &controls)
    {
        using namespace ps2x::settings;
        using ps2x::dualsense::Trigger;
        if (!ps2x::dualsense::connected())
            return;
        auto feel = [&controls](int button)
        {
            if (!controls.triggers)
                return Trigger::Off;
            if (controls.bind[kR1].pad == button) // block
                return Trigger::Firm;
            if (controls.bind[kTargetHold].pad == button || controls.bind[kL1].pad == button)
                return Trigger::Soft;
            for (int i = 0; i < kActionCount; ++i)
            {
                if (controls.bind[i].pad == button)
                    return Trigger::Click;
            }
            return Trigger::Off;
        };
        ps2x::dualsense::setTriggers(feel(GAMEPAD_BUTTON_LEFT_TRIGGER_2), feel(GAMEPAD_BUTTON_RIGHT_TRIGGER_2));
    }

    // A finger on the touchpad is a stick centred where it came down. The
    // centre is pulled along past the edge, so circling keeps sweeping. The
    // direction stays while the finger rests.
    Stick touchStick(const Controls &controls)
    {
        static Stick centre;
        static int id = -1;
        const ps2x::dualsense::Touch touch = ps2x::dualsense::touch();
        if (!controls.touchpad || !touch.down)
        {
            id = -1;
            return {};
        }
        // In pad heights: the touchpad is 16:9.
        const Stick finger{touch.x * 16.0f / 9.0f, touch.y};
        if (id != touch.id)
        {
            id = touch.id;
            centre = finger;
        }
        constexpr float kRadius = 0.18f;
        const Stick from{finger.x - centre.x, finger.y - centre.y};
        const float length = from.length();
        if (length < kRadius * 0.35f)
            return {};
        const Stick direction{from.x / length, from.y / length};
        if (length > kRadius)
            centre = {finger.x - direction.x * kRadius, finger.y - direction.y * kRadius};
        const float push = std::min(length / kRadius, 1.0f);
        return {direction.x * push, direction.y * push};
    }

    // What the devices say this frame, by action.
    struct Held
    {
        bool action[ps2x::settings::kActionCount] = {};
        Stick left;
        Stick right;
    };

    Held readDevices(const Controls &controls, bool focused)
    {
        using namespace ps2x::settings;
        Held held;
        const int gamepad = activeGamepad();
        // Alt+Enter switches fullscreen: the game must not see the Enter.
        const bool alt = IsKeyDown(KEY_LEFT_ALT) || IsKeyDown(KEY_RIGHT_ALT);
        bool byPad = false, byKey = false;
        for (int i = 0; i < kActionCount; ++i)
        {
            const Binding &bind = controls.bind[i];
            bool down = gamepad >= 0 && bind.pad != 0 && IsGamepadButtonDown(gamepad, bind.pad);
            for (const int key : bind.key)
            {
                if (key >= kMouseButton)
                    down = down || (controls.mouse && focused && ps2x::host::mouseButtonDown(key - kMouseButton));
                else if (key != 0 && !(alt && key == KEY_ENTER))
                    down = down || IsKeyDown(key);
            }
            held.action[i] = down;
            byPad = byPad || (gamepad >= 0 && bind.pad != 0 && IsGamepadButtonDown(gamepad, bind.pad));
            byKey = byKey || down;
        }
        if (byPad)
            g_keyboardInUse = false;
        else if (byKey)
            g_keyboardInUse = true;
        if (gamepad >= 0)
        {
            held.left = deadZone({GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_LEFT_X),
                                  GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_LEFT_Y)}, controls.deadZone);
            held.right = deadZone({GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_RIGHT_X),
                                   GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_RIGHT_Y)}, controls.deadZone);
        }
        auto keys = [&held](Stick &stick, int up, int down, int left, int right)
        {
            Stick add{static_cast<float>(held.action[right]) - static_cast<float>(held.action[left]),
                      static_cast<float>(held.action[down]) - static_cast<float>(held.action[up])};
            const float length = add.length();
            if (length > 0.0f)
                stick = {add.x / length, add.y / length};
        };
        keys(held.left, kMoveUp, kMoveDown, kMoveLeft, kMoveRight);
        keys(held.right, kLookUp, kLookDown, kLookLeft, kLookRight);
        return held;
    }

    char keyLetter(int key)
    {
        using namespace ps2x::prompts;
        if ((key >= KEY_A && key <= KEY_Z) || (key >= KEY_ZERO && key <= KEY_NINE))
            return static_cast<char>(key);
        if (key >= KEY_KP_0 && key <= KEY_KP_9)
            return static_cast<char>('0' + key - KEY_KP_0);
        switch (key)
        {
        case KEY_SPACE: return kSpace;
        case KEY_LEFT_SHIFT: case KEY_RIGHT_SHIFT: return kShift;
        case KEY_ENTER: case KEY_KP_ENTER: return kEnter;
        case KEY_UP: return kArrowUp;
        case KEY_DOWN: return kArrowDown;
        case KEY_LEFT: return kArrowLeft;
        case KEY_RIGHT: return kArrowRight;
        case ps2x::settings::kMouseButton + MOUSE_BUTTON_LEFT: return kMouseLeft;
        case ps2x::settings::kMouseButton + MOUSE_BUTTON_RIGHT: return kMouseRight;
        case ps2x::settings::kMouseButton + MOUSE_BUTTON_MIDDLE: return kMouseMiddle;
        default: return kOther;
        }
    }

    // What the button pictures on screen show: the letter on the Xbox button
    // or key that is bound, or the game's own for a PlayStation pad.
    void updatePrompts(const Controls &controls)
    {
        using namespace ps2x::settings;
        int style = controls.prompts;
        static const char *forced = std::getenv("PS2X_PROMPTS"); // 1-3, for tests
        if (forced)
            style = std::atoi(forced);
        if (style == 0)
            style = g_keyboardInUse ? 3 : g_playstationPad || activeGamepad() < 0 ? 1 : 2;
        std::string letters;
        if (style >= 2)
        {
            for (const int action : {kSquare, kCross, kTriangle, kCircle})
            {
                const Binding &bind = controls.bind[action];
                char letter = ps2x::prompts::kOther;
                if (style == 2)
                    letter = bind.pad == GAMEPAD_BUTTON_RIGHT_FACE_DOWN    ? 'A'
                             : bind.pad == GAMEPAD_BUTTON_RIGHT_FACE_RIGHT ? 'B'
                             : bind.pad == GAMEPAD_BUTTON_RIGHT_FACE_LEFT  ? 'X'
                             : bind.pad == GAMEPAD_BUTTON_RIGHT_FACE_UP    ? 'Y'
                                                                           : letter;
                else
                {
                    letter = keyLetter(bind.key[0]);
                    if (letter == ps2x::prompts::kOther)
                        letter = keyLetter(bind.key[1]);
                }
                letters += letter;
            }
        }
        ps2x::prompts::show(letters, style == 2);
    }

    // Sends the right stick, the mouse and the sweep keys to the targeter
    // (returned: what the game sees as its right stick) or to the camera.
    Stick routeRightStick(const Controls &controls, const Held &held, bool mouseActive)
    {
        using namespace ps2x::settings;
        static Clock::time_point last{};
        static bool targetOn = false;    // targetToggle
        static bool targetWas = false;
        static bool recenterWas = false;
        static Stick mouseAim;           // direction drawn by the mouse, kept while aiming
        static Clock::time_point mouseMoved{};
        static float sweepAngle = 0.0f;  // 0 = away from the camera, clockwise
        static Clock::time_point sweepEnd{};

        const Clock::time_point now = Clock::now();
        const float dt = std::clamp(std::chrono::duration<float>(now - last).count(), 0.0f, 0.1f);
        last = now;

        const bool hold = held.action[kTargetHold];
        if (hold && !targetWas)
            targetOn = !targetOn;
        targetWas = hold;
        if (!controls.targetToggle)
            targetOn = false;
        const bool aiming = !controls.modernCamera || (controls.targetToggle ? targetOn : hold);

        float mouseX = 0.0f;
        float mouseY = 0.0f;
        if (mouseActive)
            ps2x::host::takeMouse(mouseX, mouseY);
        else
            ps2x::host::releaseMouse();

        Stick beam;
        if (aiming)
        {
            if (mouseX != 0.0f || mouseY != 0.0f)
            {
                mouseAim.x += mouseX * 0.01f * controls.mouseSpeed;
                mouseAim.y += mouseY * 0.01f * controls.mouseSpeed;
                const float length = mouseAim.length();
                if (length > 1.0f)
                    mouseAim = {mouseAim.x / length, mouseAim.y / length};
                mouseMoved = now;
            }
            // With the modifier the beam stays until it is let go; without
            // one it goes out shortly after the mouse stops.
            else if (!controls.modernCamera && now - mouseMoved > std::chrono::milliseconds(600))
                mouseAim = {};
            beam = held.right.length() > 0.0f ? held.right : mouseAim;
        }
        else
            mouseAim = {};

        const float turn = static_cast<float>(held.action[kSweepRight]) - static_cast<float>(held.action[kSweepLeft]);
        if (turn != 0.0f)
        {
            if (now - sweepEnd > std::chrono::milliseconds(1500))
                sweepAngle = 0.0f;
            sweepAngle = std::remainder(sweepAngle + turn * kPi * controls.sweepSpeed * dt, 2.0f * kPi);
            sweepEnd = now;
            beam = {std::sin(sweepAngle), -std::cos(sweepAngle)};
        }
        if (const Stick touch = touchStick(controls); touch.length() > 0.0f)
            beam = touch;

        std::lock_guard<std::mutex> lock(g_cameraMutex);
        const bool recenter = held.action[kRecenter];
        g_camera.recenter = g_camera.recenter || (recenter && !recenterWas);
        recenterWas = recenter;
        g_camera.moving = held.left.length() > 0.0f;
        g_camera.stickX = g_camera.stickY = 0.0f;
        if (controls.modernCamera && !aiming)
        {
            const float signX = controls.invertX ? -1.0f : 1.0f;
            const float signY = controls.invertY ? -1.0f : 1.0f;
            // Squared for fine control near the middle.
            const float curve = held.right.length() * controls.cameraSpeed;
            g_camera.stickX = held.right.x * curve * signX;
            g_camera.stickY = held.right.y * curve * signY;
            g_camera.mouseX += mouseX * 0.0025f * controls.mouseSpeed * signX;
            g_camera.mouseY += mouseY * 0.0025f * controls.mouseSpeed * signY;
        }
        return beam;
    }
}

namespace ps2x::input
{
    Camera takeCamera()
    {
        std::lock_guard<std::mutex> lock(g_cameraMutex);
        const Camera camera = g_camera;
        g_camera.mouseX = g_camera.mouseY = 0.0f;
        g_camera.recenter = false;
        return camera;
    }

    bool scripted()
    {
        static const bool on = std::getenv("PS2X_PAD_PRESS") != nullptr || std::getenv("PS2X_KRI_LEVEL") != nullptr;
        return on;
    }

    void setRumble(bool small, uint8_t large)
    {
        std::lock_guard<std::mutex> lock(g_rumbleMutex);
        g_rumbleSmall = small;
        g_rumbleLarge = large;
        sendRumble();
    }

    void muteRumble(bool mute)
    {
        std::lock_guard<std::mutex> lock(g_rumbleMutex);
        g_rumbleMuted = mute;
        sendRumble();
    }

    bool mouseCaptured() { return g_mouseCaptured.load(std::memory_order_acquire); }
}

bool PSPadBackend::readState(int port, int /*slot*/, uint8_t *data, size_t size)
{
    using namespace ps2x::settings;
    if (!data || size < 32)
        return false;
    // Only player one is driven; the second read of a frame repeats the first.
    static uint8_t s_last[32] = {};
    if (port != 0 && g_port0Reads != 0u)
    {
        std::memcpy(data, s_last, sizeof(s_last));
        return true;
    }
    ++g_port0Reads;

    std::memset(data, 0, 32);
    data[0] = 0x01;
    data[1] = kPadAnalogMarker;

    const Controls controls = ps2x::settings::controls();
    // The options menu (overlay) has the keyboard and mouse.
    const bool overlay = GsGpuOverlayActive();
    const bool focused = ps2x::host::windowFocused();
    const bool mouseActive = controls.mouse && focused && !overlay;
    g_mouseCaptured.store(mouseActive, std::memory_order_release);

    ps2x::dualsense::start();
    updateTriggers(controls);

    Held held;
    if (!overlay)
        held = readDevices(controls, focused);
    updatePrompts(controls);
    const uint32_t scripted = overlay ? 0u : scriptedButtons();
    if (scripted & 0xF0000u)
        held.left = {(scripted & 0x80000u) ? 1.0f : (scripted & 0x40000u) ? -1.0f : 0.0f,
                     (scripted & 0x20000u) ? 1.0f : (scripted & 0x10000u) ? -1.0f : 0.0f};
    if (scripted & 0xF00000u)
        held.right = {(scripted & 0x800000u) ? 1.0f : (scripted & 0x400000u) ? -1.0f : 0.0f,
                      (scripted & 0x200000u) ? 1.0f : (scripted & 0x100000u) ? -1.0f : 0.0f};
    held.action[kTargetHold] |= (scripted & 0x1000000u) != 0u;
    held.action[kSweepLeft] |= (scripted & 0x2000000u) != 0u;
    held.action[kSweepRight] |= (scripted & 0x4000000u) != 0u;
    held.action[kRecenter] |= (scripted & 0x8000000u) != 0u;

    static constexpr uint16_t kMasks[16] = {PAD_UP, PAD_DOWN, PAD_LEFT, PAD_RIGHT, PAD_CROSS, PAD_CIRCLE, PAD_SQUARE,
                                            PAD_TRIANGLE, PAD_L1, PAD_R1, PAD_L2, PAD_R2, PAD_L3, PAD_R3, PAD_START, PAD_SELECT};
    uint16_t btns = 0xFFFFu;
    for (int i = 0; i < 16; ++i)
    {
        if (held.action[i])
            btns &= static_cast<uint16_t>(~kMasks[i]);
    }
    btns &= static_cast<uint16_t>(~scripted);

    const Stick beam = routeRightStick(controls, held, mouseActive);
    data[2] = static_cast<uint8_t>(btns & 0xFF);
    data[3] = static_cast<uint8_t>(btns >> 8);
    data[4] = axisByte(beam.x);
    data[5] = axisByte(beam.y);
    data[6] = axisByte(held.left.x);
    data[7] = axisByte(held.left.y);
    std::memcpy(s_last, data, sizeof(s_last));
    return true;
}
