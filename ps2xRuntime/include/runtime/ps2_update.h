#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

// New versions of Kuzo from its GitHub releases, for the launcher window.
// (ps2_update.cpp)
//
// On Windows the program itself never goes online: the browser opens the page
// of the releases, and the rest of this only installs RTX Remix from a zip that
// the player downloaded.
//
// The check asks GitHub for the latest release and sends nothing about the
// player. An update is downloaded next to the program, checked against the
// SHA-256 that GitHub lists for the file, unpacked, and then takes the place of
// the old files; if any of them can't be replaced, all the old ones come back.
// Saves, settings and the built game are in the data folder and stay.
//
// Testing: PS2X_UPDATE_FROM=0.2.0 makes this program count as that version.
namespace ps2x::update
{
    struct Release
    {
        std::string version; // "0.2.4"
        std::string page;    // to read about it
        std::string url;     // this system's file
        std::string sha256;  // 64 lower case hex digits
        uint64_t size = 0;
    };

    // False when the answer has no release with a file for this system.
    bool parseRelease(std::string_view json, std::string_view fileEnd, Release &release);
    // 0.2.10 is newer than 0.2.9. Anything that isn't a version is never newer.
    bool newer(std::string_view version, std::string_view than);
    std::string sha256(const std::filesystem::path &file);
    // Unpacks a zip into a folder that is there. False when anything in it is
    // damaged, or would end up outside; what came before is then left behind.
    bool unzip(const std::filesystem::path &file, const std::filesystem::path &folder);
    // Puts everything in `from` into `to`, where whatever has the same name
    // becomes <name>.kuzo-old. On a failure nothing has changed.
    bool replaceFiles(const std::filesystem::path &from, const std::filesystem::path &to, std::string &error);

    enum class State
    {
        Off,        // no version of its own (a build from source), or not wanted
        Checking,
        Current,
        Offline,    // the check didn't work, which is not worth a message
        Available,
        Downloading,
        Installing,
        Ready,      // start again with restart()
        Failed      // see error()
    };

    class Updater
    {
    public:
        Updater();
        ~Updater(); // stops a download

        void check();   // on a thread; also clears away the files of the last update
        void install(); // when Available or Failed
        void cancel();
        // NVIDIA's RTX Remix, from its downloaded zip into this folder. The
        // state goes from Off to Ready or Failed.
        void installRemix(const std::filesystem::path &zip, const std::filesystem::path &folder);

        State state() const;
        Release release() const;
        std::string error() const;
        float progress() const; // of the download, 0..1

    private:
        struct Work;
        std::unique_ptr<Work> m;
    };

    bool online(); // whether this program can look for updates itself
    constexpr const char *kLatestPage = "https://github.com/tisquantum/kuzo/releases/latest";
    const char *remixAddress(); // the zip for installRemix()
    std::string currentVersion(); // empty in a build from source
    // Starts the new version with the same data folder. The caller then ends.
    bool restart(const std::filesystem::path &data);
    void openPage(const std::string &url); // only Kuzo's releases and remixAddress()
}
