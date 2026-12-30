#include "ps2_options_menu.h"

#include "imgui.h"
#include "rlImGui.h"
#include "runtime/gs/gs_gpu.h"
#include "runtime/ps2_dualsense.h"
#include "runtime/ps2_remix.h"
#include "runtime/ps2_settings.h"
#include "runtime/ps2_update.h"
#include "raylib.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>

namespace
{
    // The PS2 frame most games draw; only used to show the resulting size.
    constexpr int kNativeWidth = 512;
    constexpr int kNativeHeight = 448;

    struct Aspect
    {
        const char *label;
        double ratio;
    };
    constexpr Aspect kAspects[] = {
        {"4:3 (original)", 4.0 / 3.0},
        {"16:10", 16.0 / 10.0},
        {"16:9", 16.0 / 9.0},
        {"21:9", 21.0 / 9.0},
        {"2.4:1", 2.4},
        {"32:9", 32.0 / 9.0},
    };

    constexpr double kFrameRates[] = {30.0, 60.0, 90.0, 120.0, 144.0, 165.0, 240.0, 1000.0};

    void frameRateLabel(double fps, char *out, size_t size)
    {
        if (fps >= 1000.0)
            std::snprintf(out, size, "Uncapped");
        else if (fps == 60.0)
            std::snprintf(out, size, "60 (original)");
        else
            std::snprintf(out, size, "%.0f", fps);
    }

    using ps2x::settings::Controls;

    const char *padButtonName(int button)
    {
        static const char *const kNames[] = {
            "-", "D-pad up", "D-pad right", "D-pad down", "D-pad left", "Y / Triangle", "B / Circle", "A / Cross", "X / Square",
            "LB / L1", "LT / L2", "RB / R1", "RT / R2", "Back / Select", "Guide", "Start", "L3 (stick in)", "R3 (stick in)"};
        return button >= 0 && button < static_cast<int>(std::size(kNames)) ? kNames[button] : "?";
    }

    void keyName(int key, char *out, size_t size)
    {
        struct Named
        {
            int key;
            const char *name;
        };
        static constexpr Named kNamed[] = {
            {0, "-"}, {KEY_SPACE, "Space"}, {KEY_ESCAPE, "Esc"}, {KEY_ENTER, "Enter"}, {KEY_TAB, "Tab"},
            {KEY_BACKSPACE, "Backspace"}, {KEY_INSERT, "Insert"}, {KEY_DELETE, "Delete"}, {KEY_RIGHT, "Right"},
            {KEY_LEFT, "Left"}, {KEY_DOWN, "Down"}, {KEY_UP, "Up"}, {KEY_PAGE_UP, "Page up"}, {KEY_PAGE_DOWN, "Page down"},
            {KEY_HOME, "Home"}, {KEY_END, "End"}, {KEY_CAPS_LOCK, "Caps lock"}, {KEY_LEFT_SHIFT, "Left Shift"},
            {KEY_LEFT_CONTROL, "Left Ctrl"}, {KEY_LEFT_ALT, "Left Alt"}, {KEY_RIGHT_SHIFT, "Right Shift"},
            {KEY_RIGHT_CONTROL, "Right Ctrl"}, {KEY_RIGHT_ALT, "Right Alt"}, {KEY_KP_ENTER, "Num Enter"},
            {ps2x::settings::kMouseButton + MOUSE_BUTTON_LEFT, "Left mouse"},
            {ps2x::settings::kMouseButton + MOUSE_BUTTON_RIGHT, "Right mouse"},
            {ps2x::settings::kMouseButton + MOUSE_BUTTON_MIDDLE, "Middle mouse"},
            {ps2x::settings::kMouseButton + MOUSE_BUTTON_SIDE, "Mouse 4"},
            {ps2x::settings::kMouseButton + MOUSE_BUTTON_EXTRA, "Mouse 5"}};
        for (const Named &named : kNamed)
        {
            if (named.key == key)
            {
                std::snprintf(out, size, "%s", named.name);
                return;
            }
        }
        if (key >= KEY_KP_0 && key <= KEY_KP_9)
            std::snprintf(out, size, "Num %d", key - KEY_KP_0);
        else if (key > 32 && key < 127)
            std::snprintf(out, size, "%c", key);
        else
            std::snprintf(out, size, "Key %d", key);
    }

    // The binding being changed: action and slot (0 pad, 1 and 2 keys).
    int g_waitAction = -1;
    int g_waitSlot = 0;
    int g_waitFrames = 0;

    // Takes the next press for the waiting binding; true when one was set.
    bool capturePress(Controls &controls)
    {
        if (g_waitAction < 0)
            return false;
        // The click or press that started the wait does not count.
        if (++g_waitFrames < 3)
        {
            while (GetKeyPressed() != 0)
            {
            }
            return false;
        }
        ps2x::settings::Binding &bind = controls.bind[g_waitAction];
        if (IsKeyPressed(KEY_BACKSPACE))
        {
            (g_waitSlot == 0 ? bind.pad : bind.key[g_waitSlot - 1]) = 0;
            g_waitAction = -1;
            return true;
        }
        if (g_waitSlot == 0)
        {
            for (int pad = 0; pad < 4; ++pad)
            {
                for (int button = GAMEPAD_BUTTON_LEFT_FACE_UP; button <= GAMEPAD_BUTTON_RIGHT_THUMB; ++button)
                {
                    if (IsGamepadAvailable(pad) && IsGamepadButtonPressed(pad, button))
                    {
                        bind.pad = button;
                        g_waitAction = -1;
                        return true;
                    }
                }
            }
            if (IsKeyPressed(KEY_ESCAPE))
                g_waitAction = -1;
            return false;
        }
        for (int button = MOUSE_BUTTON_LEFT; button <= MOUSE_BUTTON_EXTRA; ++button)
        {
            if (IsMouseButtonPressed(button))
            {
                bind.key[g_waitSlot - 1] = ps2x::settings::kMouseButton + button;
                g_waitAction = -1;
                return true;
            }
        }
        const int key = GetKeyPressed();
        if (key == 0 || (key >= KEY_F1 && key <= KEY_F12)) // F keys belong to the program
            return false;
        bind.key[g_waitSlot - 1] = key;
        g_waitAction = -1;
        return true;
    }

    bool percent(const char *label, float &value, float low, float high)
    {
        float shown = value * 100.0f;
        if (!ImGui::SliderFloat(label, &shown, low * 100.0f, high * 100.0f, "%.0f%%"))
            return false;
        value = shown / 100.0f;
        return true;
    }

    bool drawCamera(Controls &c)
    {
        bool changed = false;
        int style = c.modernCamera ? 1 : 0;
        if (ImGui::Combo("Right stick", &style, "Sweeps the targeter (original)\0Turns the camera (modern)\0"))
        {
            c.modernCamera = style == 1;
            changed = true;
        }
        if (c.modernCamera)
        {
            char key[32];
            const ps2x::settings::Binding &bind = c.bind[ps2x::settings::kTargetHold];
            keyName(bind.key[0], key, sizeof(key));
            ImGui::TextDisabled("To target: %s [%s] or [%s], then sweep with the right stick.",
                                c.targetToggle ? "press" : "hold", padButtonName(bind.pad), key);
            int toggle = c.targetToggle ? 1 : 0;
            if (ImGui::Combo("Targeter modifier", &toggle, "Hold\0Press to switch on and off\0"))
            {
                c.targetToggle = toggle == 1;
                changed = true;
            }
            changed |= percent("Camera speed", c.cameraSpeed, 0.25f, 3.0f);
            changed |= ImGui::Checkbox("Invert left/right", &c.invertX);
            ImGui::SameLine();
            changed |= ImGui::Checkbox("Invert up/down", &c.invertY);
            changed |= percent("Camera distance", c.cameraDistance, 0.7f, 1.6f);
            changed |= ImGui::SliderFloat("Back to the game's camera", &c.recenterSeconds, 0.0f, 10.0f,
                                          c.recenterSeconds < 0.05f ? "never" : "after %.1f s of walking");
        }
        ImGui::Separator();
        changed |= percent("Sweep key speed", c.sweepSpeed, 0.25f, 3.0f);
        ImGui::TextDisabled("\"Sweep targeter left/right\" (Controls tab) turn the targeter without a stick.");
        return changed;
    }

    // Linux, and Windows when another program keeps the controller to itself:
    // the buttons work, the extras below don't.
    bool dualsenseListed()
    {
        for (int pad = 0; pad < 4; ++pad)
        {
            const char *name = IsGamepadAvailable(pad) ? GetGamepadName(pad) : nullptr;
            if (name && (std::strstr(name, "PS5") || std::strstr(name, "DualSense")))
                return true;
        }
        return false;
    }

    bool drawControls(Controls &c)
    {
        bool changed = false;
        changed |= percent("Stick dead zone", c.deadZone, 0.0f, 0.5f);
        changed |= percent("Rumble", c.rumble, 0.0f, 1.0f);
        changed |= ImGui::Combo("Button pictures", &c.prompts, "Device in use\0PlayStation\0Xbox\0Keyboard\0");
        const char *dualsense = ps2x::dualsense::connected() ? "connected"
                                : dualsenseListed()          ? "connected as a plain controller"
                                                             : "not connected";
        if (ImGui::TreeNode("dualsense", "DualSense (%s)", dualsense))
        {
            changed |= ImGui::Checkbox("Touchpad sweeps the targeter", &c.touchpad);
            changed |= ImGui::Checkbox("Adaptive triggers", &c.triggers);
            changed |= ImGui::Checkbox("Haptics instead of rumble (USB cable only)", &c.haptics);
            ImGui::TreePop();
        }
        changed |= ImGui::Checkbox("Use the mouse as the right stick", &c.mouse);
        if (c.mouse)
            changed |= percent("Mouse speed", c.mouseSpeed, 0.1f, 5.0f);
        if (g_waitAction >= 0)
            ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.2f, 1.0f), "Press the new %s for \"%s\" (Backspace clears)",
                               g_waitSlot == 0 ? "controller button" : "key or mouse button",
                               ps2x::settings::actionInfo(g_waitAction).label);
        else
            ImGui::TextDisabled("Click a binding to change it.");
        if (ImGui::BeginTable("bindings", 4, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV,
                              ImVec2(560.0f, 240.0f)))
        {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthFixed, 185.0f);
            ImGui::TableSetupColumn("Controller");
            ImGui::TableSetupColumn("Key");
            ImGui::TableSetupColumn("Second key");
            ImGui::TableHeadersRow();
            for (int action = 0; action < ps2x::settings::kActionCount; ++action)
            {
                ImGui::PushID(action);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(ps2x::settings::actionInfo(action).label);
                for (int slot = 0; slot < 3; ++slot)
                {
                    ImGui::TableNextColumn();
                    char name[32];
                    if (slot == 0)
                        std::snprintf(name, sizeof(name), "%s", padButtonName(c.bind[action].pad));
                    else
                        keyName(c.bind[action].key[slot - 1], name, sizeof(name));
                    char label[48];
                    const bool waiting = g_waitAction == action && g_waitSlot == slot;
                    std::snprintf(label, sizeof(label), "%s##%d", waiting ? "..." : name, slot);
                    if (ImGui::Selectable(label, waiting) && g_waitAction < 0)
                    {
                        g_waitAction = action;
                        g_waitSlot = slot;
                        g_waitFrames = 0;
                    }
                }
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        if (ImGui::Button("Reset bindings"))
        {
            const Controls defaults = ps2x::settings::defaultControls();
            for (int action = 0; action < ps2x::settings::kActionCount; ++action)
                c.bind[action] = defaults.bind[action];
            changed = true;
        }
        return changed;
    }

#if defined(_WIN32)
    // The switch, or the download it needs first.
    bool drawRayTracing(ps2x::settings::Values &values)
    {
        using ps2x::update::State;
        static ps2x::update::Updater remix;
        bool changed = false;
        const State state = remix.state();
        if (ps2x::remix::installed())
        {
            changed = ImGui::Checkbox("Ray tracing (RTX Remix)", &values.rayTracing);
            const std::string problem = ps2x::remix::problem();
            if (!problem.empty())
                ImGui::TextWrapped("%s", problem.c_str());
            else
                ImGui::TextDisabled("Experimental. Needs a graphics card with ray tracing. Alt+X opens Remix's own menu.");
        }
        else if (state == State::Downloading || state == State::Installing)
        {
            ImGui::ProgressBar(state == State::Downloading ? remix.progress() : 1.0f, ImVec2(ImGui::CalcItemWidth(), 0),
                               state == State::Downloading ? "Getting RTX Remix" : "Installing RTX Remix");
            ImGui::SameLine();
            ImGui::BeginDisabled(state == State::Installing);
            if (ImGui::Button("Cancel##remix"))
                remix.cancel();
            ImGui::EndDisabled();
        }
        else
        {
            if (ImGui::Button(state == State::Failed ? "Try again##remix" : "Get ray tracing (RTX Remix)..."))
                remix.installRemix(ps2x::remix::runtimeFolder());
            if (state == State::Failed)
                ImGui::TextWrapped("%s", remix.error().c_str());
            else
                ImGui::TextDisabled("Experimental, for graphics cards with ray tracing. Downloads 232 MB from NVIDIA.");
        }
        return changed;
    }
#endif
}

void PS2OptionsMenu::drawTabs()
{
    ps2x::settings::Values values = ps2x::settings::get();
    bool changed = false;
    ps2x::settings::Controls controls = ps2x::settings::controls();
    bool controlsChanged = capturePress(controls);

        static const bool testTabs = std::getenv("PS2X_TEST_TAB") != nullptr;
        static const int testTab = testTabs ? std::atoi(std::getenv("PS2X_TEST_TAB")) : -1;
        auto tab = [](int index) { return index == testTab ? ImGuiTabItemFlags_SetSelected : 0; };
        ImGui::BeginTabBar("tabs");
        if (ImGui::BeginTabItem("Display", nullptr, tab(0)))
        {

        if (ImGui::Checkbox("Fullscreen (Alt+Enter, F11)", &values.fullscreen))
            changed = true;

        char preview[64];
        std::snprintf(preview, sizeof(preview), "%dx (%dx%d)", values.gsScale, kNativeWidth * values.gsScale,
                      kNativeHeight * values.gsScale);
        if (ImGui::BeginCombo("Internal resolution", preview))
        {
            for (int scale = 1; scale <= 8; ++scale)
            {
                char label[64];
                std::snprintf(label, sizeof(label), scale == 1 ? "%dx (%dx%d, native)" : "%dx (%dx%d)", scale,
                              kNativeWidth * scale, kNativeHeight * scale);
                if (ImGui::Selectable(label, values.gsScale == scale))
                {
                    values.gsScale = scale;
                    changed = true;
                }
            }
            ImGui::EndCombo();
        }

        const char *aspectPreview = "Custom";
        for (const Aspect &aspect : kAspects)
        {
            if (std::fabs(aspect.ratio - values.aspect) < 0.005)
                aspectPreview = aspect.label;
        }
        if (ImGui::BeginCombo("Aspect ratio", aspectPreview))
        {
            for (const Aspect &aspect : kAspects)
            {
                if (ImGui::Selectable(aspect.label, std::fabs(aspect.ratio - values.aspect) < 0.005))
                {
                    values.aspect = aspect.ratio;
                    changed = true;
                }
            }
            ImGui::EndCombo();
        }
        ImGui::TextDisabled("Wider ratios widen the game's view; the window keeps its shape.");

        char fpsPreview[32];
        frameRateLabel(values.fps, fpsPreview, sizeof(fpsPreview));
        if (ImGui::BeginCombo("Frame rate cap", fpsPreview))
        {
            for (const double fps : kFrameRates)
            {
                char label[32];
                frameRateLabel(fps, label, sizeof(label));
                if (ImGui::Selectable(label, values.fps == fps))
                {
                    values.fps = fps;
                    changed = true;
                }
            }
            ImGui::EndCombo();
        }
        ImGui::TextDisabled("Game time follows the real clock, so speed stays correct at any rate.");

        changed |= ImGui::Checkbox("Ambient occlusion", &values.ambientOcclusion);
        ImGui::TextDisabled("Soft shade in corners and folds.");
        changed |= ImGui::Checkbox("Bump maps", &values.bumpMaps);
        ImGui::TextDisabled("Gives the painted surfaces some relief. Best at 2x resolution or more.");

#if defined(_WIN32)
        changed |= drawRayTracing(values);
#endif

        if (ImGui::Checkbox("Flicker filter (original)", &values.flickerFilter))
            changed = true;
        ImGui::TextDisabled("Blends each line with the next, as the PS2 did for TVs; softer image.");

        if (ImGui::Combo("Performance counter (F3)", &values.showPerf, "Off\0Frame rate\0Frame rate and stage times\0"))
            changed = true;
        ImGui::TextDisabled("With stage times on, ps2x_perf.csv is written next to the settings file.");

        if (ImGui::Checkbox("Show collision (debug)", &values.showCollision))
            changed = true;
        ImGui::TextDisabled("The game's developer overlay: collision geometry is tinted.");
        ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Camera", nullptr, tab(1)))
        {
            controlsChanged |= drawCamera(controls);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Controls", nullptr, tab(2)))
        {
            controlsChanged |= drawControls(controls);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Game", nullptr, tab(3)))
        {
            changed |= percent("Volume", values.volume, 0.0f, 1.0f);
            changed |= ImGui::Checkbox("Skip logos and intro movie", &values.skipIntro);
            changed |= ImGui::Checkbox("Skip story movies before levels", &values.skipLevelMovies);
            changed |= ImGui::Checkbox("Pause while this menu is open", &values.pauseInMenu);
            changed |= ImGui::Checkbox("Pause when another window is in front", &values.pauseUnfocused);
            changed |= ImGui::Checkbox("Look for new versions when the launcher opens", &values.checkUpdates);
            ImGui::TextDisabled("F12 saves a screenshot at the internal resolution in the screenshots folder.");
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();

    if (changed)
        ps2x::settings::set(values);
    if (controlsChanged)
        ps2x::settings::setControls(controls);
}

bool PS2OptionsMenu::draw()
{
    if (!GsGpuOverlayActive())
        return false;

    rlImGuiBegin();
    ImGui::SetNextWindowPos(ImVec2(24.0f, 24.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(420.0f, 0.0f), ImGuiCond_FirstUseEver);
    bool open = true;
    bool quit = false;
    if (ImGui::Begin("Options", &open, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::TextDisabled("F2 (or Select + R3) closes this menu. Changes apply immediately and are saved.");
        ImGui::Separator();
        drawTabs();
        ImGui::Separator();
        if (ImGui::Button("Close"))
            open = false;
        ImGui::SameLine();
        quit = ImGui::Button("Quit game");
        ImGui::SameLine();
        ImGui::TextDisabled("Save in the game first.");
    }
    ImGui::End();
    rlImGuiEnd();
    if (!open)
        g_waitAction = -1;
    if (!open)
        GsGpuSetOverlay(false);
    return quit;
}
