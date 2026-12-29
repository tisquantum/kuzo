#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

// The program ships without any of the game's code. It makes the game library
// from the player's own disc, once, on their PC: the recompiler turns the
// disc's program into C++, Clang compiles it, and build/kuzo_game.dll in the
// data folder is the result. (ps2_game_build.cpp)
//
// What that takes is in the "kit" folder next to the program: the recompiler,
// its settings for this game, the headers in ps2xRuntime/kit, and Clang.
namespace ps2x::build
{
    // Progress from 0 to 1 and what is going on. Return false to cancel.
    using Report = std::function<bool(double part, const std::string &text)>;

    enum class Result
    {
        Done,
        Cancelled,
        Failed,
    };

    // The library in the data folder (the current one) was made by this kit from this program.
    bool ready(const std::filesystem::path &elf);
    // Makes it. `error` is for the player.
    Result make(const std::filesystem::path &elf, const Report &report, std::string &error);
    // Fills the function table from it. Needed before the runtime loads the game's program.
    bool load(std::string &error);
    // False when the game's code was compiled into this program (a build with
    // the recompiler's output in src/runner).
    bool needed();

    // Cuts the recompiler's output (one big file and the function table) into
    // units of about `unitSize` bytes that each compile on their own.
    struct Unit
    {
        std::filesystem::path path;
        size_t size = 0;
    };
    bool split(const std::filesystem::path &code, const std::filesystem::path &table, const std::filesystem::path &out, size_t unitSize,
               std::vector<Unit> &units, std::string &error);
}
