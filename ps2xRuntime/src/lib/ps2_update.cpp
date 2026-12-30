#include "runtime/ps2_update.h"

#include "runtime/ps2_input.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")
#elif defined(PS2X_X11)
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#ifndef KUZO_VERSION_TEXT
#define KUZO_VERSION_TEXT "0.0.0"
#endif

namespace ps2x::update
{
    namespace
    {
        namespace fs = std::filesystem;

        constexpr const char *kLatest = "https://api.github.com/repos/tisquantum/kuzo/releases/latest";
        constexpr const char *kFiles = "https://github.com/tisquantum/kuzo/releases/";
        // The version this was made with. A newer one needs trying first: 1.6.1
        // is twice the size and refuses NVIDIA drivers before 616.92.
        constexpr const char *kRemix = "https://github.com/NVIDIAGameWorks/rtx-remix/releases/download/remix-1.5.2/remix-1.5.2-release.zip";
        constexpr const char *kRemixSum = "cc424be4dd1a0c6fd922bc6a7f8e5f6582baea7043a38afa6686d8b6faabad01";
        constexpr uint64_t kRemixSize = 231'778'218u;
        constexpr uint64_t kMaxSize = 1'000'000'000u;
        constexpr const char *kOld = ".kuzo-old";
        constexpr const char *kWork = ".kuzo-update"; // in the program's folder, so files move without copying
#if defined(_WIN32)
        constexpr const char *kFileEnd = "-windows-x64.zip";
        constexpr const char *kProgram = "kuzo.exe";
#else
        constexpr const char *kFileEnd = "-linux-x64.tar.xz";
        constexpr const char *kProgram = "kuzo";
#endif

        // Just enough JSON: calls `value` with the path of every string and
        // number, like "assets.2.name". False on anything malformed.
        class Json
        {
        public:
            using Found = std::function<void(const std::string &path, const std::string &value)>;
            Json(std::string_view text, const Found &found) : m_text(text), m_found(found) {}
            bool read()
            {
                if (!value("", 0))
                    return false;
                space();
                return m_at == m_text.size();
            }

        private:
            void space()
            {
                while (m_at < m_text.size() && std::strchr(" \t\r\n", m_text[m_at]) && m_text[m_at])
                    ++m_at;
            }
            bool take(char c)
            {
                space();
                if (m_at >= m_text.size() || m_text[m_at] != c)
                    return false;
                ++m_at;
                return true;
            }
            bool string(std::string &out)
            {
                if (!take('"'))
                    return false;
                while (m_at < m_text.size())
                {
                    const char c = m_text[m_at++];
                    if (c == '"')
                        return true;
                    if (c != '\\')
                    {
                        out += c;
                        continue;
                    }
                    if (m_at >= m_text.size())
                        return false;
                    const char escaped = m_text[m_at++];
                    if (escaped == 'u') // only in texts that aren't used here
                    {
                        if (m_text.size() - m_at < 4u)
                            return false;
                        m_at += 4u;
                        out += '?';
                    }
                    else
                        out += escaped == 'n' ? '\n' : escaped == 't' ? '\t' : escaped == 'r' ? '\r' : escaped;
                }
                return false;
            }
            bool value(const std::string &path, int depth)
            {
                space();
                if (depth > 32 || m_at >= m_text.size())
                    return false;
                const char c = m_text[m_at];
                if (c == '"')
                {
                    std::string text;
                    if (!string(text))
                        return false;
                    m_found(path, text);
                    return true;
                }
                if (c == '{' || c == '[')
                {
                    const char end = c == '{' ? '}' : ']';
                    ++m_at;
                    if (take(end))
                        return true;
                    for (int i = 0;; ++i)
                    {
                        std::string name;
                        if (c == '[')
                            name = std::to_string(i);
                        else if (!(space(), string(name)) || !take(':'))
                            return false;
                        if (!value(path.empty() ? name : path + "." + name, depth + 1))
                            return false;
                        if (take(end))
                            return true;
                        if (!take(','))
                            return false;
                    }
                }
                const size_t start = m_at;
                while (m_at < m_text.size() && !std::strchr(",]} \t\r\n", m_text[m_at]))
                    ++m_at;
                if (m_at == start)
                    return false;
                m_found(path, std::string(m_text.substr(start, m_at - start)));
                return true;
            }

            std::string_view m_text;
            const Found &m_found;
            size_t m_at = 0;
        };

        bool readVersion(std::string_view text, std::array<uint32_t, 3> &out)
        {
            if (!text.empty() && text.front() == 'v')
                text.remove_prefix(1);
            const char *at = text.data(), *const end = at + text.size();
            for (size_t i = 0; i < out.size(); ++i)
            {
                if (i > 0 && (at == end || *at++ != '.'))
                    return false;
                const auto [next, error] = std::from_chars(at, end, out[i]);
                if (error != std::errc() || next == at)
                    return false;
                at = next;
            }
            return at == end;
        }

        class Sha256
        {
        public:
            void add(const uint8_t *data, size_t size)
            {
                m_size += size;
                while (size > 0)
                {
                    const size_t part = std::min(size, sizeof(m_block) - m_used);
                    std::memcpy(m_block + m_used, data, part);
                    m_used += part;
                    data += part;
                    size -= part;
                    if (m_used == sizeof(m_block))
                    {
                        block();
                        m_used = 0;
                    }
                }
            }
            std::string finish()
            {
                const uint64_t bits = m_size * 8u;
                const uint8_t one = 0x80, zero = 0;
                add(&one, 1);
                while (m_used != 56u)
                    add(&zero, 1);
                uint8_t length[8];
                for (int i = 0; i < 8; ++i)
                    length[i] = static_cast<uint8_t>(bits >> (56 - 8 * i));
                add(length, 8);
                char text[65] = {};
                for (int i = 0; i < 8; ++i)
                    std::snprintf(text + i * 8, 9, "%08x", m_state[i]);
                return text;
            }

        private:
            static uint32_t turn(uint32_t v, int by) { return (v >> by) | (v << (32 - by)); }
            void block()
            {
                static constexpr uint32_t k[64] = {
                    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be,
                    0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa,
                    0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85,
                    0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
                    0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
                    0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
                uint32_t w[64];
                for (int i = 0; i < 16; ++i)
                    w[i] = (uint32_t(m_block[i * 4]) << 24) | (uint32_t(m_block[i * 4 + 1]) << 16) | (uint32_t(m_block[i * 4 + 2]) << 8) | m_block[i * 4 + 3];
                for (int i = 16; i < 64; ++i)
                    w[i] = w[i - 16] + (turn(w[i - 15], 7) ^ turn(w[i - 15], 18) ^ (w[i - 15] >> 3)) + w[i - 7] +
                           (turn(w[i - 2], 17) ^ turn(w[i - 2], 19) ^ (w[i - 2] >> 10));
                uint32_t s[8];
                std::memcpy(s, m_state, sizeof(s));
                for (int i = 0; i < 64; ++i)
                {
                    const uint32_t a = s[7] + (turn(s[4], 6) ^ turn(s[4], 11) ^ turn(s[4], 25)) + ((s[4] & s[5]) ^ (~s[4] & s[6])) + k[i] + w[i];
                    const uint32_t b = (turn(s[0], 2) ^ turn(s[0], 13) ^ turn(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
                    for (int n = 7; n > 0; --n)
                        s[n] = s[n - 1];
                    s[4] += a;
                    s[0] = a + b;
                }
                for (int i = 0; i < 8; ++i)
                    m_state[i] += s[i];
            }

            uint32_t m_state[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
            uint8_t m_block[64] = {};
            size_t m_used = 0;
            uint64_t m_size = 0;
        };

        // The body of an https address; `part` gets it in pieces and returns
        // false to stop.
        using Part = std::function<bool(const char *data, size_t size)>;

#if defined(_WIN32)
        struct Internet
        {
            HINTERNET handle = nullptr;
            ~Internet()
            {
                if (handle)
                    WinHttpCloseHandle(handle);
            }
        };

        bool get(const std::string &url, const std::atomic<bool> &, const Part &part)
        {
            const std::wstring wide(url.begin(), url.end());
            wchar_t host[256] = L"", path[4096] = L"";
            URL_COMPONENTS parts{};
            parts.dwStructSize = sizeof(parts);
            parts.lpszHostName = host;
            parts.dwHostNameLength = static_cast<DWORD>(std::size(host));
            parts.lpszUrlPath = path;
            parts.dwUrlPathLength = static_cast<DWORD>(std::size(path));
            if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &parts) || parts.nScheme != INTERNET_SCHEME_HTTPS)
                return false;
            Internet session{WinHttpOpen(L"Kuzo", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)};
            if (!session.handle)
                return false;
            WinHttpSetTimeouts(session.handle, 8000, 8000, 15000, 15000);
            Internet server{WinHttpConnect(session.handle, host, parts.nPort, 0)};
            if (!server.handle)
                return false;
            // Redirects are followed, but never from https to http (WinHTTP's default).
            Internet request{WinHttpOpenRequest(server.handle, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)};
            DWORD status = 0, size = sizeof(status);
            if (!request.handle || !WinHttpSendRequest(request.handle, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
                !WinHttpReceiveResponse(request.handle, nullptr) ||
                !WinHttpQueryHeaders(request.handle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size,
                                     WINHTTP_NO_HEADER_INDEX) ||
                status != 200)
                return false;
            std::vector<char> data(65536);
            for (;;)
            {
                DWORD got = 0;
                if (!WinHttpReadData(request.handle, data.data(), static_cast<DWORD>(data.size()), &got))
                    return false;
                if (got == 0)
                    return true;
                if (!part(data.data(), got))
                    return false;
            }
        }

        bool unpack(const fs::path &file, const fs::path &folder)
        {
            // Windows' own tar reads zip files.
            wchar_t system[MAX_PATH] = L"";
            GetSystemDirectoryW(system, MAX_PATH);
            const fs::path tar = fs::path(system) / "tar.exe";
            std::wstring line = L"\"" + tar.native() + L"\" -xf \"" + file.native() + L"\" -C \"" + folder.native() + L"\"";
            STARTUPINFOW startup{};
            startup.cb = sizeof(startup);
            PROCESS_INFORMATION process{};
            if (!CreateProcessW(tar.c_str(), line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process))
                return false;
            WaitForSingleObject(process.hProcess, INFINITE);
            DWORD code = 1;
            GetExitCodeProcess(process.hProcess, &code);
            CloseHandle(process.hThread);
            CloseHandle(process.hProcess);
            return code == 0;
        }
#elif defined(PS2X_X11)
        // Runs a program; with `part`, that gets what it writes.
        bool run(const std::vector<std::string> &words, const std::atomic<bool> *stop, const Part &part)
        {
            int ends[2] = {-1, -1};
            if (part && ::pipe2(ends, O_CLOEXEC) != 0)
                return false;
            std::vector<char *> arguments;
            for (const std::string &word : words)
                arguments.push_back(const_cast<char *>(word.c_str()));
            arguments.push_back(nullptr);
            const pid_t child = ::fork();
            if (child == 0)
            {
                const int none = ::open("/dev/null", O_RDWR);
                ::dup2(none, 0);
                ::dup2(part ? ends[1] : none, 1);
                ::dup2(none, 2);
                ::execvp(arguments[0], arguments.data());
                ::_exit(127);
            }
            bool good = child > 0;
            if (part)
            {
                ::close(ends[1]);
                std::vector<char> data(65536);
                while (good)
                {
                    const ssize_t got = ::read(ends[0], data.data(), data.size());
                    if (got < 0 && errno == EINTR)
                        continue;
                    if (got <= 0)
                        break;
                    good = part(data.data(), static_cast<size_t>(got)) && !(stop && *stop);
                }
                ::close(ends[0]);
            }
            if (child <= 0)
                return false;
            if (!good)
                ::kill(child, SIGTERM);
            int status = -1;
            while (::waitpid(child, &status, 0) < 0 && errno == EINTR)
            {
            }
            return good && WIFEXITED(status) && WEXITSTATUS(status) == 0;
        }

        bool get(const std::string &url, const std::atomic<bool> &stop, const Part &part)
        {
            return run({"curl", "-sSfL", "--proto", "=https", "--connect-timeout", "8", "--speed-limit", "1", "--speed-time", "15", "-A", "Kuzo", "--", url},
                       &stop, part);
        }

        bool unpack(const fs::path &file, const fs::path &folder)
        {
            return run({"tar", "-xf", file.string(), "-C", folder.string()}, nullptr, {});
        }
#else
        bool get(const std::string &, const std::atomic<bool> &, const Part &) { return false; }
        bool unpack(const fs::path &, const fs::path &) { return false; }
#endif

        // What an update left behind; the old program may still be ending.
        void clearOld(const fs::path &folder)
        {
            std::error_code error;
            fs::remove_all(folder / kWork, error);
            std::vector<fs::path> old;
            for (const auto &entry : fs::directory_iterator(folder, error))
            {
                fs::path without = entry.path();
                if (without.extension() == kOld && fs::exists(without.replace_extension(), error))
                    old.push_back(entry.path());
            }
            for (const fs::path &path : old)
                fs::remove_all(path, error);
        }
    }

    bool parseRelease(std::string_view json, std::string_view fileEnd, Release &release)
    {
        struct Asset
        {
            std::string name, url, digest;
            uint64_t size = 0;
        };
        std::vector<Asset> assets;
        Release found;
        const Json::Found take = [&](const std::string &path, const std::string &value)
        {
            if (path == "tag_name")
                found.version = value;
            else if (path == "html_url")
                found.page = value;
            else if (path.rfind("assets.", 0) == 0)
            {
                const size_t dot = path.find('.', 7u);
                const size_t index = static_cast<size_t>(std::atoi(path.c_str() + 7));
                if (dot == std::string::npos || index > 200u)
                    return;
                if (assets.size() <= index)
                    assets.resize(index + 1u);
                const std::string name = path.substr(dot + 1u);
                if (name == "name")
                    assets[index].name = value;
                else if (name == "browser_download_url")
                    assets[index].url = value;
                else if (name == "digest")
                    assets[index].digest = value;
                else if (name == "size")
                    assets[index].size = std::strtoull(value.c_str(), nullptr, 10);
            }
        };
        std::array<uint32_t, 3> numbers{};
        if (!Json(json, take).read() || !readVersion(found.version, numbers) || found.page.rfind(kFiles, 0) != 0)
            return false;
        if (found.version.front() == 'v')
            found.version.erase(0, 1);
        for (const Asset &asset : assets)
        {
            constexpr std::string_view kind = "sha256:";
            const bool ours = asset.name.size() > fileEnd.size() && asset.name.compare(asset.name.size() - fileEnd.size(), fileEnd.size(), fileEnd) == 0;
            if (!ours || asset.url.rfind(kFiles, 0) != 0 || asset.size == 0u || asset.size > kMaxSize ||
                asset.digest.rfind(kind, 0) != 0 || asset.digest.size() != kind.size() + 64u)
                continue;
            found.url = asset.url;
            found.size = asset.size;
            found.sha256 = asset.digest.substr(kind.size());
            release = found;
            return true;
        }
        return false;
    }

    bool newer(std::string_view version, std::string_view than)
    {
        std::array<uint32_t, 3> a{}, b{};
        return readVersion(version, a) && readVersion(than, b) && a > b;
    }

    std::string sha256(const std::filesystem::path &file)
    {
        std::ifstream in(file, std::ios::binary);
        if (!in)
            return {};
        Sha256 sum;
        std::vector<char> data(1u << 20);
        while (in.read(data.data(), static_cast<std::streamsize>(data.size())) || in.gcount() > 0)
            sum.add(reinterpret_cast<const uint8_t *>(data.data()), static_cast<size_t>(in.gcount()));
        return sum.finish();
    }

    bool replaceFiles(const std::filesystem::path &from, const std::filesystem::path &to, std::string &message)
    {
        std::error_code error;
        std::vector<fs::path> names;
        for (const auto &entry : fs::directory_iterator(from, error))
            names.push_back(entry.path().filename());
        if (error || names.empty())
        {
            message = "The update is empty.";
            return false;
        }
        // A running program and its libraries can't be overwritten, but renamed.
        auto oldName = [&](const fs::path &name)
        {
            fs::path path = to / name;
            path += kOld;
            return path;
        };
        std::vector<fs::path> moved, placed;
        for (const fs::path &name : names)
        {
            if (fs::exists(to / name, error))
            {
                fs::remove_all(oldName(name), error);
                fs::rename(to / name, oldName(name), error);
                if (error)
                    break;
                moved.push_back(name);
            }
            fs::rename(from / name, to / name, error);
            if (error)
                break;
            placed.push_back(name);
        }
        if (!error)
            return true;
        message = "The update couldn't replace Kuzo's files (" + error.message() + "). Nothing was changed.";
        for (const fs::path &name : placed)
            fs::rename(to / name, from / name, error);
        for (const fs::path &name : moved)
        {
            fs::rename(oldName(name), to / name, error);
            if (error)
                message = "The update failed and Kuzo's folder is incomplete. Download Kuzo again; your saves are safe.";
        }
        return false;
    }

    struct Updater::Work
    {
        mutable std::mutex mutex;
        std::thread thread;
        std::atomic<bool> stop{false};
        std::atomic<State> state{State::Off};
        std::atomic<uint64_t> got{0};
        Release release;
        fs::path remixFolder;
        std::string error;

        void begin(State first, void (Work::*job)())
        {
            stop = true;
            if (thread.joinable())
                thread.join();
            stop = false;
            state = first;
            thread = std::thread([this, job]
                                 { (this->*job)(); });
        }

        void fail(const std::string &text)
        {
            {
                std::lock_guard lock(mutex);
                error = text;
            }
            std::fprintf(stderr, "update: %s\n", text.c_str());
            state = State::Failed;
        }

        void look()
        {
            clearOld(ps2x::host::programFolder());
            std::string answer;
            Release latest;
            const bool good = get(kLatest, stop, [&](const char *data, size_t size)
                                  {
                answer.append(data, size);
                return !stop && answer.size() < 4u << 20; });
            if (!good || !parseRelease(answer, kFileEnd, latest))
            {
                std::fprintf(stderr, "update: no answer from GitHub\n");
                state = State::Offline;
                return;
            }
            std::fprintf(stderr, "update: this is %s, the latest is %s\n", currentVersion().c_str(), latest.version.c_str());
            const bool available = newer(latest.version, currentVersion());
            {
                std::lock_guard lock(mutex);
                release = latest;
            }
            state = available ? State::Available : State::Current;
        }

        // On a cancel or a failure the state says so, and the file is the caller's to clear.
        bool download(const Release &wanted, const fs::path &file, State cancelled, const std::string &unwritable)
        {
            std::ofstream out(file, std::ios::binary | std::ios::trunc);
            if (!out)
            {
                fail(unwritable);
                return false;
            }
            got = 0;
            const bool good = get(wanted.url, stop, [&](const char *data, size_t size)
                                  {
                out.write(data, static_cast<std::streamsize>(size));
                got += size;
                return !stop && out && got <= wanted.size; });
            out.close();
            if (stop)
                state = cancelled;
            else if (!good || !out)
                fail("The download stopped. Check your connection and the free space, then try again.");
            else
            {
                state = State::Installing;
                return true;
            }
            return false;
        }

        void fetchRemix()
        {
            const Release wanted = release; // only ever this one
            fs::path work = remixFolder;
            work += "-new";
            std::error_code error;
            fs::remove_all(work, error);
            fs::create_directories(work / "files", error);
            // The download and what is in it are there together for a while.
            if (const fs::space_info space = fs::space(work, error); !error && space.available < 1'000'000'000u)
            {
                fs::remove_all(work, error);
                return fail("RTX Remix needs 1 GB of free space to install, and half of that afterwards.");
            }
            std::string problem;
            if (!download(wanted, work / "remix.zip", State::Off, "Kuzo can't write to " + work.string() + "."))
            {
                fs::remove_all(work, error);
                return;
            }
            if (sha256(work / "remix.zip") != wanted.sha256)
                problem = "The download is damaged. Try again.";
            else if (!unpack(work / "remix.zip", work / "files") || !fs::is_regular_file(work / "files" / ".trex" / "d3d9.dll", error))
                problem = "RTX Remix can't be unpacked.";
            else
            {
                std::ofstream(work / "files" / "installed.txt") << wanted.version << "\n" << wanted.url << "\n";
                fs::remove_all(remixFolder, error);
                fs::rename(work / "files", remixFolder, error);
                if (error)
                    problem = "RTX Remix can't be put in " + remixFolder.string() + ".";
            }
            fs::remove_all(work, error);
            if (!problem.empty())
                return fail(problem);
            state = State::Ready;
        }

        void fetch()
        {
            Release wanted;
            {
                std::lock_guard lock(mutex);
                wanted = release;
            }
            const fs::path program = ps2x::host::programFolder();
            const fs::path work = program / kWork;
            std::error_code error;
            fs::remove_all(work, error);
            fs::create_directories(work / "files", error);
            const fs::path file = work / wanted.url.substr(wanted.url.rfind('/') + 1u);
            if (!download(wanted, file, State::Available,
                          "Kuzo can't write to its own folder, " + program.string() + ". Download the new version from its page."))
            {
                fs::remove_all(work, error);
                return;
            }
            fs::path files = work / "files";
            std::string problem;
            if (sha256(file) != wanted.sha256)
                problem = "The download is damaged. Try again.";
            else if (!unpack(file, files))
                problem = "The update can't be unpacked.";
            else
            {
                // On Linux everything is in one folder.
                if (const fs::path inner = files / ("kuzo-" + wanted.version); fs::is_directory(inner, error))
                    files = inner;
                if (!fs::is_regular_file(files / kProgram, error) || !fs::is_directory(files / "kit", error))
                    problem = "The update isn't complete.";
                else
                    replaceFiles(files, program, problem);
            }
            fs::remove_all(work, error);
            if (!problem.empty())
                return fail(problem);
            std::fprintf(stderr, "update: %s installed\n", wanted.version.c_str());
            state = State::Ready;
        }
    };

    Updater::Updater() : m(std::make_unique<Work>()) {}

    Updater::~Updater()
    {
        m->stop = true;
        if (m->thread.joinable())
            m->thread.join();
    }

    void Updater::check()
    {
        // Another launcher that started Kuzo also updates it.
        const char *launched = std::getenv("RECOMPLAUNCHER");
        if (!currentVersion().empty() && !(launched && launched[0] == '1'))
            m->begin(State::Checking, &Work::look);
    }

    void Updater::install()
    {
        if (const State now = m->state; now == State::Available || now == State::Failed)
            m->begin(State::Downloading, &Work::fetch);
    }

    void Updater::installRemix(const std::filesystem::path &folder)
    {
        if (const State now = m->state; now != State::Off && now != State::Failed)
            return;
        {
            std::lock_guard lock(m->mutex);
            m->release = {"1.5.2", "https://github.com/NVIDIAGameWorks/rtx-remix/releases/tag/remix-1.5.2", kRemix, kRemixSum, kRemixSize};
            m->remixFolder = folder;
        }
        m->begin(State::Downloading, &Work::fetchRemix);
    }

    void Updater::cancel()
    {
        if (m->state == State::Downloading)
            m->stop = true;
    }

    State Updater::state() const { return m->state; }

    Release Updater::release() const
    {
        std::lock_guard lock(m->mutex);
        return m->release;
    }

    std::string Updater::error() const
    {
        std::lock_guard lock(m->mutex);
        return m->error;
    }

    float Updater::progress() const
    {
        const uint64_t size = release().size;
        return size ? static_cast<float>(static_cast<double>(m->got) / static_cast<double>(size)) : 0.0f;
    }

    std::string currentVersion()
    {
        const char *pretend = std::getenv("PS2X_UPDATE_FROM");
        const std::string version = pretend && *pretend ? pretend : KUZO_VERSION_TEXT;
        return version == "0.0.0" ? std::string() : version;
    }

    bool restart(const std::filesystem::path &data)
    {
        const fs::path program = ps2x::host::programFolder() / kProgram;
#if defined(_WIN32)
        std::wstring line = L"\"" + program.native() + L"\" --data \"" + data.native() + L"\"";
        SetEnvironmentVariableW(L"PS2X_UPDATE_FROM", nullptr);
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION process{};
        if (!CreateProcessW(program.c_str(), line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process))
            return false;
        AllowSetForegroundWindow(process.dwProcessId);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        return true;
#elif defined(PS2X_X11)
        ::unsetenv("PS2X_UPDATE_FROM");
        const std::string path = program.string(), folder = data.string();
        ::execl(path.c_str(), path.c_str(), "--data", folder.c_str(), static_cast<char *>(nullptr));
        return false;
#else
        (void)data;
        return false;
#endif
    }

    void openPage(const std::string &url)
    {
        if (url.rfind(kFiles, 0) != 0)
            return;
#if defined(_WIN32)
        const std::wstring wide(url.begin(), url.end());
        ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
        ps2x::host::openFolder(url); // xdg-open takes both
#endif
    }
}
