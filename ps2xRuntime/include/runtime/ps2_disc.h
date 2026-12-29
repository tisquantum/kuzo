#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

// The player's disc image (.iso, 2048-byte sectors), read in place: the game
// gets the files' real sectors, so nothing big is unpacked. (ps2_disc.cpp)
namespace ps2x::disc
{
    struct File
    {
        std::string path; // upper case, '/' between folders, no ";1"
        uint32_t sector = 0;
        uint32_t size = 0;
    };

    // Reads the image's directory. False, with a line for the player in
    // `error`, when it is not a readable image.
    bool open(const std::filesystem::path &image, std::string &error);
    void close();
    bool isOpen();
    const std::filesystem::path &image();
    const std::vector<File> &files();

    // Any case, either slash, with or without ";1". Null when not on the disc.
    const File *find(std::string_view path);
    // Writes one file of the disc to `target` (folders are made).
    bool extract(const File &file, const std::filesystem::path &target);
}
