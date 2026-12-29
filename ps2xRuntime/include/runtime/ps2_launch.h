#pragma once

#include <filesystem>
#include <string>

// How the program starts: its options, where it keeps its files, and what the
// player picked as their copy of the game. (ps2_launch.cpp)
//
//   kuzo                              the launcher window
//   kuzo --play                       straight into the game, with the copy used last
//   kuzo --iso <disc.iso>             straight into the game (also --game, and an
//                                     .iso dropped on the program); a folder with
//                                     the disc's files works too
//   kuzo --prepare --iso <disc.iso>   only makes the game from the disc (ps2_game_build.h),
//                                     without a window; "progress 0.4 text" lines on stdout
//   kuzo --data <folder>              saves, settings, screenshots, logs and cache
//   kuzo <SCUS_971.40> [...]          as before: that file, from the current folder
//
// Without --data: RECOMPLAUNCHER_DATA, the program's folder when portable.txt
// is in it, a source folder's own (one with game/<disc>/SCUS_971.40 in it), or
// the system's usual place for a program's files.
namespace ps2x::launch
{
    constexpr int kExitNoGame = 20; // recomplauncher.json explains it to the player

    struct Options
    {
        std::filesystem::path elf;  // the old way: nothing below applies
        std::filesystem::path game; // picked on the command line
        std::filesystem::path data;
        bool play = false; // no launcher window
        bool prepare = false;
        bool help = false;
        std::string error; // an option that makes no sense
    };
    Options parse(int argc, char *argv[]);

    // Makes the data folder, starts the log in it and makes it the current
    // folder. False when it can't be written.
    bool enterData(const std::filesystem::path &data, bool log = true);

    // The copy the player used last (or the source folder's own); empty: none.
    std::filesystem::path lastGame();
    void rememberGame(const std::filesystem::path &game);

    struct Game
    {
        bool ok = false;
        std::string message;       // for the player: what it is, or what is wrong
        std::filesystem::path elf; // the program to start
        std::filesystem::path image; // the disc image, when it is one
    };
    // Looks at a disc image, a folder with the disc's files, or the program in
    // one. An image is opened (ps2_disc.h) and the few small files the
    // drivers need are copied to cache/disc.
    Game check(const std::filesystem::path &game);

    // The launcher window (ps2_launcher.cpp). True to play `game`, which is made
    // from the disc first when it has to be; at once with `play`.
    bool showWindow(Game &game, bool play);
    // --prepare: the exit code.
    int prepare(const Game &game);
}
