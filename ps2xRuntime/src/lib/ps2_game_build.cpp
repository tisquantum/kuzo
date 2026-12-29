#include "runtime/ps2_game_build.h"

#include "ps2_call_list.h"
#include "ps2_runtime.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "runtime/ps2_game_library.h"
#include "runtime/ps2_input.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <map>
#include <set>
#include <string_view>
#include <thread>
#include <utility>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#elif defined(PS2X_X11)
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

void ps2xVu0MacroFlags(R5900Context *ctx, __m128 result, uint32_t dest); // ps2_runtime.cpp

namespace fs = std::filesystem;

namespace ps2x::build
{
    namespace
    {
        constexpr std::string_view kCall = "(rdram, ctx, runtime)";
        constexpr std::string_view kFunction = "void ";

        bool nameChar(char c)
        {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
        }

        // The generated functions called on this line; calls into the runtime have a namespace in front.
        void collectCalls(std::string_view line, std::set<std::string, std::less<>> &names)
        {
            for (size_t at = line.find(kCall); at != std::string_view::npos; at = line.find(kCall, at + 1u))
            {
                size_t start = at;
                while (start > 0u && nameChar(line[start - 1u]))
                    --start;
                const std::string_view name = line.substr(start, at - start);
                if (name.find("_0x") == std::string_view::npos || (start > 0u && line[start - 1u] == ':'))
                    continue;
                if (names.find(name) == names.end())
                    names.emplace(name);
            }
        }
    }

    bool split(const fs::path &code, const fs::path &table, const fs::path &out, size_t unitSize, std::vector<Unit> &units, std::string &error)
    {
        std::vector<char> buffer(1u << 20);
        std::ifstream in;
        in.rdbuf()->pubsetbuf(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        in.open(code, std::ios::binary);
        std::string body, line;
        std::set<std::string, std::less<>> names;
        units.clear();
        auto flush = [&]
        {
            if (body.empty())
                return true;
            char file[32];
            std::snprintf(file, sizeof(file), "g%04u.cpp", static_cast<unsigned>(units.size()));
            std::ofstream unit(out / file, std::ios::binary);
            unit << "#include \"kuzo_game.h\"\n";
            for (const std::string &name : names)
                unit << "KUZO_GAME_FUNCTION(" << name << ")\n";
            unit << body;
            unit.close();
            units.push_back({out / file, body.size()});
            body.clear();
            names.clear();
            return static_cast<bool>(unit);
        };

        bool inFunction = false, skipping = false;
        while (std::getline(in, line))
        {
            const size_t first = line.find_first_not_of(" \t\r");
            if (first == std::string::npos)
                continue;
            const size_t last = line.find_last_not_of(" \t\r");
            const std::string_view text = std::string_view(line).substr(first, last - first + 1u);
            if (skipping)
            {
                skipping = text != "#endif";
                continue;
            }
            if (text.rfind("//", 0) == 0)
                continue;
            if (text == "#ifdef PS2_FUNCTION_LOG_TRACKER" || text == "#ifdef _DEBUG")
            {
                skipping = true;
                continue;
            }
            if (first == 0u && text.rfind(kFunction, 0) == 0)
            {
                if (body.size() >= unitSize && !flush())
                    break;
                const size_t end = text.find('(');
                if (end != std::string_view::npos)
                    names.emplace(text.substr(kFunction.size(), end - kFunction.size()));
                inFunction = true;
            }
            if (!inFunction) // the file's own #include lines
                continue;
            collectCalls(text, names);
            body.append(text);
            body.push_back('\n');
        }
        if (!flush() || units.empty())
        {
            error = units.empty() ? "The recompiler left no code." : "The game's code can't be written. Is the drive full?";
            return false;
        }

        // "g_ps2RecompiledFunctionTable[12] = name_0x100038; // 0x100038"
        std::ifstream slots(table, std::ios::binary);
        std::string entries;
        size_t count = 0;
        while (std::getline(slots, line))
        {
            const size_t start = line.find("g_ps2RecompiledFunctionTable[");
            const size_t equals = line.find("] = "), end = line.find("; // 0x");
            if (start == std::string::npos || equals == std::string::npos || end == std::string::npos || end < equals)
                continue;
            const std::string name = line.substr(equals + 4u, end - equals - 4u);
            names.insert(name);
            const size_t address = end + 5u;
            const size_t stop = line.find_first_not_of("0123456789abcdefABCDEFx", address);
            entries += "{" + line.substr(address, stop == std::string::npos ? stop : stop - address) + "u," + name + "},\n";
            ++count;
        }
        const fs::path path = out / "table.cpp";
        std::ofstream unit(path, std::ios::binary);
        unit << "#include \"kuzo_game.h\"\n";
        for (const std::string &name : names)
            unit << "KUZO_GAME_FUNCTION(" << name << ")\n";
        unit << "extern const Ps2GameEntry g_kuzoEntries[] = {\n"
             << entries << "};\nextern const uint32_t g_kuzoEntryCount = " << count << "u;\n";
        unit.close();
        units.push_back({path, entries.size()});
        if (count == 0u || !unit)
        {
            error = count == 0u ? "The recompiler left no function table." : "The game's code can't be written. Is the drive full?";
            return false;
        }
        return true;
    }

    bool needed()
    {
        // The stand-in table of the repository covers everything from address 0.
        return g_ps2RecompiledFunctionTableBase == 0u;
    }

#if defined(_WIN32) || defined(PS2X_X11)
    namespace
    {
        const fs::path kFolder = "build";
#if defined(_WIN32)
        constexpr const char *kLibraryName = "kuzo_game.dll";
        constexpr const char *kCompiler = "clang.exe", *kLinker = "lld-link.exe", *kRecompiler = "ps2_recomp.exe";
#else
        constexpr const char *kLibraryName = "kuzo_game.so";
        constexpr const char *kCompiler = "clang", *kLinker = "ld.lld", *kRecompiler = "ps2_recomp";
#endif
        using Text = fs::path::string_type;
        using Words = std::vector<Text>;
        // Only for words without other than plain characters.
        Words words(std::initializer_list<const char *> plain)
        {
            Words out;
            for (const char *word : plain)
                out.emplace_back(word, word + std::char_traits<char>::length(word));
            return out;
        }
        const fs::path kLibrary = kFolder / kLibraryName;
        const fs::path kVersion = kFolder / "version.txt";
        const fs::path kLog = kFolder / "build.log";
        const fs::path kWork = kFolder / "work";
        constexpr uint64_t kElfHash = 0x2976df04c02d82c3ull; // SCUS_971.40 as it is on the disc
        constexpr size_t kUnitSize = 512u * 1024u;
        constexpr uint64_t kJobMemory = 700ull << 20;
        constexpr uint64_t kSpace = 1500ull << 20;

        struct Hash
        {
            uint64_t value = 0xcbf29ce484222325ull;
            void add(const void *data, size_t size)
            {
                const uint8_t *bytes = static_cast<const uint8_t *>(data);
                for (size_t i = 0; i < size; ++i)
                    value = (value ^ bytes[i]) * 0x100000001b3ull;
            }
            bool add(const fs::path &path)
            {
                std::ifstream in(path, std::ios::binary);
                if (!in)
                    return false;
                std::vector<char> part(1u << 16);
                while (in.read(part.data(), static_cast<std::streamsize>(part.size())), in.gcount() > 0)
                    add(part.data(), static_cast<size_t>(in.gcount()));
                return true;
            }
        };

        fs::path kit() { return ps2x::host::programFolder() / "kit"; }

        // The folder with Clang and its linker: the kit's own, or an installed LLVM.
        fs::path compiler()
        {
            std::error_code error;
            std::vector<fs::path> folders{kit() / "bin"};
#if defined(_WIN32)
            folders.push_back(ps2x::host::environmentPath("ProgramFiles") / "LLVM" / "bin");
#else
            const std::string path = ps2x::host::environmentPath("PATH").string();
            for (size_t at = 0, end = 0; at < path.size(); at = end + 1u)
            {
                end = std::min(path.find(':', at), path.size());
                if (end > at)
                    folders.push_back(path.substr(at, end - at));
            }
#endif
            for (const fs::path &folder : folders)
            {
                if (fs::exists(folder / kCompiler, error) && fs::exists(folder / kLinker, error))
                    return folder;
            }
            return {};
        }

        // Changes with everything the library is made from, so an update that
        // leaves all of it alone doesn't build again.
        std::string version(const fs::path &elf)
        {
            Hash hash;
            std::error_code error;
            std::map<std::string, fs::path> files;
            const fs::path root = kit();
            for (const auto &entry : fs::recursive_directory_iterator(root, error))
            {
                const std::string name = entry.path().lexically_relative(root).generic_string();
                if (entry.is_regular_file(error) && name.rfind("bin/", 0) != 0 && name.rfind("lib/", 0) != 0)
                    files.emplace(name, entry.path());
            }
            if (files.empty())
                return {};
            for (const auto &[name, path] : files)
            {
                hash.add(name.data(), name.size() + 1u);
                if (!hash.add(path))
                    return {};
            }
            if (!hash.add(elf))
                return {};
            const uintmax_t clang = fs::file_size(compiler() / kCompiler, error); // stands for its version
            hash.add(&clang, sizeof(clang));
            char text[32];
            std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(hash.value));
            return text;
        }

        std::string readAll(const fs::path &path)
        {
            std::ifstream in(path, std::ios::binary);
            return {std::istreambuf_iterator<char>(in), {}};
        }

#if defined(_WIN32)
        struct Handle
        {
            HANDLE value = nullptr;
            Handle() = default;
            explicit Handle(HANDLE handle) : value(handle == INVALID_HANDLE_VALUE ? nullptr : handle) {}
            Handle(Handle &&other) noexcept : value(std::exchange(other.value, nullptr)) {}
            Handle &operator=(Handle &&other) noexcept
            {
                std::swap(value, other.value);
                return *this;
            }
            ~Handle()
            {
                if (value)
                    CloseHandle(value);
            }
        };

        // The programs the build starts: without a window, below normal
        // priority, writing to one log, and gone as soon as this object is.
        class Programs
        {
        public:
            Programs()
                : m_job(CreateJobObjectW(nullptr, nullptr))
            {
                JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
                limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
                SetInformationJobObject(m_job.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
                SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
                m_log = Handle(CreateFileW(kLog.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
                m_none = Handle(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr));
            }

            Handle start(const fs::path &program, const Words &arguments)
            {
                std::wstring line = L"\"" + program.native() + L"\"";
                for (const Text &word : arguments)
                    line += L" \"" + word + L"\"";
                STARTUPINFOW startup{};
                startup.cb = sizeof(startup);
                startup.dwFlags = STARTF_USESTDHANDLES;
                startup.hStdInput = m_none.value;
                startup.hStdOutput = startup.hStdError = m_log.value;
                PROCESS_INFORMATION process{};
                if (!CreateProcessW(program.c_str(), line.data(), nullptr, nullptr, TRUE,
                                    CREATE_NO_WINDOW | CREATE_SUSPENDED | BELOW_NORMAL_PRIORITY_CLASS, nullptr, fs::absolute(kWork).c_str(), &startup, &process))
                    return {};
                AssignProcessToJobObject(m_job.value, process.hProcess);
                ResumeThread(process.hThread);
                CloseHandle(process.hThread);
                return Handle(process.hProcess);
            }

            static bool succeeded(const Handle &process)
            {
                DWORD code = 1;
                return process.value && GetExitCodeProcess(process.value, &code) && code == 0;
            }

            // The first of these that has ended, or -1 after a fifth of a second.
            static int waitAny(const std::vector<Handle *> &processes)
            {
                std::vector<HANDLE> handles;
                for (const Handle *process : processes)
                    handles.push_back(process->value);
                const DWORD which = WaitForMultipleObjects(static_cast<DWORD>(handles.size()), handles.data(), FALSE, 200);
                return which < WAIT_OBJECT_0 + handles.size() ? static_cast<int>(which - WAIT_OBJECT_0) : -1;
            }

        private:
            Handle m_job, m_log, m_none;
        };

        uint64_t freeMemory()
        {
            MEMORYSTATUSEX memory{};
            memory.dwLength = sizeof(memory);
            GlobalMemoryStatusEx(&memory);
            return memory.ullAvailPhys;
        }

        constexpr size_t kMaxJobs = MAXIMUM_WAIT_OBJECTS;
#else
        // A running program (here in place of Windows' process handle), or an open file.
        struct Handle
        {
            int value = 0;
            bool program = false, ended = false;
            int status = -1;
            Handle() = default;
            Handle(int number, bool isProgram) : value(std::max(number, 0)), program(isProgram) {}
            Handle(Handle &&other) noexcept { *this = std::move(other); }
            Handle &operator=(Handle &&other) noexcept
            {
                std::swap(value, other.value);
                std::swap(program, other.program);
                std::swap(ended, other.ended);
                std::swap(status, other.status);
                return *this;
            }
            ~Handle()
            {
                if (value && !program)
                    ::close(value);
                else if (value && !ended)
                {
                    ::kill(value, SIGKILL);
                    while (::waitpid(value, nullptr, 0) < 0 && errno == EINTR)
                    {
                    }
                }
            }
            bool poll()
            {
                if (!ended)
                {
                    const pid_t got = ::waitpid(value, &status, WNOHANG);
                    ended = got == value || (got < 0 && errno != EINTR);
                    if (got < 0)
                        status = -1;
                }
                return ended;
            }
        };

        // The programs the build starts: below normal priority, writing to one
        // log, and gone as soon as their handle or the building thread is.
        class Programs
        {
        public:
            Programs()
                : m_log(::open(kLog.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644), false), m_none(::open("/dev/null", O_RDONLY | O_CLOEXEC), false)
            {
            }

            Handle start(const fs::path &program, const Words &arguments)
            {
                const std::string folder = fs::absolute(kWork).string();
                std::vector<char *> argv{const_cast<char *>(program.c_str())};
                for (const Text &word : arguments)
                    argv.push_back(const_cast<char *>(word.c_str()));
                argv.push_back(nullptr);
                const pid_t parent = ::getpid();
                const pid_t child = ::fork();
                if (child < 0)
                    return {};
                if (child == 0)
                {
                    // Only what is safe after a fork from a program with threads.
                    ::prctl(PR_SET_PDEATHSIG, SIGKILL);
                    if (::getppid() != parent || ::chdir(folder.c_str()) != 0)
                        ::_exit(127);
                    ::setpriority(PRIO_PROCESS, 0, 10);
                    ::dup2(m_none.value, 0);
                    ::dup2(m_log.value, 1);
                    ::dup2(m_log.value, 2);
                    ::execv(program.c_str(), argv.data());
                    ::_exit(127);
                }
                return Handle(child, true);
            }

            static bool succeeded(const Handle &process)
            {
                return process.value && process.ended && WIFEXITED(process.status) && WEXITSTATUS(process.status) == 0;
            }

            // The first of these that has ended, or -1 after a fifth of a second.
            static int waitAny(const std::vector<Handle *> &processes)
            {
                for (int i = 0; i < 20; ++i)
                {
                    for (size_t at = 0; at < processes.size(); ++at)
                    {
                        if (processes[at]->poll())
                            return static_cast<int>(at);
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                return -1;
            }

        private:
            Handle m_log, m_none;
        };

        uint64_t freeMemory()
        {
            std::ifstream in("/proc/meminfo");
            std::string name;
            uint64_t kilobytes = 0;
            while (in >> name >> kilobytes)
            {
                if (name == "MemAvailable:")
                    return kilobytes << 10;
                in.ignore(64, '\n');
            }
            return 0;
        }

        constexpr size_t kMaxJobs = 64;
#endif

        size_t jobCount()
        {
            const size_t threads = std::max(2u, std::thread::hardware_concurrency()) - 1u;
            return std::clamp<size_t>(static_cast<size_t>(freeMemory() / kJobMemory), 1u, std::min<size_t>(threads, kMaxJobs));
        }

        // The kit's settings, for the copy of the disc's program in the work folder.
        // Every path is relative, so none can hold a character the tools can't read.
        bool writeSettings()
        {
            std::ifstream in(kit() / "config.toml", std::ios::binary);
            std::ofstream out(kWork / "config.toml", std::ios::binary);
            std::string line;
            bool any = false;
            while (std::getline(in, line))
            {
                if (line.rfind("input =", 0) == 0)
                    line = "input = \"game.elf\"", any = true;
                else if (line.rfind("output =", 0) == 0)
                    line = "output = \"code\"";
                else if (line.rfind("ghidra_output =", 0) == 0)
                    line = "ghidra_output = \"functions.csv\"";
                else if (line.rfind("single_file_output =", 0) == 0)
                    line = "single_file_output = true";
                out << line << '\n';
            }
            return any && out;
        }
    }

    bool ready(const fs::path &elf)
    {
        std::error_code error;
        const std::string made = readAll(kVersion);
        return !made.empty() && fs::exists(kLibrary, error) && made == version(elf);
    }

    Result make(const fs::path &elf, const Report &report, std::string &error)
    {
        std::error_code ec;
        const std::string wanted = version(elf);
        const fs::path tools = compiler();
        if (wanted.empty() || tools.empty())
        {
            error = wanted.empty() ? "The \"kit\" folder next to Kuzo is missing. Unpack the whole download again."
                                   : "The compiler in Kuzo's \"kit\" folder is missing. Unpack the whole download again.";
            return Result::Failed;
        }
        Hash program;
        program.add(elf);
        if (program.value != kElfHash)
        {
            error = "The game's program on this disc was changed or is damaged. Kuzo needs an unmodified copy of the USA release.";
            return Result::Failed;
        }
        fs::create_directories(kFolder, ec);
        // One build at a time in this folder; gone with this function, however it ends.
#if defined(_WIN32)
        const Handle lock(CreateFileW((kFolder / "lock").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr));
        const bool locked = lock.value != nullptr, busy = !locked && GetLastError() == ERROR_SHARING_VIOLATION;
#else
        const Handle lock(::open((kFolder / "lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644), false);
        const bool locked = lock.value && ::flock(lock.value, LOCK_EX | LOCK_NB) == 0, busy = lock.value && !locked;
#endif
        if (!locked)
        {
            error = busy ? "Another Kuzo is preparing the game right now. Wait for it to finish."
                         : "Kuzo can't write to " + fs::absolute(kFolder, ec).string() + ".";
            return Result::Failed;
        }
        fs::remove(kVersion, ec);
        fs::remove_all(kWork, ec);
        fs::remove(kLog, ec);
        fs::create_directories(kWork / "code", ec);
        fs::create_directories(kWork / "obj", ec);
        struct Cleanup
        {
            ~Cleanup()
            {
                // A program that was just ended may hold its files for a moment.
                std::error_code e;
                for (int i = 0; i < 50 && (fs::remove_all(kWork, e), fs::exists(kWork, e)); ++i)
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        } cleanup;
        if (const fs::space_info space = fs::space(kFolder, ec); !ec && space.available < kSpace)
        {
            error = "Preparing the game needs 1.5 GB of free space on the drive with " + fs::absolute(kFolder, ec).string() + ".";
            return Result::Failed;
        }
        const std::string logHint = " Details are in " + fs::absolute(kLog, ec).string() + ".";

        Programs programs;
        // Waits for one program, reporting between `from` and `to` while it runs.
        auto runOne = [&](const fs::path &path, const Words &arguments, double from, double to, double seconds, const char *text)
        {
            Handle process = programs.start(path, arguments);
            const auto begun = std::chrono::steady_clock::now();
            while (process.value && Programs::waitAny({&process}) < 0)
            {
                const double gone = std::chrono::duration<double>(std::chrono::steady_clock::now() - begun).count() / seconds;
                if (!report(from + (to - from) * gone / (1.0 + gone), text))
                    return Result::Cancelled;
            }
            return Programs::succeeded(process) ? Result::Done : Result::Failed;
        };

        constexpr const char *kReading = "Translating the game's code from your disc";
        if (!report(0.0, kReading))
            return Result::Cancelled;
        fs::copy_file(elf, kWork / "game.elf", ec);
        if (!ec)
            fs::copy_file(kit() / "functions.csv", kWork / "functions.csv", ec);
        if (ec || !writeSettings())
        {
            error = "Kuzo can't write to " + fs::absolute(kWork, ec).string() + ".";
            return Result::Failed;
        }
        if (const Result result = runOne(kit() / kRecompiler, words({"config.toml"}), 0.0, 0.15, 25.0, kReading); result != Result::Done)
        {
            error = "The game's code couldn't be translated." + logHint;
            return result;
        }

        std::vector<Unit> units;
        if (!split(kWork / "code" / "ps2_recompiled_functions.cpp", kWork / "code" / "register_functions.cpp", kWork, kUnitSize, units, error))
            return Result::Failed;
        fs::remove_all(kWork / "code", ec);
        fs::copy_file(kit() / "game_library.cpp", kWork / "library.cpp", ec);
        units.push_back({kWork / "library.cpp", 1u});
        // The biggest first, so no long one is left over at the end.
        std::sort(units.begin(), units.end(), [](const Unit &a, const Unit &b)
                  { return a.size > b.size; });
        size_t total = 0, done = 0;
        for (const Unit &unit : units)
            total += unit.size;

        Words flags = words({"-c", "-O2", "-std=c++20", "-march=x86-64-v3", "-ffp-contract=off", "-fno-math-errno",
                             "-fno-strict-aliasing", "-funwind-tables", "-fms-extensions", "-fno-ident", "-w", "-nostdinc++", "-nostdlibinc",
                             "-D__MM_MALLOC_H", "-DPS2X_GAME_LIBRARY"});
#if defined(_WIN32)
        for (const Text &word : words({"--target=x86_64-pc-windows-msvc"}))
#else
        for (const Text &word : words({"--target=x86_64-unknown-linux-gnu", "-fPIC", "-fvisibility=hidden", "-fno-stack-protector", "-fcf-protection=none"}))
#endif
            flags.push_back(word);
        flags.push_back(words({"-I"})[0] + (kit() / "include").native());
        struct Job
        {
            Handle process;
            size_t unit;
        };
        std::vector<Job> running;
        std::vector<size_t> again; // failed once, perhaps for want of memory: tried again one at a time
        const size_t jobs = jobCount();
        auto compile = [&](size_t unit)
        {
            const std::string name = units[unit].path.stem().string();
            Words arguments = flags;
            for (const Text &word : words({(name + ".cpp").c_str(), "-o", ("obj/" + name + ".obj").c_str()}))
                arguments.push_back(word);
            running.push_back({programs.start(tools / kCompiler, arguments), unit});
            return static_cast<bool>(running.back().process.value);
        };
        auto compileAll = [&](std::vector<size_t> queue, size_t width, std::vector<size_t> &failed)
        {
            size_t next = 0;
            while (next < queue.size() || !running.empty())
            {
                while (next < queue.size() && running.size() < width)
                {
                    if (!compile(queue[next++]))
                    {
                        failed.push_back(running.back().unit);
                        running.pop_back();
                    }
                }
                if (running.empty())
                    continue;
                std::vector<Handle *> handles;
                for (Job &job : running)
                    handles.push_back(&job.process);
                if (const int which = Programs::waitAny(handles); which >= 0)
                {
                    const size_t index = static_cast<size_t>(which);
                    if (Programs::succeeded(running[index].process))
                        done += units[running[index].unit].size;
                    else
                        failed.push_back(running[index].unit);
                    running.erase(running.begin() + static_cast<std::ptrdiff_t>(index));
                }
                if (!report(0.18 + 0.79 * static_cast<double>(done) / static_cast<double>(total), "Building the game for your PC"))
                    return false;
            }
            return true;
        };
        std::vector<size_t> all(units.size());
        for (size_t i = 0; i < all.size(); ++i)
            all[i] = i;
        std::vector<size_t> broken;
        if (!compileAll(all, jobs, again) || !compileAll(again, 1u, broken))
            return Result::Cancelled;
        if (!broken.empty())
        {
            error = "Part of the game couldn't be built. Close other programs to free memory and try again." + logHint;
            return Result::Failed;
        }

        constexpr const char *kLinking = "Putting it together";
        {
            std::ofstream list(kWork / "link.rsp", std::ios::binary);
#if defined(_WIN32)
            list << "/dll /noentry /nodefaultlib /nologo /machine:x64 /out:" << kLibraryName << " /noimplib /opt:ref /opt:noicf\n";
#else
            list << "-shared -nostdlib -m elf_x86_64 -o " << kLibraryName << " --eh-frame-hdr --gc-sections --no-undefined -z noexecstack --build-id=none\n";
#endif
            for (const Unit &unit : units)
                list << "obj/" << unit.path.stem().string() << ".obj\n";
        }
        if (const Result result = runOne(tools / kLinker, words({"@link.rsp"}), 0.97, 1.0, 5.0, kLinking); result != Result::Done)
        {
            error = "The game couldn't be put together." + logHint;
            return result;
        }
        fs::rename(kWork / kLibraryName, kLibrary, ec);
        if (ec)
        {
            error = "Kuzo can't write to " + fs::absolute(kLibrary, ec).string() + ". Close the game if it is still running.";
            return Result::Failed;
        }
        std::ofstream(kVersion, std::ios::binary) << wanted;
        if (readAll(kVersion) != wanted)
        {
            error = "Kuzo can't write to " + fs::absolute(kVersion, ec).string() + ".";
            return Result::Failed;
        }
        report(1.0, "Ready");
        return Result::Done;
    }

    bool load(std::string &error)
    {
        std::error_code ec;
#if defined(_WIN32)
        const HMODULE library = LoadLibraryW(fs::absolute(kLibrary, ec).c_str());
        const auto entriesOf = library ? reinterpret_cast<Ps2GameLibraryEntries>(GetProcAddress(library, PS2_GAME_LIBRARY_EXPORT)) : nullptr;
        const std::string reason = entriesOf ? "" : "error " + std::to_string(GetLastError());
#else
        void *const library = dlopen(fs::absolute(kLibrary, ec).c_str(), RTLD_NOW | RTLD_LOCAL);
        const auto entriesOf = library ? reinterpret_cast<Ps2GameLibraryEntries>(dlsym(library, PS2_GAME_LIBRARY_EXPORT)) : nullptr;
        const char *const problem = entriesOf ? nullptr : dlerror();
        const std::string reason = problem ? problem : "";
#endif
        if (!entriesOf)
        {
            error = "The game's library can't be loaded (" + reason + ").";
            return false;
        }

#define PS2X_HOST_ENTRY(name) &ps2_syscalls::name,
        static const Ps2GuestFunction syscalls[] = {PS2_SYSCALL_LIST(PS2X_HOST_ENTRY)};
#undef PS2X_HOST_ENTRY
#define PS2X_HOST_ENTRY(name) &ps2_stubs::name,
        static const Ps2GuestFunction stubs[] = {PS2_STUB_LIST(PS2X_HOST_ENTRY)};
#undef PS2X_HOST_ENTRY
        using R = PS2Runtime;
        using C = R5900Context;
        Ps2GameHost host{};
        host.hostSize = sizeof(host);
        host.contextSize = sizeof(R5900Context);
        host.syscallCount = static_cast<uint32_t>(std::size(syscalls));
        host.stubCount = static_cast<uint32_t>(std::size(stubs));
        host.syscalls = syscalls;
        host.stubs = stubs;
        host.dispatchGuestBranch = [](R *r, uint8_t *m, C *c, uint32_t target, uint32_t source, uint32_t fallthrough, int kind, const char *name)
        { return r->dispatchGuestBranch(m, c, target, source, fallthrough, static_cast<R::GuestBranchKind>(kind), name); };
        host.eeCheckpointDue = [](R *r, uint32_t cycles)
        { return r->eeCheckpointDue(cycles); };
        host.signalException = [](R *r, C *c, int exception)
        { r->SignalException(c, static_cast<PS2Exception>(exception)); };
        host.executeVU0Microprogram = [](R *r, uint8_t *m, C *c, uint32_t address, uint32_t cycles)
        { r->executeVU0Microprogram(m, c, address, cycles); };
        host.vu0StartMicroProgram = [](R *r, uint8_t *m, C *c, uint32_t address)
        { r->vu0StartMicroProgram(m, c, address); };
        host.handleSyscall = [](R *r, uint8_t *m, C *c, uint32_t id)
        { r->handleSyscall(m, c, id); };
        host.handleBreak = [](R *r, uint8_t *m, C *c)
        { r->handleBreak(m, c); };
        host.handleTrap = [](R *r, uint8_t *m, C *c)
        { r->handleTrap(m, c); };
        host.handleTLBR = [](R *r, uint8_t *m, C *c)
        { r->handleTLBR(m, c); };
        host.handleTLBWI = [](R *r, uint8_t *m, C *c)
        { r->handleTLBWI(m, c); };
        host.handleTLBWR = [](R *r, uint8_t *m, C *c)
        { r->handleTLBWR(m, c); };
        host.handleTLBP = [](R *r, uint8_t *m, C *c)
        { r->handleTLBP(m, c); };
        host.clearLLBit = [](R *r, C *c)
        { r->clearLLBit(c); };
        host.load8 = [](R *r, uint8_t *m, C *c, uint32_t a)
        { return r->Load8(m, c, a); };
        host.load16 = [](R *r, uint8_t *m, C *c, uint32_t a)
        { return r->Load16(m, c, a); };
        host.load32 = [](R *r, uint8_t *m, C *c, uint32_t a)
        { return r->Load32(m, c, a); };
        host.load64 = [](R *r, uint8_t *m, C *c, uint32_t a)
        { return r->Load64(m, c, a); };
        host.load128 = [](R *r, uint8_t *m, C *c, uint32_t a)
        { return r->Load128(m, c, a); };
        host.store8 = [](R *r, uint8_t *m, C *c, uint32_t a, uint8_t v)
        { r->Store8(m, c, a, v); };
        host.store16 = [](R *r, uint8_t *m, C *c, uint32_t a, uint16_t v)
        { r->Store16(m, c, a, v); };
        host.store32 = [](R *r, uint8_t *m, C *c, uint32_t a, uint32_t v)
        { r->Store32(m, c, a, v); };
        host.store64 = [](R *r, uint8_t *m, C *c, uint32_t a, uint64_t v)
        { r->Store64(m, c, a, v); };
        host.store128 = [](R *r, uint8_t *m, C *c, uint32_t a, const __m128i *v)
        { r->Store128(m, c, a, *v); };
        host.vu0MacroFlags = [](C *c, const __m128 *result, uint32_t dest)
        { ps2xVu0MacroFlags(c, *result, dest); };

        uint32_t count = 0;
        const Ps2GameEntry *entries = entriesOf(&host, &count);
        if (!entries)
        {
            error = "The game's library was made for another version of Kuzo.";
            return false;
        }
        for (uint32_t i = 0; i < count; ++i)
        {
            const uint32_t slot = (entries[i].address - g_ps2RecompiledFunctionTableBase) >> 2;
            if (entries[i].address < g_ps2RecompiledFunctionTableBase || slot >= g_ps2RecompiledFunctionTableSlotCount)
            {
                error = "The game's library is damaged.";
                return false;
            }
            g_ps2RecompiledFunctionTable[slot] = entries[i].function;
        }
        std::cerr << "[game] " << count << " entry points from " << kLibrary.string() << std::endl;
        return true;
    }
#else
    bool ready(const fs::path &) { return false; }
    Result make(const fs::path &, const Report &, std::string &error)
    {
        error = "Building the game on this system isn't supported yet.";
        return Result::Failed;
    }
    bool load(std::string &error)
    {
        error = "Building the game on this system isn't supported yet.";
        return false;
    }
#endif
}
