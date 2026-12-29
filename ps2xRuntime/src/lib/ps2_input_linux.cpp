// ps2x::host on a Linux desktop. The Windows side is ps2_input_host.cpp.
#if defined(PS2X_X11)

#include "runtime/ps2_input.h"

#include "runtime/gs/gs_gpu.h"

#include <X11/Xlib.h>

#include <fcntl.h>
#include <linux/input.h>
#include <spawn.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <initializer_list>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern char **environ;

namespace ps2x::host
{
    namespace
    {
        // A connection of its own: GLFW's belongs to the main thread.
        std::mutex g_displayMutex;
        Display *display()
        {
            static Display *const connection = XOpenDisplay(nullptr);
            return connection;
        }
        Window window() { return static_cast<Window>(reinterpret_cast<uintptr_t>(GsGpuHostWindow())); }
        bool g_mouseHeld = false; // with g_displayMutex

        // Runs a program found in PATH. Its output goes to `output`, or nowhere.
        // Returns its exit code, or -1 when it can't be started.
        int run(std::initializer_list<const char *> words, std::string *output, bool wait = true)
        {
            std::vector<char *> argv;
            for (const char *word : words)
                argv.push_back(const_cast<char *>(word));
            argv.push_back(nullptr);
            int ends[2] = {-1, -1};
            if (output && pipe2(ends, O_CLOEXEC) != 0)
                return -1;
            posix_spawn_file_actions_t actions;
            posix_spawn_file_actions_init(&actions);
            posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
            if (output)
                posix_spawn_file_actions_adddup2(&actions, ends[1], 1);
            else
                posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0);
            posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0);
            pid_t pid = 0;
            const int failed = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
            posix_spawn_file_actions_destroy(&actions);
            if (output)
            {
                close(ends[1]);
                char part[4096];
                for (ssize_t size = 0; !failed && ((size = read(ends[0], part, sizeof(part))) > 0 || (size < 0 && errno == EINTR));)
                    output->append(part, static_cast<size_t>(std::max<ssize_t>(size, 0)));
                close(ends[0]);
                while (!output->empty() && output->back() == '\n')
                    output->pop_back();
            }
            if (failed)
                return -1;
            if (!wait)
            {
                std::thread([pid]
                            { waitpid(pid, nullptr, 0); })
                    .detach();
                return 0;
            }
            int status = 0;
            while (waitpid(pid, &status, 0) < 0)
            {
                if (errno != EINTR)
                    return -1;
            }
            // 127: posix_spawn's child couldn't start the program.
            return WIFEXITED(status) && WEXITSTATUS(status) != 127 ? WEXITSTATUS(status) : -1;
        }

        bool kde()
        {
            const char *desktop = std::getenv("XDG_CURRENT_DESKTOP");
            return desktop && std::strstr(desktop, "KDE");
        }

        // The motors of the first controller that has some, in the order GLFW
        // looks for controllers. On a thread of its own, because opening a
        // device can take a while.
        class Rumble
        {
        public:
            Rumble()
            {
                std::thread([this]
                            { work(); })
                    .detach();
            }
            void set(float heavy, float light)
            {
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_heavy = heavy;
                    m_light = light;
                    m_changed = true;
                }
                m_wake.notify_one();
            }

        private:
            static bool has(const unsigned long *bits, int bit)
            {
                constexpr int width = 8 * sizeof(unsigned long);
                return (bits[bit / width] >> (bit % width)) & 1ul;
            }

            void open()
            {
                std::error_code error;
                std::vector<std::string> paths;
                for (const auto &entry : std::filesystem::directory_iterator("/dev/input", error))
                {
                    if (entry.path().filename().string().rfind("event", 0) == 0)
                        paths.push_back(entry.path().string());
                }
                std::sort(paths.begin(), paths.end());
                for (const std::string &path : paths)
                {
                    const int device = ::open(path.c_str(), O_RDWR | O_CLOEXEC | O_NONBLOCK);
                    if (device < 0)
                        continue;
                    unsigned long forces[FF_MAX / (8 * sizeof(unsigned long)) + 1] = {};
                    unsigned long keys[KEY_MAX / (8 * sizeof(unsigned long)) + 1] = {};
                    if (ioctl(device, EVIOCGBIT(EV_FF, sizeof(forces)), forces) >= 0 && has(forces, FF_RUMBLE) &&
                        ioctl(device, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) >= 0 && has(keys, BTN_GAMEPAD))
                    {
                        m_device = device;
                        m_effect = -1;
                        return;
                    }
                    close(device);
                }
            }

            bool play(float heavy, float light)
            {
                ff_effect effect{};
                effect.type = FF_RUMBLE;
                effect.id = m_effect;
                effect.u.rumble.strong_magnitude = static_cast<uint16_t>(std::clamp(heavy, 0.0f, 1.0f) * 65535.0f);
                effect.u.rumble.weak_magnitude = static_cast<uint16_t>(std::clamp(light, 0.0f, 1.0f) * 65535.0f);
                if (ioctl(m_device, EVIOCSFF, &effect) < 0)
                    return false;
                m_effect = effect.id;
                input_event event{};
                event.type = EV_FF;
                event.code = static_cast<uint16_t>(m_effect);
                event.value = heavy > 0.0f || light > 0.0f ? 1 : 0;
                return write(m_device, &event, sizeof(event)) == static_cast<ssize_t>(sizeof(event));
            }

            void work()
            {
                std::chrono::steady_clock::time_point looked{};
                for (;;)
                {
                    float heavy = 0.0f, light = 0.0f;
                    {
                        std::unique_lock<std::mutex> lock(m_mutex);
                        m_wake.wait(lock, [this]
                                    { return m_changed; });
                        m_changed = false;
                        heavy = m_heavy;
                        light = m_light;
                    }
                    if (m_device >= 0 && play(heavy, light))
                        continue;
                    if (m_device >= 0) // unplugged
                    {
                        close(m_device);
                        m_device = -1;
                    }
                    const auto now = std::chrono::steady_clock::now();
                    if (now - looked < std::chrono::seconds(3))
                        continue;
                    looked = now;
                    open();
                    if (m_device >= 0)
                        play(heavy, light);
                }
            }

            std::mutex m_mutex;
            std::condition_variable m_wake;
            float m_heavy = 0.0f, m_light = 0.0f;
            bool m_changed = false;
            int m_device = -1;
            short m_effect = -1;
        };
    }

    bool windowFocused()
    {
        std::lock_guard<std::mutex> lock(g_displayMutex);
        Display *const x = display();
        const Window own = window();
        if (!x || !own)
            return false;
        Window focus = None;
        int revert = 0;
        XGetInputFocus(x, &focus, &revert);
        return focus == own;
    }

    void takeMouse(float &x, float &y)
    {
        x = y = 0.0f;
        std::lock_guard<std::mutex> lock(g_displayMutex);
        Display *const connection = display();
        const Window own = window();
        XWindowAttributes size{};
        if (!connection || !own || !XGetWindowAttributes(connection, own, &size))
            return;
        Window root = None, child = None;
        int rootX = 0, rootY = 0, nowX = 0, nowY = 0;
        unsigned mask = 0;
        if (!XQueryPointer(connection, own, &root, &child, &rootX, &rootY, &nowX, &nowY, &mask))
            return;
        const int middleX = size.width / 2, middleY = size.height / 2;
        if (g_mouseHeld)
        {
            x = static_cast<float>(nowX - middleX);
            y = static_cast<float>(nowY - middleY);
        }
        g_mouseHeld = true;
        if (nowX != middleX || nowY != middleY)
        {
            XWarpPointer(connection, None, own, 0, 0, 0, 0, middleX, middleY);
            XFlush(connection);
        }
    }

    void releaseMouse()
    {
        std::lock_guard<std::mutex> lock(g_displayMutex);
        g_mouseHeld = false;
    }

    bool mouseButtonDown(int button)
    {
        // X reports only these three; its fourth and fifth are the wheel.
        static constexpr unsigned kMasks[] = {Button1Mask, Button3Mask, Button2Mask};
        if (button < 0 || button >= 3)
            return false;
        std::lock_guard<std::mutex> lock(g_displayMutex);
        Display *const connection = display();
        if (!connection)
            return false;
        Window root = None, child = None;
        int rootX = 0, rootY = 0, x = 0, y = 0;
        unsigned mask = 0;
        XQueryPointer(connection, DefaultRootWindow(connection), &root, &child, &rootX, &rootY, &x, &y, &mask);
        return (mask & kMasks[button]) != 0;
    }

    void vibrate(float heavy, float light)
    {
        static Rumble *const rumble = new Rumble; // its thread never ends
        rumble->set(heavy, light);
    }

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

    void logTo(const char *folder)
    {
        // A file or a pipe was asked for; a terminal or nothing wasn't.
        struct stat out{};
        const char *launched = std::getenv("RECOMPLAUNCHER");
        if (fstat(STDERR_FILENO, &out) == 0 && (S_ISREG(out.st_mode) || S_ISFIFO(out.st_mode)) && !(launched && launched[0] == '1'))
            return;
        char stamp[64];
        const std::time_t now = std::time(nullptr);
        std::strftime(stamp, sizeof(stamp), "/kuzo_%Y-%m-%d_%H-%M-%S.log", std::localtime(&now));
        const std::string path = std::string(folder) + stamp;
        if (isatty(STDERR_FILENO))
        {
            std::error_code error;
            std::fprintf(stderr, "Kuzo's log: %s\n", std::filesystem::absolute(path, error).c_str());
        }
        if (std::freopen(path.c_str(), "a", stderr))
            std::setvbuf(stderr, nullptr, _IONBF, 0);
        (void)!std::freopen(path.c_str(), "a", stdout);
    }

    bool pickDiscImage(std::filesystem::path &picked)
    {
        picked.clear();
        const char *home = std::getenv("HOME");
        const std::string title = "Your copy of The Mark of Kri (USA)";
        for (const bool withKde : {kde(), !kde()})
        {
            std::string path;
            const int code = withKde ? run({"kdialog", "--title", title.c_str(), "--getopenfilename", home ? home : "/",
                                            "PlayStation 2 disc image (*.iso *.ISO)"},
                                           &path)
                                     : run({"zenity", "--file-selection", ("--title=" + title).c_str(),
                                            "--file-filter=PlayStation 2 disc image | *.iso *.ISO", "--file-filter=All files | *"},
                                           &path);
            if (code < 0)
                continue;
            if (code == 0)
                picked = path;
            return true;
        }
        return false;
    }

    void openFolder(const std::filesystem::path &folder) { run({"xdg-open", folder.c_str()}, nullptr, false); }

    void showMessage(const std::string &text)
    {
        std::fprintf(stderr, "%s\n", text.c_str());
        if (isatty(STDERR_FILENO) || !(std::getenv("DISPLAY") || std::getenv("WAYLAND_DISPLAY")))
            return;
        for (const bool withKde : {kde(), !kde()})
        {
            if ((withKde ? run({"kdialog", "--title", "Kuzo", "--msgbox", text.c_str()}, nullptr)
                         : run({"zenity", "--info", "--no-markup", "--title=Kuzo", ("--text=" + text).c_str()}, nullptr)) >= 0)
                return;
        }
    }

    std::filesystem::path systemFont(bool bold)
    {
        std::string path;
        if (run({"fc-match", "--format=%{file}", bold ? "sans:bold:fontformat=TrueType" : "sans:fontformat=TrueType"}, &path) != 0)
            return {};
        const std::string extension = std::filesystem::path(path).extension().string();
        return extension == ".ttf" || extension == ".otf" ? std::filesystem::path(path) : std::filesystem::path();
    }
}

#endif
