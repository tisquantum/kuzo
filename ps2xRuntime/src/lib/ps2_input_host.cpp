#include "runtime/ps2_input.h"

#include "runtime/gs/gs_gpu.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <Xinput.h>
#include <commdlg.h>
#include <shellapi.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <mutex>

namespace ps2x::host
{
    namespace
    {
        HWND window() { return static_cast<HWND>(GsGpuHostWindow()); }
        bool g_mouseHeld = false; // pad reads only (game thread)

        struct XInput
        {
            using SetState = DWORD(WINAPI *)(DWORD, XINPUT_VIBRATION *);
            using GetState = DWORD(WINAPI *)(DWORD, XINPUT_STATE *);
            SetState set = nullptr;
            GetState get = nullptr;
            XInput()
            {
                for (const wchar_t *name : {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"})
                {
                    if (HMODULE dll = LoadLibraryW(name))
                    {
                        set = reinterpret_cast<SetState>(GetProcAddress(dll, "XInputSetState"));
                        get = reinterpret_cast<GetState>(GetProcAddress(dll, "XInputGetState"));
                        if (set && get)
                            return;
                    }
                }
                set = nullptr;
            }
        };
    }

    bool windowFocused()
    {
        const HWND own = window();
        return own && GetForegroundWindow() == own;
    }

    void takeMouse(float &x, float &y)
    {
        x = y = 0.0f;
        const HWND own = window();
        RECT rect{};
        if (!own || !GetClientRect(own, &rect))
            return;
        POINT middle{(rect.right - rect.left) / 2, (rect.bottom - rect.top) / 2};
        ClientToScreen(own, &middle);
        POINT now{};
        if (!GetCursorPos(&now))
            return;
        if (g_mouseHeld)
        {
            x = static_cast<float>(now.x - middle.x);
            y = static_cast<float>(now.y - middle.y);
        }
        g_mouseHeld = true;
        if (now.x != middle.x || now.y != middle.y)
            SetCursorPos(middle.x, middle.y);
    }

    void releaseMouse() { g_mouseHeld = false; }

    bool mouseButtonDown(int button)
    {
        static constexpr int kKeys[] = {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2};
        return button >= 0 && button < 5 && (GetAsyncKeyState(kKeys[button]) & 0x8000) != 0;
    }

    void vibrate(float heavy, float light)
    {
        static std::mutex mutex;
        static XInput xinput;
        std::lock_guard<std::mutex> lock(mutex);
        if (!xinput.set)
            return;
        XINPUT_VIBRATION vibration{static_cast<WORD>(heavy * 65535.0f), static_cast<WORD>(light * 65535.0f)};
        for (DWORD pad = 0; pad < XUSER_MAX_COUNT; ++pad)
        {
            if (xinput.set(pad, &vibration) == ERROR_SUCCESS)
                return;
        }
    }

    std::filesystem::path environmentPath(const char *name)
    {
        const std::wstring wide(name, name + std::char_traits<char>::length(name));
        wchar_t value[2048];
        const DWORD length = GetEnvironmentVariableW(wide.c_str(), value, static_cast<DWORD>(std::size(value)));
        return length > 0 && length < std::size(value) ? std::filesystem::path(value) : std::filesystem::path();
    }

    std::filesystem::path programFolder()
    {
        wchar_t path[2048];
        const DWORD length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
        return std::filesystem::path(std::wstring(path, length)).parent_path();
    }

    std::vector<std::filesystem::path> arguments(int, char *[])
    {
        std::vector<std::filesystem::path> out;
        int count = 0;
        if (LPWSTR *wide = CommandLineToArgvW(GetCommandLineW(), &count))
        {
            out.assign(wide, wide + count);
            LocalFree(wide);
        }
        return out;
    }

    void logTo(const char *folder)
    {
        const DWORD kind = GetFileType(GetStdHandle(STD_ERROR_HANDLE));
        const char *launched = std::getenv("RECOMPLAUNCHER");
        if (kind != FILE_TYPE_UNKNOWN && !(launched && launched[0] == '1'))
            return;
        char stamp[64];
        const std::time_t now = std::time(nullptr);
        std::strftime(stamp, sizeof(stamp), "/kuzo_%Y-%m-%d_%H-%M-%S.log", std::localtime(&now));
        const std::string path = std::string(folder) + stamp;
        if (std::freopen(path.c_str(), "a", stderr))
            std::setvbuf(stderr, nullptr, _IONBF, 0);
        (void)std::freopen(path.c_str(), "a", stdout);
    }

    bool pickDiscImage(std::filesystem::path &picked)
    {
        wchar_t path[2048] = L"";
        OPENFILENAMEW dialog{};
        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner = GetActiveWindow();
        dialog.lpstrFilter = L"PlayStation 2 disc image (*.iso)\0*.iso\0All files\0*.*\0";
        dialog.lpstrFile = path;
        dialog.nMaxFile = static_cast<DWORD>(std::size(path));
        dialog.lpstrTitle = L"Your copy of The Mark of Kri (USA)";
        dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
        picked = GetOpenFileNameW(&dialog) ? std::filesystem::path(path) : std::filesystem::path();
        return true;
    }

    std::filesystem::path systemFont(bool bold)
    {
        const std::filesystem::path font = environmentPath("WINDIR") / "Fonts" / (bold ? "seguibl.ttf" : "segoeui.ttf");
        std::error_code error;
        return std::filesystem::exists(font, error) ? font : std::filesystem::path();
    }

    void openFolder(const std::filesystem::path &folder)
    {
        ShellExecuteW(nullptr, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    void showMessage(const std::string &text)
    {
        const std::filesystem::path wide(std::u8string(text.begin(), text.end()));
        MessageBoxW(nullptr, wide.c_str(), L"Kuzo", MB_OK | MB_ICONINFORMATION);
    }
}
#elif !defined(PS2X_X11) // that one is in ps2_input_linux.cpp
#include <cstdio>
#include <cstdlib>
namespace ps2x::host
{
    bool windowFocused() { return true; }
    void takeMouse(float &x, float &y) { x = y = 0.0f; }
    void releaseMouse() {}
    bool mouseButtonDown(int) { return false; }
    void vibrate(float, float) {}
    std::filesystem::path environmentPath(const char *name)
    {
        const char *value = std::getenv(name);
        return value ? value : "";
    }
    std::filesystem::path programFolder()
    {
        std::error_code error;
        const std::filesystem::path program = std::filesystem::read_symlink("/proc/self/exe", error);
        return error ? std::filesystem::current_path(error) : program.parent_path();
    }
    std::vector<std::filesystem::path> arguments(int argc, char *argv[]) { return {argv, argv + argc}; }
    void logTo(const char *) {}
    bool pickDiscImage(std::filesystem::path &) { return false; }
    std::filesystem::path systemFont(bool) { return {}; }
    void openFolder(const std::filesystem::path &) {}
    void showMessage(const std::string &text) { std::fprintf(stderr, "%s\n", text.c_str()); }
}
#endif
