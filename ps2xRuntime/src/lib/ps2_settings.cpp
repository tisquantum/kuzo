#include "runtime/ps2_settings.h"

#include "ps2_host_backend.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <iterator>

namespace ps2x::settings
{
    namespace
    {
        constexpr const char *kFile = "ps2x_settings.ini";

        Values sanitize(Values values)
        {
            values.gsScale = std::clamp(values.gsScale, 1, 8);
            if (!(values.aspect >= 1.0 && values.aspect <= 4.0))
                values.aspect = 4.0 / 3.0;
            if (!(values.fps >= 30.0 && values.fps <= 1000.0))
                values.fps = 60.0;
            values.showPerf = std::clamp(values.showPerf, 0, 2);
            values.volume = values.volume >= 0.0f ? std::min(values.volume, 1.0f) : 0.0f;
            return values;
        }

        constexpr ActionInfo kActions[kActionCount] = {
            {"up", "D-pad up"}, {"down", "D-pad down"}, {"left", "D-pad left"}, {"right", "D-pad right"},
            {"cross", "Cross"}, {"circle", "Circle"}, {"square", "Square"}, {"triangle", "Triangle"},
            {"l1", "L1 (look)"}, {"r1", "R1 (block)"}, {"l2", "L2 (spirit)"}, {"r2", "R2 (weapon)"},
            {"l3", "L3"}, {"r3", "R3 (clear targets)"}, {"start", "Start"}, {"select", "Select"},
            {"move_up", "Move forward"}, {"move_down", "Move back"}, {"move_left", "Move left"}, {"move_right", "Move right"},
            {"look_up", "Right stick up"}, {"look_down", "Right stick down"},
            {"look_left", "Right stick left"}, {"look_right", "Right stick right"},
            {"target_hold", "Aim targeter (modifier)"}, {"sweep_left", "Sweep targeter left"},
            {"sweep_right", "Sweep targeter right"}, {"recenter", "Recentre camera"},
            {"camera_up", "Camera up"}, {"camera_down", "Camera down"},
            {"camera_left", "Camera left"}, {"camera_right", "Camera right"},
            {"aim_up", "Targeter away"}, {"aim_down", "Targeter towards you"},
            {"aim_left", "Targeter left"}, {"aim_right", "Targeter right"}};

        constexpr const char *kUses[] = {"nothing", "move", "camera", "targeter", "both"};
        static_assert(std::size(kUses) == static_cast<size_t>(Use::Count));

        struct Name
        {
            int code;
            const char *name;
        };
        // RecompLauncher's names. The first of a code is the one written.
        constexpr Name kPadNames[] = {
            {GAMEPAD_BUTTON_RIGHT_FACE_DOWN, "A"}, {GAMEPAD_BUTTON_RIGHT_FACE_DOWN, "Cross"},
            {GAMEPAD_BUTTON_RIGHT_FACE_RIGHT, "B"}, {GAMEPAD_BUTTON_RIGHT_FACE_RIGHT, "Circle"},
            {GAMEPAD_BUTTON_RIGHT_FACE_LEFT, "X"}, {GAMEPAD_BUTTON_RIGHT_FACE_LEFT, "Square"},
            {GAMEPAD_BUTTON_RIGHT_FACE_UP, "Y"}, {GAMEPAD_BUTTON_RIGHT_FACE_UP, "Triangle"},
            {GAMEPAD_BUTTON_LEFT_TRIGGER_1, "LB"}, {GAMEPAD_BUTTON_LEFT_TRIGGER_1, "L1"},
            {GAMEPAD_BUTTON_RIGHT_TRIGGER_1, "RB"}, {GAMEPAD_BUTTON_RIGHT_TRIGGER_1, "R1"},
            {GAMEPAD_BUTTON_LEFT_TRIGGER_2, "LT"}, {GAMEPAD_BUTTON_LEFT_TRIGGER_2, "L2"},
            {GAMEPAD_BUTTON_RIGHT_TRIGGER_2, "RT"}, {GAMEPAD_BUTTON_RIGHT_TRIGGER_2, "R2"},
            {GAMEPAD_BUTTON_LEFT_THUMB, "LS"}, {GAMEPAD_BUTTON_LEFT_THUMB, "L3"},
            {GAMEPAD_BUTTON_RIGHT_THUMB, "RS"}, {GAMEPAD_BUTTON_RIGHT_THUMB, "R3"},
            {GAMEPAD_BUTTON_MIDDLE_LEFT, "Back"}, {GAMEPAD_BUTTON_MIDDLE_LEFT, "Share"},
            {GAMEPAD_BUTTON_MIDDLE_RIGHT, "Start"}, {GAMEPAD_BUTTON_MIDDLE_RIGHT, "Options"},
            {GAMEPAD_BUTTON_MIDDLE, "Guide"},
            {GAMEPAD_BUTTON_LEFT_FACE_UP, "D-Pad Up"}, {GAMEPAD_BUTTON_LEFT_FACE_DOWN, "D-Pad Down"},
            {GAMEPAD_BUTTON_LEFT_FACE_LEFT, "D-Pad Left"}, {GAMEPAD_BUTTON_LEFT_FACE_RIGHT, "D-Pad Right"},
            {kPadAxis + 2 * GAMEPAD_AXIS_LEFT_X, "Left Stick Left"}, {kPadAxis + 2 * GAMEPAD_AXIS_LEFT_X + 1, "Left Stick Right"},
            {kPadAxis + 2 * GAMEPAD_AXIS_LEFT_Y, "Left Stick Up"}, {kPadAxis + 2 * GAMEPAD_AXIS_LEFT_Y + 1, "Left Stick Down"},
            {kPadAxis + 2 * GAMEPAD_AXIS_RIGHT_X, "Right Stick Left"}, {kPadAxis + 2 * GAMEPAD_AXIS_RIGHT_X + 1, "Right Stick Right"},
            {kPadAxis + 2 * GAMEPAD_AXIS_RIGHT_Y, "Right Stick Up"}, {kPadAxis + 2 * GAMEPAD_AXIS_RIGHT_Y + 1, "Right Stick Down"}};
        constexpr Name kKeyNames[] = {
            {KEY_SPACE, "Space"}, {KEY_ENTER, "Return"}, {KEY_ENTER, "Enter"}, {KEY_ESCAPE, "Escape"}, {KEY_TAB, "Tab"},
            {KEY_BACKSPACE, "Backspace"}, {KEY_LEFT_SHIFT, "Shift"}, {KEY_LEFT_CONTROL, "Ctrl"}, {KEY_LEFT_ALT, "Alt"},
            {KEY_RIGHT_SHIFT, "Right Shift"}, {KEY_RIGHT_CONTROL, "Right Ctrl"}, {KEY_RIGHT_ALT, "Right Alt"},
            {KEY_UP, "Up"}, {KEY_DOWN, "Down"}, {KEY_LEFT, "Left"}, {KEY_RIGHT, "Right"},
            {KEY_PAGE_UP, "Page Up"}, {KEY_PAGE_DOWN, "Page Down"}, {KEY_CAPS_LOCK, "Caps Lock"},
            {KEY_INSERT, "Insert"}, {KEY_DELETE, "Delete"}, {KEY_HOME, "Home"}, {KEY_END, "End"},
            {KEY_COMMA, "Comma"}, {KEY_PERIOD, "Period"}, {KEY_SLASH, "Slash"}, {KEY_SEMICOLON, "Semicolon"},
            {KEY_APOSTROPHE, "Quote"}, {KEY_LEFT_BRACKET, "BracketLeft"}, {KEY_RIGHT_BRACKET, "BracketRight"},
            {KEY_BACKSLASH, "Backslash"}, {KEY_MINUS, "Minus"}, {KEY_EQUAL, "Equal"}, {KEY_GRAVE, "Backquote"},
            {KEY_KP_ENTER, "NumpadEnter"}, {KEY_KP_ADD, "NumpadAdd"}, {KEY_KP_SUBTRACT, "NumpadSubtract"},
            {KEY_KP_MULTIPLY, "NumpadMultiply"}, {KEY_KP_DIVIDE, "NumpadDivide"}, {KEY_KP_DECIMAL, "NumpadDecimal"},
            {kMouseButton + MOUSE_BUTTON_LEFT, "Mouse Left"}, {kMouseButton + MOUSE_BUTTON_RIGHT, "Mouse Right"},
            {kMouseButton + MOUSE_BUTTON_MIDDLE, "Mouse Middle"}, {kMouseButton + MOUSE_BUTTON_SIDE, "Mouse 4"},
            {kMouseButton + MOUSE_BUTTON_EXTRA, "Mouse 5"}, {kWheelUp, "Wheel Up"}, {kWheelDown, "Wheel Down"}};

        bool sameName(const std::string &a, const char *b)
        {
            size_t i = 0;
            for (; i < a.size() && b[i]; ++i)
            {
                if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
                    return false;
            }
            return i == a.size() && !b[i];
        }

        std::string padName(int code)
        {
            for (const Name &entry : kPadNames)
            {
                if (entry.code == code)
                    return entry.name;
            }
            return {};
        }

        int padCode(const std::string &name)
        {
            for (const Name &entry : kPadNames)
            {
                if (sameName(name, entry.name))
                    return entry.code;
            }
            return 0;
        }

        std::string keyName(int code)
        {
            for (const Name &entry : kKeyNames)
            {
                if (entry.code == code)
                    return entry.name;
            }
            if ((code >= KEY_A && code <= KEY_Z) || (code >= KEY_ZERO && code <= KEY_NINE))
                return std::string(1, static_cast<char>(code));
            if (code >= KEY_KP_0 && code <= KEY_KP_9)
                return "Numpad " + std::to_string(code - KEY_KP_0);
            return code > 0 ? "Key " + std::to_string(code) : "";
        }

        int keyCode(const std::string &name)
        {
            for (const Name &entry : kKeyNames)
            {
                if (sameName(name, entry.name))
                    return entry.code;
            }
            int number = 0;
            if (name.size() == 1 && std::isalnum(static_cast<unsigned char>(name[0])))
                return std::toupper(static_cast<unsigned char>(name[0]));
            if (std::sscanf(name.c_str(), "Numpad %d", &number) == 1 && number >= 0 && number <= 9)
                return KEY_KP_0 + number;
            if (std::sscanf(name.c_str(), "Key %d", &number) == 1 && number > 0 && number < kMouseButton)
                return number;
            return 0;
        }

        // A binding in files up to 0.3.2: numbers.
        bool oldBinding(const std::string &value, Binding &bind)
        {
            return std::sscanf(value.c_str(), "%d,%d,%d", &bind.pad, &bind.key[0], &bind.key[1]) == 3;
        }

        Controls sanitize(Controls c)
        {
            auto limit = [](float &value, float low, float high, float fallback)
            { value = value >= low && value <= high ? value : (value < low ? low : (value > high ? high : fallback)); };
            if (c.mouse == Use::Move)
                c.mouse = Use::Nothing;
            limit(c.deadZone, 0.0f, 0.5f, 0.10f);
            limit(c.cameraSpeed, 0.25f, 3.0f, 1.0f);
            limit(c.cameraDistance, 0.7f, 1.6f, 1.0f);
            limit(c.recenterSeconds, 0.0f, 30.0f, 3.0f);
            limit(c.sweepSpeed, 0.25f, 3.0f, 1.0f);
            limit(c.mouseSpeed, 0.1f, 5.0f, 1.0f);
            limit(c.rumble, 0.0f, 1.0f, 1.0f);
            return c;
        }

        void save(const Values &values, const Controls &c)
        {
            std::ofstream out(kFile, std::ios::trunc);
            if (!out)
                return;
            out << "gs_scale=" << values.gsScale << "\n";
            out << "aspect=" << values.aspect << "\n";
            out << "fps=" << values.fps << "\n";
            out << "show_perf=" << values.showPerf << "\n";
            out << "flicker_filter=" << (values.flickerFilter ? 1 : 0) << "\n";
            out << "fullscreen=" << (values.fullscreen ? 1 : 0) << "\n";
            out << "ambient_occlusion=" << (values.ambientOcclusion ? 1 : 0) << "\n";
            out << "bump_maps=" << (values.bumpMaps ? 1 : 0) << "\n";
            out << "ray_tracing=" << (values.rayTracing ? 1 : 0) << "\n";
            out << "skip_intro=" << (values.skipIntro ? 1 : 0) << "\n";
            out << "skip_level_movies=" << (values.skipLevelMovies ? 1 : 0) << "\n";
            out << "pause_unfocused=" << (values.pauseUnfocused ? 1 : 0) << "\n";
            out << "pause_in_menu=" << (values.pauseInMenu ? 1 : 0) << "\n";
            out << "check_updates=" << (values.checkUpdates ? 1 : 0) << "\n";
            out << "volume=" << values.volume << "\n";
            out << writeControls(c);
        }

        struct Stored
        {
            Values values;
            Controls controls;
        };

        Stored load()
        {
            Values values;
            Controls c = defaultControls();
            if (std::ifstream in(kFile); in)
            {
                std::stringstream text;
                text << in.rdbuf();
                c = readControls(text.str());
                std::string line;
                while (std::getline(text, line))
                {
                    const size_t eq = line.find('=');
                    if (eq == std::string::npos)
                        continue;
                    const std::string key = line.substr(0, eq);
                    const std::string value = line.substr(eq + 1);
                    if (key == "gs_scale")
                        values.gsScale = std::atoi(value.c_str());
                    else if (key == "aspect")
                        values.aspect = parseAspect(value.c_str());
                    else if (key == "fps")
                        values.fps = std::atof(value.c_str());
                    else if (key == "show_perf")
                        values.showPerf = std::atoi(value.c_str());
                    else if (key == "flicker_filter")
                        values.flickerFilter = std::atoi(value.c_str()) != 0;
                    const bool on = std::atoi(value.c_str()) != 0;
                    const float number = static_cast<float>(std::atof(value.c_str()));
                    if (key == "ambient_occlusion")
                        values.ambientOcclusion = on;
                    if (key == "bump_maps")
                        values.bumpMaps = on;
                    if (key == "ray_tracing")
                        values.rayTracing = on;
                    if (key == "fullscreen")
                        values.fullscreen = on;
                    else if (key == "skip_intro")
                        values.skipIntro = on;
                    else if (key == "skip_level_movies")
                        values.skipLevelMovies = on;
                    else if (key == "pause_unfocused")
                        values.pauseUnfocused = on;
                    else if (key == "pause_in_menu")
                        values.pauseInMenu = on;
                    else if (key == "check_updates")
                        values.checkUpdates = on;
                    else if (key == "volume")
                        values.volume = number;
                }
            }
            if (const char *scale = std::getenv("PS2X_GS_SCALE"))
                values.gsScale = std::atoi(scale);
            if (const char *aspect = std::getenv("PS2X_ASPECT"))
                values.aspect = parseAspect(aspect);
            if (const char *fps = std::getenv("PS2X_KRI_FPS"))
                values.fps = std::atof(fps);
            if (const char *perf = std::getenv("PS2X_SHOW_PERF"))
                values.showPerf = std::atoi(perf);
            if (const char *volume = std::getenv("PS2X_VOLUME"))
                values.volume = static_cast<float>(std::atof(volume));
            if (const char *full = std::getenv("PS2X_FULLSCREEN"))
                values.fullscreen = full[0] == '1';
            if (const char *modern = std::getenv("PS2X_MODERN_CAMERA"))
            {
                c.rightStick = modern[0] == '1' ? Use::Both : Use::Targeter;
                if (c.mouse != Use::Nothing)
                    c.mouse = c.rightStick;
            }
            return {sanitize(values), sanitize(c)};
        }

        std::mutex &lock()
        {
            static std::mutex mutex;
            return mutex;
        }

        Stored &current()
        {
            static Stored stored = load();
            return stored;
        }
    }

    const ActionInfo &actionInfo(int action) { return kActions[action]; }

    Controls defaultControls()
    {
        Controls c;
        auto set = [&c](Action action, int pad, int key, int second = 0) { c.bind[action] = {pad, {key, second}}; };
        set(kUp, GAMEPAD_BUTTON_LEFT_FACE_UP, KEY_UP);
        set(kDown, GAMEPAD_BUTTON_LEFT_FACE_DOWN, KEY_DOWN);
        set(kLeft, GAMEPAD_BUTTON_LEFT_FACE_LEFT, KEY_LEFT);
        set(kRight, GAMEPAD_BUTTON_LEFT_FACE_RIGHT, KEY_RIGHT);
        set(kCross, GAMEPAD_BUTTON_RIGHT_FACE_DOWN, KEY_SPACE, KEY_X);
        set(kCircle, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT, KEY_C, kMouseButton + MOUSE_BUTTON_RIGHT);
        set(kSquare, GAMEPAD_BUTTON_RIGHT_FACE_LEFT, KEY_Z, kMouseButton + MOUSE_BUTTON_LEFT);
        set(kTriangle, GAMEPAD_BUTTON_RIGHT_FACE_UP, KEY_V, KEY_F);
        set(kL1, GAMEPAD_BUTTON_LEFT_TRIGGER_1, KEY_Q);
        set(kR1, GAMEPAD_BUTTON_RIGHT_TRIGGER_1, KEY_E);
        set(kL2, GAMEPAD_BUTTON_LEFT_TRIGGER_2, KEY_LEFT_SHIFT);
        set(kR2, GAMEPAD_BUTTON_RIGHT_TRIGGER_2, KEY_RIGHT_SHIFT, KEY_R);
        set(kL3, 0, 0);
        set(kR3, GAMEPAD_BUTTON_RIGHT_THUMB, KEY_G);
        set(kStart, GAMEPAD_BUTTON_MIDDLE_RIGHT, KEY_ENTER, KEY_ESCAPE);
        set(kSelect, GAMEPAD_BUTTON_MIDDLE_LEFT, KEY_TAB);
        set(kMoveUp, 0, KEY_W);
        set(kMoveDown, 0, KEY_S);
        set(kMoveLeft, 0, KEY_A);
        set(kMoveRight, 0, KEY_D);
        set(kLookUp, 0, KEY_I);
        set(kLookDown, 0, KEY_K);
        set(kLookLeft, 0, KEY_J);
        set(kLookRight, 0, KEY_L);
        // The game does not use L3.
        set(kTargetHold, GAMEPAD_BUTTON_LEFT_THUMB, KEY_LEFT_CONTROL, kMouseButton + MOUSE_BUTTON_MIDDLE);
        set(kSweepLeft, 0, KEY_ONE);
        set(kSweepRight, 0, KEY_THREE);
        set(kRecenter, 0, KEY_B);
        return c;
    }

    bool Controls::usesCamera() const
    {
        for (const Use use : {leftStick, rightStick, mouse, touchpad})
        {
            if (use == Use::Camera || use == Use::Both)
                return true;
        }
        for (const int action : {kCameraUp, kCameraDown, kCameraLeft, kCameraRight})
        {
            if (bind[action].pad != 0 || bind[action].key[0] != 0 || bind[action].key[1] != 0)
                return true;
        }
        return false;
    }

    std::string writeControls(const Controls &c)
    {
        std::ostringstream out;
        auto use = [](Use value) { return kUses[static_cast<int>(value)]; };
        out << "left_stick=" << use(c.leftStick) << "\n";
        out << "right_stick=" << use(c.rightStick) << "\n";
        out << "mouse_use=" << use(c.mouse) << "\n";
        out << "touchpad_use=" << use(c.touchpad) << "\n";
        out << "dead_zone=" << c.deadZone << "\n";
        out << "target_toggle=" << (c.targetToggle ? 1 : 0) << "\n";
        out << "camera_speed=" << c.cameraSpeed << "\n";
        out << "invert_x=" << (c.invertX ? 1 : 0) << "\n";
        out << "invert_y=" << (c.invertY ? 1 : 0) << "\n";
        out << "camera_distance=" << c.cameraDistance << "\n";
        out << "recenter_seconds=" << c.recenterSeconds << "\n";
        out << "sweep_speed=" << c.sweepSpeed << "\n";
        out << "mouse_speed=" << c.mouseSpeed << "\n";
        out << "rumble=" << c.rumble << "\n";
        out << "haptics=" << (c.haptics ? 1 : 0) << "\n";
        out << "adaptive_triggers=" << (c.triggers ? 1 : 0) << "\n";
        out << "prompts=" << c.prompts << "\n";
        // Apart, because A, B, X and Y are keys and buttons.
        for (int i = 0; i < kActionCount; ++i)
            out << "pad." << kActions[i].id << "=" << padName(c.bind[i].pad) << "\n";
        for (int i = 0; i < kActionCount; ++i)
        {
            const std::string first = keyName(c.bind[i].key[0]), second = keyName(c.bind[i].key[1]);
            out << "key." << kActions[i].id << "=" << first << (first.empty() || second.empty() ? "" : "|") << second << "\n";
        }
        return out.str();
    }

    Controls readControls(const std::string &text)
    {
        Controls c = defaultControls();
        // Up to 0.3.2: switches instead of a use for each stick, and bind.*.
        // They count only where the file has no new line.
        bool oldModern = false, oldMouse = false, oldTouchpad = true;
        bool hasRight = false, hasMouse = false, hasTouchpad = false;
        Binding old[kActionCount];
        bool hasOld[kActionCount] = {}, hasPad[kActionCount] = {}, hasKey[kActionCount] = {};

        std::istringstream in(text);
        std::string line;
        while (std::getline(in, line))
        {
            while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back())))
                line.pop_back();
            const size_t eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            const std::string key = line.substr(0, eq);
            const std::string value = line.substr(eq + 1);
            const bool on = std::atoi(value.c_str()) != 0;
            const float number = static_cast<float>(std::atof(value.c_str()));
            auto use = [&value](Use &target)
            {
                for (size_t i = 0; i < std::size(kUses); ++i)
                {
                    if (sameName(value, kUses[i]))
                    {
                        target = static_cast<Use>(i);
                        return true;
                    }
                }
                return false;
            };
            if (key == "left_stick")
                use(c.leftStick);
            else if (key == "right_stick")
                hasRight = use(c.rightStick);
            else if (key == "mouse_use")
                hasMouse = use(c.mouse);
            else if (key == "touchpad_use")
                hasTouchpad = use(c.touchpad);
            else if (key == "modern_camera")
                oldModern = on;
            else if (key == "mouse")
                oldMouse = on;
            else if (key == "touchpad")
                oldTouchpad = on;
            else if (key == "dead_zone")
                c.deadZone = number;
            else if (key == "target_toggle")
                c.targetToggle = on;
            else if (key == "camera_speed")
                c.cameraSpeed = number;
            else if (key == "invert_x")
                c.invertX = on;
            else if (key == "invert_y")
                c.invertY = on;
            else if (key == "camera_distance")
                c.cameraDistance = number;
            else if (key == "recenter_seconds")
                c.recenterSeconds = number;
            else if (key == "sweep_speed")
                c.sweepSpeed = number;
            else if (key == "mouse_speed")
                c.mouseSpeed = number;
            else if (key == "rumble")
                c.rumble = number;
            else if (key == "haptics")
                c.haptics = on;
            else if (key == "adaptive_triggers")
                c.triggers = on;
            else if (key == "prompts")
                c.prompts = std::clamp(std::atoi(value.c_str()), 0, 3);
            else if (const size_t dot = key.find('.'); dot != std::string::npos)
            {
                const std::string kind = key.substr(0, dot);
                for (int i = 0; i < kActionCount; ++i)
                {
                    if (key.compare(dot + 1, std::string::npos, kActions[i].id) != 0)
                        continue;
                    if (kind == "bind")
                        hasOld[i] = oldBinding(value, old[i]);
                    else if (kind == "pad")
                    {
                        hasPad[i] = true;
                        c.bind[i].pad = padCode(value.substr(0, value.find('|')));
                    }
                    else if (kind == "key")
                    {
                        hasKey[i] = true;
                        c.bind[i].key[0] = c.bind[i].key[1] = 0;
                        std::istringstream names(value);
                        std::string name;
                        for (int slot = 0; slot < 2 && std::getline(names, name, '|');)
                        {
                            if (const int code = keyCode(name))
                                c.bind[i].key[slot++] = code;
                        }
                    }
                }
            }
        }
        if (!hasRight)
            c.rightStick = oldModern ? Use::Both : Use::Targeter;
        if (!hasMouse)
            c.mouse = oldMouse ? (oldModern ? Use::Both : Use::Targeter) : Use::Nothing;
        if (!hasTouchpad)
            c.touchpad = oldTouchpad ? Use::Targeter : Use::Nothing;
        for (int i = 0; i < kActionCount; ++i)
        {
            if (hasOld[i] && !hasPad[i])
                c.bind[i].pad = old[i].pad;
            if (hasOld[i] && !hasKey[i])
            {
                c.bind[i].key[0] = old[i].key[0];
                c.bind[i].key[1] = old[i].key[1];
            }
        }
        return sanitize(c);
    }

    Controls controls()
    {
        std::lock_guard<std::mutex> guard(lock());
        return current().controls;
    }

    void setControls(const Controls &controls)
    {
        std::lock_guard<std::mutex> guard(lock());
        current().controls = sanitize(controls);
        save(current().values, current().controls);
    }

    double parseAspect(const char *text)
    {
        double w = 0.0;
        double h = 0.0;
        if (text && std::sscanf(text, "%lf:%lf", &w, &h) == 2 && w > 0.0 && h > 0.0)
            return w / h;
        if (text && std::sscanf(text, "%lf", &w) == 1)
            return w;
        return 0.0;
    }

    namespace
    {
        // Read on every GS draw: readers copy the published snapshot without
        // a lock. set() fills the other one and then publishes it.
        Values g_snapshots[2];
        std::atomic<int> g_published{-1};
    }

    Values get()
    {
        int index = g_published.load(std::memory_order_acquire);
        if (index < 0)
        {
            std::lock_guard<std::mutex> guard(lock());
            index = g_published.load(std::memory_order_relaxed);
            if (index < 0)
            {
                g_snapshots[0] = current().values;
                index = 0;
                g_published.store(0, std::memory_order_release);
            }
        }
        return g_snapshots[index];
    }

    void set(const Values &values)
    {
        std::lock_guard<std::mutex> guard(lock());
        current().values = sanitize(values);
        save(current().values, current().controls);
        const int next = g_published.load(std::memory_order_relaxed) == 0 ? 1 : 0;
        g_snapshots[next] = current().values;
        g_published.store(next, std::memory_order_release);
    }
}
