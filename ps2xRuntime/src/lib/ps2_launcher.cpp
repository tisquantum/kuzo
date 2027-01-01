// The launcher window: pick the disc, change settings, play. It closes before
// the game's own window opens.
#include "runtime/ps2_launch.h"

#include "ps2_options_menu.h"
#include "runtime/ps2_game_build.h"
#include "runtime/ps2_dualsense.h"
#include "runtime/ps2_input.h"
#include "runtime/ps2_settings.h"
#include "runtime/ps2_update.h"

#include "imgui.h"
#include "raylib.h"
#include "rlImGui.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace
{
    // docs/art/launcher.png, written by docs/art/build_art.py
    constexpr unsigned char kArt[] = {
#include "ps2_launcher_art.inc"
    };
    constexpr unsigned char kIcon[] = {
#include "ps2_launcher_icon.inc"
    };

    constexpr int kWidth = 1000, kHeight = 600, kArtWidth = 400;

    constexpr ImVec4 kGold{0.93f, 0.67f, 0.24f, 1.0f};
    constexpr ImVec4 kRed{0.90f, 0.42f, 0.32f, 1.0f};
    constexpr ImVec4 kGreen{0.55f, 0.78f, 0.45f, 1.0f};

    void applyStyle(float scale)
    {
        ImGuiStyle &style = ImGui::GetStyle();
        style = ImGuiStyle();
        style.WindowPadding = ImVec2(28, 24);
        style.FramePadding = ImVec2(12, 7);
        style.ItemSpacing = ImVec2(10, 9);
        style.FrameRounding = 5;
        style.PopupRounding = 5;
        style.GrabRounding = 4;
        style.TabRounding = 5;
        style.ScrollbarRounding = 6;
        style.WindowBorderSize = 0;
        style.ScaleAllSizes(scale);
        ImVec4 *c = style.Colors;
        c[ImGuiCol_Text] = ImVec4(0.95f, 0.91f, 0.84f, 1.0f);
        c[ImGuiCol_TextDisabled] = ImVec4(0.68f, 0.62f, 0.56f, 1.0f);
        c[ImGuiCol_WindowBg] = ImVec4(0.094f, 0.071f, 0.078f, 1.0f);
        c[ImGuiCol_PopupBg] = ImVec4(0.13f, 0.10f, 0.11f, 1.0f);
        c[ImGuiCol_FrameBg] = c[ImGuiCol_Button] = ImVec4(0.20f, 0.155f, 0.16f, 1.0f);
        c[ImGuiCol_FrameBgHovered] = c[ImGuiCol_ButtonHovered] = ImVec4(0.29f, 0.22f, 0.21f, 1.0f);
        c[ImGuiCol_FrameBgActive] = c[ImGuiCol_ButtonActive] = ImVec4(0.36f, 0.26f, 0.22f, 1.0f);
        c[ImGuiCol_Header] = c[ImGuiCol_Tab] = ImVec4(0.20f, 0.155f, 0.16f, 1.0f);
        c[ImGuiCol_HeaderHovered] = c[ImGuiCol_HeaderActive] = c[ImGuiCol_TabHovered] = ImVec4(0.42f, 0.28f, 0.19f, 1.0f);
        c[ImGuiCol_TabSelected] = ImVec4(0.36f, 0.24f, 0.17f, 1.0f);
        c[ImGuiCol_TabSelectedOverline] = c[ImGuiCol_CheckMark] = c[ImGuiCol_SliderGrab] = c[ImGuiCol_SliderGrabActive] = kGold;
        c[ImGuiCol_NavCursor] = kGold;
        c[ImGuiCol_TableHeaderBg] = ImVec4(0.16f, 0.12f, 0.13f, 1.0f);
    }

    bool goldButton(const char *label, ImVec2 size)
    {
        ImGui::PushStyleColor(ImGuiCol_Button, kGold);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.0f, 0.77f, 0.36f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.80f, 0.55f, 0.18f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.12f, 0.08f, 0.07f, 1.0f));
        const bool pressed = ImGui::Button(label, size);
        ImGui::PopStyleColor(4);
        return pressed;
    }

    // Making the game from the disc, on its own thread.
    class Build
    {
    public:
        ~Build() { stop(); }

        void start(const std::filesystem::path &elf)
        {
            stop();
            m_cancel = false;
            m_running = true;
            m_done = false;
            m_part = 0.0f;
            m_error.clear();
            m_begun = std::chrono::steady_clock::now();
            m_thread = std::thread([this, elf]
                                   {
                std::string error;
                const auto result = ps2x::build::make(elf, [this](double part, const std::string &text)
                {
                    std::lock_guard lock(m_mutex);
                    m_part = static_cast<float>(part);
                    m_text = text;
                    return !m_cancel; }, error);
                std::lock_guard lock(m_mutex);
                if (result == ps2x::build::Result::Failed)
                    m_error = error;
                m_done = result == ps2x::build::Result::Done;
                m_running = false; });
        }

        void stop()
        {
            m_cancel = true;
            if (m_thread.joinable())
                m_thread.join();
        }

        bool running() const { return m_running; }
        // Once, when it has finished well.
        bool takeDone() { return !m_running && m_done.exchange(false); }
        std::string error()
        {
            std::lock_guard lock(m_mutex);
            return m_error;
        }

        void draw(float scale)
        {
            std::lock_guard lock(m_mutex);
            ImGui::TextWrapped("%s...", m_text.empty() ? "Starting" : m_text.c_str());
            ImGui::PushStyleColor(ImGuiCol_PlotHistogram, kGold);
            ImGui::ProgressBar(m_part, ImVec2(-1.0f, 12.0f * scale), "");
            ImGui::PopStyleColor();
            const double gone = std::chrono::duration<double>(std::chrono::steady_clock::now() - m_begun).count();
            if (m_part > 0.3f && m_part < 0.97f)
            {
                const int left = static_cast<int>(gone * (1.0 - m_part) / m_part / 60.0 + 1.0);
                ImGui::TextDisabled("About %d minute%s left. This happens only once.", left, left == 1 ? "" : "s");
            }
            else
                ImGui::TextDisabled("This takes a few minutes and happens only once.");
        }

    private:
        std::thread m_thread;
        std::mutex m_mutex;
        std::atomic<bool> m_cancel{false}, m_running{false}, m_done{false};
        float m_part = 0.0f;
        std::string m_text, m_error;
        std::chrono::steady_clock::time_point m_begun;
    };

    // The line about a new version, when there is one.
    void drawUpdate(ps2x::update::Updater &updater, bool building, float scale)
    {
        using ps2x::update::State;
        const State state = updater.state();
        const ps2x::update::Release release = updater.release();
        if (!ps2x::update::online())
        {
            const std::string version = ps2x::update::currentVersion();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("Version %s", version.empty() ? "from source" : version.c_str());
            ImGui::SameLine(0, 14.0f * scale);
            if (ImGui::Button("Look for a new version"))
                ps2x::update::openPage(ps2x::update::kLatestPage);
            ImGui::SetItemTooltip("Opens Kuzo's download page in your browser. Saves and settings stay when you unpack a new version.");
        }
        else if (state == State::Current)
            ImGui::TextDisabled("Version %s, the newest", ps2x::update::currentVersion().c_str());
        else if (state == State::Downloading || state == State::Installing)
        {
            ImGui::AlignTextToFramePadding();
            ImGui::Text(state == State::Downloading ? "Getting version %s" : "Installing version %s", release.version.c_str());
            ImGui::SameLine();
            const float cancel = 90.0f * scale;
            ImGui::PushStyleColor(ImGuiCol_PlotHistogram, kGold);
            ImGui::ProgressBar(state == State::Downloading ? updater.progress() : 1.0f,
                               ImVec2(ImGui::GetContentRegionAvail().x - cancel - 10.0f * scale, ImGui::GetFrameHeight()), "");
            ImGui::PopStyleColor();
            ImGui::SameLine(0, 10.0f * scale);
            ImGui::BeginDisabled(state == State::Installing);
            if (ImGui::Button("Cancel##update", ImVec2(cancel, 0)))
                updater.cancel();
            ImGui::EndDisabled();
        }
        else if (state == State::Available || state == State::Failed)
        {
            if (state == State::Failed)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, kRed);
                ImGui::TextWrapped("%s", updater.error().c_str());
                ImGui::PopStyleColor();
            }
            else
            {
                ImGui::AlignTextToFramePadding();
                ImGui::TextColored(kGold, "Version %s is out", release.version.c_str());
                ImGui::SameLine(0, 14.0f * scale);
            }
            ImGui::BeginDisabled(building);
            if (goldButton(state == State::Failed ? "Try again" : "Update", ImVec2(110.0f * scale, 0)))
                updater.install();
            ImGui::EndDisabled();
            ImGui::SetItemTooltip("Downloads %.0f MB and starts Kuzo again. Saves and settings stay.", static_cast<double>(release.size) / 1e6);
            ImGui::SameLine(0, 10.0f * scale);
            if (ImGui::Button("What's new"))
                ps2x::update::openPage(release.page);
        }
    }
}

bool ps2x::launch::showWindow(Game &game, bool playNow)
{
    SetTraceLogLevel(LOG_WARNING);
    SetConfigFlags(FLAG_VSYNC_HINT | FLAG_WINDOW_HIDDEN);
    InitWindow(kWidth, kHeight, "Kuzo");
    SetExitKey(KEY_NULL);
    SetTargetFPS(60);
    const Vector2 dpi = GetWindowScaleDPI();
    const int monitor = GetCurrentMonitor();
    // The monitor's scale, unless the window would not fit on it.
    float scale = std::clamp(dpi.x, 1.0f, 3.0f);
    scale = std::min({scale, GetMonitorWidth(monitor) * 0.95f / kWidth, GetMonitorHeight(monitor) * 0.88f / kHeight});
    const int width = static_cast<int>(kWidth * scale), height = static_cast<int>(kHeight * scale);
    SetWindowSize(width, height);
    SetWindowPosition((GetMonitorWidth(monitor) - width) / 2, (GetMonitorHeight(monitor) - height) / 2);
    ClearWindowState(FLAG_WINDOW_HIDDEN);

    Image icon = LoadImageFromMemory(".png", kIcon, sizeof(kIcon));
    SetWindowIcon(icon);
    UnloadImage(icon);
    Image picture = LoadImageFromMemory(".png", kArt, sizeof(kArt));
    Texture2D art = LoadTextureFromImage(picture);
    UnloadImage(picture);
    GenTextureMipmaps(&art);
    SetTextureFilter(art, TEXTURE_FILTER_TRILINEAR);

    rlImGuiBeginInitImGui();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad | ImGuiConfigFlags_NavEnableKeyboard;
    ImFont *text = nullptr, *title = nullptr;
    if (const std::string font = ps2x::host::systemFont(false).string(); !font.empty())
        text = io.Fonts->AddFontFromFileTTF(font.c_str(), 18.0f * scale);
    if (!text)
    {
        ImFontConfig config;
        config.SizePixels = 18.0f * scale;
        text = io.Fonts->AddFontDefaultVector(&config);
    }
    if (const std::string font = ps2x::host::systemFont(true).string(); !font.empty())
        title = io.Fonts->AddFontFromFileTTF(font.c_str(), 54.0f * scale);
    if (!title)
        title = text;
    rlImGuiEndInitImGui();
    applyStyle(scale);

    static const char *test = std::getenv("PS2X_TEST_LAUNCHER"); // "home" or "settings": writes a picture and closes
    bool settings = test && std::string(test) == "settings";
    bool play = false, quit = false, focusPlay = true, showDisplay = false;
    int frames = 0;
    ps2x::dualsense::start(); // so the Controls tab can tell whether it is there
    ps2x::update::Updater updater;
    if (!playNow && (ps2x::settings::get().checkUpdates || !ps2x::update::online()))
        updater.check();
    Build build;
    bool built = false;
    auto look = [&]
    { built = !ps2x::build::needed() || (game.ok && ps2x::build::ready(game.elf)); };
    look();
    if (playNow && game.ok && !built)
        build.start(game.elf);
    auto pick = [&](const std::filesystem::path &path)
    {
        if (path.empty() || build.running())
            return;
        Game picked = check(path);
        if (picked.ok)
            rememberGame(path);
        game = picked;
        focusPlay = true;
        look();
    };

    // Windows' own dialog keeps this window alive; elsewhere it is another
    // program, waited for on a thread.
    std::future<std::pair<bool, std::filesystem::path>> picking;
    auto startPicking = [&]
    {
#if defined(_WIN32)
        constexpr auto when = std::launch::deferred;
#else
        constexpr auto when = std::launch::async;
#endif
        picking = std::async(when, []
                             {
            std::filesystem::path path;
            const bool can = ps2x::host::pickDiscImage(path);
            return std::pair(can, path); });
    };

    while (!play && !quit && !WindowShouldClose())
    {
        if (picking.valid() && picking.wait_for(std::chrono::seconds(0)) != std::future_status::timeout)
        {
            const auto [can, path] = picking.get();
            if (can)
                pick(path);
            else
                game.message = "This system has no file chooser that Kuzo knows (zenity or kdialog). Drop the .iso on this window.";
        }
        if (IsFileDropped())
        {
            const FilePathList files = LoadDroppedFiles();
            const std::string first = files.count > 0 ? files.paths[0] : "";
            UnloadDroppedFiles(files);
            const std::filesystem::path dropped(std::u8string(first.begin(), first.end()));
            if (PS2OptionsMenu::installFile(dropped))
            {
                settings = true;
                showDisplay = true;
            }
            else
                pick(dropped);
        }

        if (updater.state() == ps2x::update::State::Ready)
            break;
        // An update replaces the files a build uses, so there is only one at a time.
        const bool updating = updater.state() == ps2x::update::State::Downloading || updater.state() == ps2x::update::State::Installing;

        if (build.takeDone())
        {
            built = true;
            play = true; // Play was what started it
            break;
        }

        BeginDrawing();
        ClearBackground(Color{24, 18, 20, 255});
        DrawTexturePro(art, {0, 0, static_cast<float>(art.width), static_cast<float>(art.height)},
                       {0, 0, kArtWidth * scale, static_cast<float>(height)}, {0, 0}, 0.0f, WHITE);
        rlImGuiBegin();
        ImGui::PushFont(text);
        ImGui::SetNextWindowPos(ImVec2(kArtWidth * scale, 0));
        ImGui::SetNextWindowSize(ImVec2(width - kArtWidth * scale, static_cast<float>(height)));
        ImGui::Begin("launcher", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
        const ImVec2 wide(ImGui::GetContentRegionAvail().x, 0.0f);
        const float bottom = height - 24.0f * scale;
        if (settings)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, kGold);
            ImGui::TextUnformatted("Settings");
            ImGui::PopStyleColor();
            ImGui::SameLine();
            ImGui::TextDisabled("- also in the game with F2, or Select + R3");
            const float back = 40.0f * scale;
            ImGui::BeginChild("tabs", ImVec2(0, bottom - ImGui::GetCursorPosY() - back - 10.0f * scale));
            ImGui::PushTextWrapPos(0.0f);
            ImGui::PushItemWidth(250.0f * scale);
            PS2OptionsMenu::drawTabs(ImGui::GetContentRegionAvail().x, std::exchange(showDisplay, false));
            ImGui::PopItemWidth();
            ImGui::PopTextWrapPos();
            ImGui::EndChild();
            if (ImGui::Button("Back", ImVec2(120.0f * scale, back)))
            {
                PS2OptionsMenu::cancelCapture();
                settings = false;
                focusPlay = true;
            }
        }
        else
        {
            ImGui::PushFont(title);
            ImGui::TextUnformatted("KUZO");
            ImGui::PopFont();
            ImGui::TextDisabled("The Mark of Kri, recompiled for your PC");
            const float below = ImGui::GetCursorPosY() + 58.0f * scale;
            drawUpdate(updater, build.running(), scale);
            ImGui::SetCursorPosY(std::max(ImGui::GetCursorPosY(), below));

            ImGui::TextUnformatted("Your copy of the game");
            ImGui::PushStyleColor(ImGuiCol_Text, game.ok ? kGreen : kRed);
            ImGui::TextWrapped("%s", game.message.c_str());
            ImGui::PopStyleColor();
            if (game.ok)
            {
                const std::string where = (game.image.empty() ? game.elf.parent_path() : game.image).filename().string();
                ImGui::TextDisabled("%s", where.c_str());
            }
            else
            {
                ImGui::TextDisabled("Kuzo has no game files in it. It plays the disc you own.");
            }
            ImGui::Dummy(ImVec2(0, 4.0f * scale));
            ImGui::BeginDisabled(build.running() || updating || picking.valid());
            const ImVec2 half((wide.x - 10.0f * scale) * 0.5f, 42.0f * scale);
            if (game.ok ? ImGui::Button("Use another disc image...", half) : goldButton("Pick your disc image...", half))
                startPicking();
            ImGui::SameLine(0, 10.0f * scale);
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("or drop the .iso here");
            ImGui::EndDisabled();
            ImGui::Dummy(ImVec2(0, 8.0f * scale));
            if (build.running())
                build.draw(scale);
            else if (const std::string problem = build.error(); !problem.empty())
            {
                ImGui::PushStyleColor(ImGuiCol_Text, kRed);
                ImGui::TextWrapped("%s", problem.c_str());
                ImGui::PopStyleColor();
            }
            else if (game.ok && !built)
                ImGui::TextWrapped("The first time you play, Kuzo builds the game from your disc on this PC. It takes a few minutes.");

            ImGui::SetCursorPosY(bottom - (64.0f + 10.0f + 42.0f) * scale);
            ImGui::BeginDisabled(!game.ok || updating);
            if (focusPlay && game.ok)
            {
                ImGui::SetKeyboardFocusHere();
                focusPlay = false;
            }
            if (build.running())
            {
                if (ImGui::Button("Cancel", ImVec2(wide.x, 64.0f * scale)))
                    build.stop();
            }
            else if (goldButton(built ? "PLAY" : "BUILD AND PLAY", ImVec2(wide.x, 64.0f * scale)))
            {
                if (built)
                    play = true;
                else
                    build.start(game.elf);
            }
            ImGui::EndDisabled();
            const ImVec2 third((wide.x - 20.0f * scale) / 3.0f, 42.0f * scale);
            settings = ImGui::Button("Settings", third);
            ImGui::SameLine(0, 10.0f * scale);
            if (ImGui::Button("Open my files", third))
                ps2x::host::openFolder(std::filesystem::current_path());
            ImGui::SetItemTooltip("Saves, settings, screenshots and logs");
            ImGui::SameLine(0, 10.0f * scale);
            quit = ImGui::Button("Quit", third);
        }
        ImGui::End();
        ImGui::PopFont();
        rlImGuiEnd();
        EndDrawing();
        if (test && ++frames == 20)
        {
            TakeScreenshot("launcher_test.png");
            quit = true;
        }
    }

    build.stop();
    const bool updated = updater.state() == ps2x::update::State::Ready;
    UnloadTexture(art);
    rlImGuiShutdown();
    CloseWindow();
    SetTraceLogLevel(LOG_INFO);
    if (updated && ps2x::update::restart(std::filesystem::current_path()))
        return false;
    return play && game.ok;
}
