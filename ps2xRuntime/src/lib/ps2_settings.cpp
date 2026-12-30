#include "runtime/ps2_settings.h"

#include "ps2_host_backend.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <string>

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
            {"sweep_right", "Sweep targeter right"}, {"recenter", "Recentre camera"}};

        Controls sanitize(Controls c)
        {
            auto limit = [](float &value, float low, float high, float fallback)
            { value = value >= low && value <= high ? value : (value < low ? low : (value > high ? high : fallback)); };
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
            out << "dead_zone=" << c.deadZone << "\n";
            out << "modern_camera=" << (c.modernCamera ? 1 : 0) << "\n";
            out << "target_toggle=" << (c.targetToggle ? 1 : 0) << "\n";
            out << "camera_speed=" << c.cameraSpeed << "\n";
            out << "invert_x=" << (c.invertX ? 1 : 0) << "\n";
            out << "invert_y=" << (c.invertY ? 1 : 0) << "\n";
            out << "camera_distance=" << c.cameraDistance << "\n";
            out << "recenter_seconds=" << c.recenterSeconds << "\n";
            out << "sweep_speed=" << c.sweepSpeed << "\n";
            out << "mouse=" << (c.mouse ? 1 : 0) << "\n";
            out << "mouse_speed=" << c.mouseSpeed << "\n";
            out << "rumble=" << c.rumble << "\n";
            out << "haptics=" << (c.haptics ? 1 : 0) << "\n";
            out << "adaptive_triggers=" << (c.triggers ? 1 : 0) << "\n";
            out << "prompts=" << c.prompts << "\n";
            out << "touchpad=" << (c.touchpad ? 1 : 0) << "\n";
            // pad button, key, second key (raylib numbers, 1000+ = mouse button)
            for (int i = 0; i < kActionCount; ++i)
                out << "bind." << kActions[i].id << "=" << c.bind[i].pad << "," << c.bind[i].key[0] << "," << c.bind[i].key[1] << "\n";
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
                std::string line;
                while (std::getline(in, line))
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
                    else if (key == "dead_zone")
                        c.deadZone = number;
                    else if (key == "modern_camera")
                        c.modernCamera = on;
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
                    else if (key == "mouse")
                        c.mouse = on;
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
                    else if (key == "touchpad")
                        c.touchpad = on;
                    else if (key.rfind("bind.", 0) == 0)
                    {
                        for (int i = 0; i < kActionCount; ++i)
                        {
                            Binding b;
                            if (key.compare(5, std::string::npos, kActions[i].id) == 0 &&
                                std::sscanf(value.c_str(), "%d,%d,%d", &b.pad, &b.key[0], &b.key[1]) == 3)
                                c.bind[i] = b;
                        }
                    }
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
                c.modernCamera = modern[0] == '1';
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
