#include "runtime/ps2_launch.h"

#include "runtime/ps2_disc.h"
#include "runtime/ps2_game_build.h"
#include "runtime/ps2_input.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>

namespace ps2x::launch
{
    namespace
    {
        namespace fs = std::filesystem;

        constexpr const char *kElf = "SCUS_971.40"; // USA, the release this program was made from
        constexpr const char *kLastGame = "last_game.txt";

        fs::path g_sourceGame; // the disc folder of a source folder

        std::string upper(std::string text)
        {
            for (char &c : text)
                c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            return text;
        }

        bool isImage(const fs::path &path)
        {
            const std::string extension = upper(path.extension().string());
            return extension == ".ISO";
        }

        // A folder above the program with the disc's files in game/<disc>.
        fs::path sourceFolder(const fs::path &program)
        {
            std::error_code error;
            for (fs::path dir = program; !dir.empty(); dir = dir.parent_path())
            {
                if (fs::is_directory(dir / "game", error))
                {
                    for (const auto &entry : fs::directory_iterator(dir / "game", error))
                    {
                        if (fs::exists(entry.path() / kElf, error) && fs::exists(entry.path() / "SYSTEM.CNF", error))
                        {
                            g_sourceGame = entry.path();
                            return dir;
                        }
                    }
                }
                if (dir == dir.root_path())
                    break;
            }
            return {};
        }

        fs::path dataFolder()
        {
            if (const char *data = std::getenv("RECOMPLAUNCHER_DATA"); data && *data)
                return ps2x::host::environmentPath("RECOMPLAUNCHER_DATA");
            const fs::path program = ps2x::host::programFolder();
            std::error_code error;
            if (fs::exists(program / "portable.txt", error))
                return program;
            if (const fs::path source = sourceFolder(program); !source.empty())
                return source;
#if defined(_WIN32)
            return ps2x::host::environmentPath("LOCALAPPDATA") / "Kuzo";
#else
            if (const char *data = std::getenv("XDG_DATA_HOME"); data && *data)
                return fs::path(data) / "kuzo";
            const char *home = std::getenv("HOME");
            return fs::path(home ? home : ".") / ".local" / "share" / "kuzo";
#endif
        }

        // The game's id from SYSTEM.CNF ("BOOT2 = cdrom0:\SCUS_971.40;1").
        std::string bootFile(const std::string &systemCnf)
        {
            const size_t at = systemCnf.find("cdrom0:");
            if (at == std::string::npos)
                return {};
            std::string name = systemCnf.substr(at + 7u);
            name = name.substr(0, name.find_first_of(";\r\n "));
            name.erase(0, name.find_first_not_of("\\/"));
            return upper(name);
        }

        std::string wrongGame(const std::string &boot)
        {
            if (boot.size() < 11u)
                return "This isn't The Mark of Kri. Kuzo needs the USA release, serial SCUS-97140.";
            const std::string serial = boot.substr(0, 4) + "-" + boot.substr(5, 3) + boot.substr(9, 2);
            return "This disc is " + serial + ". Kuzo needs the USA release of The Mark of Kri, serial SCUS-97140.";
        }

        std::string readText(const fs::path &path)
        {
            std::ifstream in(path, std::ios::binary);
            return {std::istreambuf_iterator<char>(in), {}};
        }
    }

    Options parse(int argc, char *argv[])
    {
        Options options;
        const std::vector<fs::path> args = ps2x::host::arguments(argc, argv);
        for (size_t i = 1; i < args.size(); ++i)
        {
            const std::string arg = args[i].string();
            auto take = [&](const char *name, fs::path &out)
            {
                const std::string start = std::string(name) + "=";
                if (arg.rfind(start, 0) == 0)
                {
                    out = fs::path(args[i].native().substr(start.size()));
                    return true;
                }
                if (arg != name)
                    return false;
                if (i + 1 < args.size())
                    out = args[++i];
                else
                    options.error = std::string(name) + " needs a path after it.";
                return true;
            };
            if (take("--iso", options.game) || take("--game", options.game) || take("--data", options.data))
                continue;
            if (arg == "--play")
                options.play = true;
            else if (arg == "--prepare")
                options.prepare = true;
            else if (arg == "--help" || arg == "-h")
                options.help = true;
            else if (i == 1 && arg.rfind("--", 0) != 0)
            {
                std::error_code error;
                if (!isImage(args[i]) && !fs::is_directory(args[i], error))
                {
                    options.elf = args[i];
                    return options;
                }
                options.game = args[i];
            }
            else
                options.error = "Unknown option: " + arg;
        }
        std::error_code error;
        if (!options.game.empty())
        {
            options.game = fs::absolute(options.game, error); // before the current folder changes
            options.play = true;
        }
        options.data = fs::absolute(options.data.empty() ? dataFolder() : options.data, error);
        return options;
    }

    bool enterData(const std::filesystem::path &data, bool log)
    {
        std::error_code error;
        fs::create_directories(data, error);
        fs::current_path(data, error);
        if (error)
            return false;
        if (!log)
            return true;
        // One log for each run, the last five kept.
        fs::create_directories("logs", error);
        std::vector<fs::path> logs;
        for (const auto &entry : fs::directory_iterator("logs", error))
        {
            if (entry.path().filename().string().rfind("kuzo_", 0) == 0 && entry.path().extension() == ".log")
                logs.push_back(entry.path());
        }
        std::sort(logs.begin(), logs.end());
        for (size_t i = 0; i + 4u < logs.size(); ++i)
            fs::remove(logs[i], error);
        ps2x::host::logTo("logs");
        return true;
    }

    std::filesystem::path lastGame()
    {
        std::ifstream in(kLastGame, std::ios::binary);
        std::string text;
        std::getline(in, text);
        std::error_code error;
        const fs::path path(std::u8string(text.begin(), text.end()));
        if (!text.empty() && fs::exists(path, error))
            return path;
        return g_sourceGame;
    }

    void rememberGame(const std::filesystem::path &game)
    {
        const std::u8string text = game.u8string();
        std::ofstream(kLastGame, std::ios::binary | std::ios::trunc).write(reinterpret_cast<const char *>(text.data()), static_cast<std::streamsize>(text.size()));
    }

    int prepare(const Game &game)
    {
        auto say = [](const std::string &line)
        {
            std::printf("%s\n", line.c_str());
            std::fflush(stdout);
        };
        if (!game.ok)
        {
            say("wrong-input game " + game.message);
            return kExitNoGame;
        }
        if (!ps2x::build::needed() || ps2x::build::ready(game.elf))
        {
            say("progress 1 Already built");
            return 0;
        }
        std::string error;
        int shown = -1;
        const ps2x::build::Result result = ps2x::build::make(game.elf, [&](double part, const std::string &text)
                                                             {
            if (const int percent = static_cast<int>(part * 100.0); percent > shown)
            {
                shown = percent;
                char number[16];
                std::snprintf(number, sizeof(number), "%.2f", part);
                say(std::string("progress ") + number + " " + text);
            }
            return true; }, error);
        if (result == ps2x::build::Result::Done)
            return 0;
        say(error);
        return 1;
    }

    Game check(const std::filesystem::path &picked)
    {
        Game game;
        std::error_code error;
        ps2x::disc::close();
        if (picked.empty() || !fs::exists(picked, error))
        {
            game.message = picked.empty() ? "Pick your copy of the game to begin." : "Your copy of the game isn't there any more. Pick it again.";
            return game;
        }
        const bool folder = fs::is_directory(picked, error);
        if (folder || upper(picked.filename().string()) == kElf)
        {
            const fs::path dir = folder ? picked : picked.parent_path();
            if (!fs::exists(dir / kElf, error) || !fs::exists(dir / "BARB.WAD", error))
            {
                const std::string boot = bootFile(readText(dir / "SYSTEM.CNF"));
                game.message = boot.empty() ? "The game's files aren't in this folder. Pick your disc image (.iso)."
                               : boot == kElf ? "Some of the disc's files are missing in this folder. Pick your disc image (.iso)."
                                              : wrongGame(boot);
                return game;
            }
            game.elf = dir / kElf;
            game.message = "The Mark of Kri (USA), from a folder";
            game.ok = true;
            return game;
        }

        const std::string extension = upper(picked.extension().string());
        if (extension == ".CHD" || extension == ".CSO" || extension == ".ZSO" || extension == ".ZIP" || extension == ".7Z")
        {
            game.message = "Compressed copies can't be read yet. Convert it to .iso first.";
            return game;
        }
        if (!ps2x::disc::open(picked, game.message))
            return game;
        const fs::path cache = fs::absolute(fs::path("cache") / "disc", error);
        if (!ps2x::disc::find(kElf) || !ps2x::disc::find("BARB.WAD"))
        {
            std::string boot;
            if (const ps2x::disc::File *cnf = ps2x::disc::find("SYSTEM.CNF"); cnf && cnf->size < 4096u && ps2x::disc::extract(*cnf, cache / "check.cnf"))
                boot = bootFile(readText(cache / "check.cnf"));
            fs::remove(cache / "check.cnf", error);
            game.message = boot == kElf ? "The disc image is incomplete. Copy your disc again." : wrongGame(boot);
            return game;
        }
        for (const ps2x::disc::File &file : ps2x::disc::files())
        {
            if (file.path != kElf && file.path != "SYSTEM.CNF" && file.path.rfind("MODULES/", 0) != 0)
                continue;
            if (!ps2x::disc::extract(file, cache / fs::path(file.path)))
            {
                game.message = "The game's drivers can't be written to " + cache.string() + ". Is the drive full?";
                return game;
            }
        }
        game.elf = cache / kElf;
        game.image = picked;
        game.message = "The Mark of Kri (USA), disc image";
        game.ok = true;
        return game;
    }
}
