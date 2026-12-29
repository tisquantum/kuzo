#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

// Mark of Kri's button pictures, redrawn for the device in use: the four
// letters over enemies (sprite/enemy-*.at) and the four cells in the two menu
// fonts (font8bit.at, shellS.at). Files are changed as they are read from
// BARB.WAD, copies already in guest memory when the device changes. Only pixel
// indices change; each picture keeps its palette, so also its button's colour,
// which the game repeats in its enemy markers. (ps2_prompts.cpp)
namespace ps2x::prompts
{
    // One character per button in the order Square, Cross, Triangle, Circle:
    // A-Z, 0-9 or one of the symbols below. Empty shows the game's pictures.
    constexpr char kSpace = '_';
    constexpr char kShift = '!';
    constexpr char kEnter = '~';
    constexpr char kArrowUp = '^', kArrowDown = 'v', kArrowLeft = '<', kArrowRight = '>';
    constexpr char kMouseLeft = '(', kMouseRight = ')', kMouseMiddle = '|';
    constexpr char kOther = '*';

    void show(const std::string &letters);

    // A finished read of `count` bytes at `offset` of a disc file.
    void onRead(const std::filesystem::path &path, uint64_t offset, uint8_t *data, size_t count);
    // Once a frame on the game thread.
    void update(uint8_t *rdram, size_t size);

    // Draws a letter into one cell of an 8-bit picture (for checks as well).
    struct Cell
    {
        int x, y, w, h;
    };
    void drawCells(uint8_t *pixels, int stride, const uint8_t *palette, const Cell *cells, int count,
                   const char *letters, bool disc);
}
