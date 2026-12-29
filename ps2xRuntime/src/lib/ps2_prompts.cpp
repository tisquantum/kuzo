#include "runtime/ps2_prompts.h"
#include "runtime/ps2_disc.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <vector>

namespace ps2x::prompts
{
    namespace
    {
        // Polylines on a grid of 5 columns and 7 rows, points as "xy".
        const char *strokes(char letter)
        {
            switch (letter)
            {
            case 'A': return "06 20 46,14 34";
            case 'B': return "06 00 30 41 42 33 03,33 44 45 36 06";
            case 'C': return "41 30 10 01 05 16 36 45";
            case 'D': return "00 06 26 44 42 20 00";
            case 'E': return "40 00 06 46,03 33";
            case 'F': return "40 00 06,03 33";
            case 'G': return "41 30 10 01 05 16 36 45 43 23";
            case 'H': return "00 06,40 46,03 43";
            case 'I': return "10 30,20 26,16 36";
            case 'J': return "40 45 36 16 05";
            case 'K': return "00 06,40 03 46";
            case 'L': return "00 06 46";
            case 'M': return "06 00 23 40 46";
            case 'N': return "06 00 46 40";
            case 'O': return "10 30 41 45 36 16 05 01 10";
            case 'P': return "06 00 30 41 42 33 03";
            case 'Q': return "10 30 41 45 36 16 05 01 10,24 46";
            case 'R': return "06 00 30 41 42 33 03,23 46";
            case 'S': return "41 30 10 01 02 13 33 44 45 36 16 05";
            case 'T': return "00 40,20 26";
            case 'U': return "00 05 16 36 45 40";
            case 'V': return "00 26 40";
            case 'W': return "00 16 23 36 40";
            case 'X': return "00 46,40 06";
            case 'Y': return "00 23 40,23 26";
            case 'Z': return "00 40 06 46";
            case '0': return "10 30 41 45 36 16 05 01 10,41 05";
            case '1': return "11 20 26,16 36";
            case '2': return "01 10 30 41 42 06 46";
            case '3': return "01 10 30 41 42 33 13,33 44 45 36 16 05";
            case '4': return "36 30 04 44";
            case '5': return "40 00 03 33 44 45 36 06";
            case '6': return "41 30 10 01 05 16 36 45 44 33 03";
            case '7': return "00 40 16";
            case '8': return "13 02 01 10 30 41 42 33 13 04 05 16 36 45 44 33";
            case '9': return "05 16 36 45 41 30 10 01 02 13 43";
            case kSpace: return "03 05 45 43";
            case kShift: return "20 43 33 36 16 13 03 20";
            case kEnter: return "41 44 04,22 04 26";
            case kArrowUp: return "26 20,02 20 42";
            case kArrowDown: return "20 26,04 26 44";
            case kArrowLeft: return "43 03,21 03 25";
            case kArrowRight: return "03 43,21 43 25";
            case kMouseLeft: return "10 30 41 45 36 16 05 01 10,03 43,20 23,11 12";
            case kMouseRight: return "10 30 41 45 36 16 05 01 10,03 43,20 23,31 32";
            case kMouseMiddle: return "10 30 41 45 36 16 05 01 10,20 22";
            default: return "13 33,24 22";
            }
        }

        struct Point
        {
            float x, y;
        };

        float distanceToSegment(Point p, Point a, Point b)
        {
            const float dx = b.x - a.x, dy = b.y - a.y;
            const float length = dx * dx + dy * dy;
            const float t = length > 0.0f ? std::clamp(((p.x - a.x) * dx + (p.y - a.y) * dy) / length, 0.0f, 1.0f) : 0.0f;
            return std::hypot(p.x - a.x - dx * t, p.y - a.y - dy * t);
        }

        struct Colour
        {
            float c[4];
        };

        // The GS swaps index bits 3 and 4 in 256-colour palettes.
        Colour colourOf(const uint8_t *palette, uint8_t index)
        {
            const uint32_t at = (index & ~0x18u) | ((index & 8u) << 1) | ((index & 16u) >> 1);
            const uint8_t *p = palette + at * 4u;
            return {{float(p[0]), float(p[1]), float(p[2]), std::min(255.0f, p[3] * 2.0f)}};
        }

        float chroma(const Colour &colour)
        {
            const auto [low, high] = std::minmax({colour.c[0], colour.c[1], colour.c[2]});
            return (high - low) * colour.c[3] / 255.0f;
        }

        uint8_t nearest(const Colour *colours, const Colour &wanted)
        {
            int best = 0;
            float bestError = 1e30f;
            for (int i = 0; i < 256; ++i)
            {
                float error = 0.0f;
                for (int c = 0; c < 3; ++c)
                {
                    // Colour counts for as much as it is visible.
                    const float d = colours[i].c[c] * colours[i].c[3] / 255.0f - wanted.c[c] * wanted.c[3] / 255.0f;
                    error += d * d;
                }
                const float a = colours[i].c[3] - wanted.c[3];
                error += a * a * 2.0f;
                if (error < bestError)
                {
                    bestError = error;
                    best = i;
                }
            }
            return static_cast<uint8_t>(best);
        }
    }

    void drawCells(uint8_t *pixels, int stride, const uint8_t *palette, const Cell *cells, int count,
                   const char *letters, bool disc)
    {
        Colour colours[256];
        for (int i = 0; i < 256; ++i)
            colours[i] = colourOf(palette, static_cast<uint8_t>(i));
        auto pixel = [&](const Cell &cell, int x, int y) -> uint8_t &
        { return pixels[(cell.y + std::clamp(y, 0, cell.h - 1)) * stride + cell.x + std::clamp(x, 0, cell.w - 1)]; };

        // The empty button: no picture covers the same spot in all four cells.
        const int w = cells[0].w, h = cells[0].h;
        std::vector<uint8_t> empty(static_cast<size_t>(w) * h);
        for (int y = 0; y < h; ++y)
        {
            for (int x = 0; x < w; ++x)
            {
                uint8_t &best = empty[static_cast<size_t>(y) * w + x];
                best = disc ? pixel(cells[0], x, y) : pixel(cells[0], 0, 0);
                for (int i = 1; disc && i < count; ++i)
                {
                    if (chroma(colours[pixel(cells[i], x, y)]) < chroma(colours[best]))
                        best = pixel(cells[i], x, y);
                }
            }
        }
        // The few spots that all four cover take the row's nearest clean pixel.
        for (int y = 3; disc && y < h - 3; ++y)
        {
            for (int x = 3; x < w - 3; ++x)
            {
                uint8_t &spot = empty[static_cast<size_t>(y) * w + x];
                for (int step = 1; step < w && chroma(colours[spot]) > 24.0f; ++step)
                {
                    for (const int from : {x - step, x + step})
                    {
                        if (from >= 3 && from < w - 3 && chroma(colours[empty[static_cast<size_t>(y) * w + from]]) <= 24.0f)
                            spot = empty[static_cast<size_t>(y) * w + from];
                    }
                }
            }
        }

        for (int i = 0; i < count; ++i)
        {
            const Cell &cell = cells[i];
            Colour ink{};
            for (int y = 0; y < cell.h; ++y)
            {
                for (int x = 0; x < cell.w; ++x)
                {
                    const Colour &c = colours[pixel(cell, x, y)];
                    if (chroma(c) > chroma(ink))
                        ink = c;
                }
            }
            std::vector<std::vector<Point>> lines(1);
            for (const char *s = strokes(letters[i]); *s; ++s)
            {
                if (*s == ',')
                    lines.emplace_back();
                else if (*s != ' ')
                {
                    lines.back().push_back({float(s[0] - '0') / 4.0f - 0.5f, float(s[1] - '0') / 6.0f - 0.5f});
                    ++s;
                }
            }
            const float height = cell.h * (disc ? 0.50f : 0.56f);
            const float width = height * 0.78f;
            const float half = std::max(0.62f, cell.h * 0.042f); // of the line
            const float cx = (cell.w - 1) * 0.5f, cy = (cell.h - 1) * 0.5f;
            for (int y = 0; y < cell.h; ++y)
            {
                for (int x = 0; x < cell.w; ++x)
                {
                    float distance = 1e9f;
                    for (const auto &line : lines)
                    {
                        for (size_t n = 1; n < line.size(); ++n)
                            distance = std::min(distance, distanceToSegment({float(x), float(y)},
                                                                            {cx + line[n - 1].x * width, cy + line[n - 1].y * height},
                                                                            {cx + line[n].x * width, cy + line[n].y * height}));
                    }
                    const uint8_t base = empty[static_cast<size_t>(std::min(y, h - 1)) * w + std::min(x, w - 1)];
                    const float cover = std::clamp(half + 0.5f - distance, 0.0f, 1.0f);
                    uint8_t &out = pixel(cell, x, y);
                    if (cover <= 0.02f)
                    {
                        out = base;
                        continue;
                    }
                    const Colour &under = colours[base];
                    Colour wanted;
                    wanted.c[3] = under.c[3] + (ink.c[3] - under.c[3]) * cover;
                    for (int c = 0; c < 3; ++c)
                        wanted.c[c] = under.c[3] < 8.0f ? ink.c[c] : under.c[c] + (ink.c[c] - under.c[c]) * cover;
                    out = nearest(colours, wanted);
                }
            }
        }
    }

    namespace
    {
        struct Picture
        {
            const char *name;
            int width, height;
            int cells;
            Cell cell[4];
            const char *buttons; // which letter each cell shows (0 Square, 1 Cross, 2 Triangle, 3 Circle)
        };
        constexpr Picture kPictures[] = {
            {"FONTS\\FONT8BIT.AT", 256, 256, 4, {{1, 232, 23, 23}, {25, 232, 23, 23}, {49, 232, 23, 23}, {73, 232, 23, 23}}, "0123"},
            {"FONTS\\SHELLS.AT", 256, 128, 4, {{1, 85, 18, 18}, {20, 85, 17, 18}, {38, 85, 18, 18}, {57, 85, 18, 18}}, "0123"},
            {"SPRITE\\ENEMY-S.AT", 32, 32, 1, {{0, 0, 32, 32}}, "0"},
            {"SPRITE\\ENEMY-X.AT", 32, 32, 1, {{0, 0, 32, 32}}, "1"},
            {"SPRITE\\ENEMY-T.AT", 32, 32, 1, {{0, 0, 32, 32}}, "2"},
            {"SPRITE\\ENEMY-O.AT", 32, 32, 1, {{0, 0, 32, 32}}, "3"},
        };
        constexpr size_t kPictureCount = std::size(kPictures);
        constexpr size_t kHeader = 96u; // name, then width, height, bits, 0, picture and palette bytes

        // Whole rows of a picture that hold its cells.
        struct Rows
        {
            std::string letters;
            std::vector<uint8_t> bytes;
        };
        struct Loaded
        {
            uint64_t offset = 0; // of the rows in the WAD
            size_t first = 0;    // of the rows in the picture
            std::vector<uint8_t> pixels, palette;
            std::vector<Rows> versions; // [0] is the game's; every one made stays
        };

        std::mutex g_mutex;
        std::string g_wanted, g_shown;
        bool g_ready = false, g_failed = false;
        Loaded g_loaded[kPictureCount];

        // BARB.WAD: a count, then {name hash, bytes, 0, sectors} for each file.
        // The files follow in that order, each from a new sector.
        // `base` is where the WAD starts in the file (not 0 in a disc image).
        bool readPictures(const std::filesystem::path &path, uint64_t base)
        {
            std::ifstream file(path, std::ios::binary);
            file.seekg(static_cast<std::streamoff>(base));
            uint32_t count = 0;
            if (!file.read(reinterpret_cast<char *>(&count), 4) || count == 0u || count > 20000u)
                return false;
            std::vector<uint32_t> index(static_cast<size_t>(count) * 4u);
            if (!file.read(reinterpret_cast<char *>(index.data()), static_cast<std::streamsize>(index.size() * 4u)))
                return false;
            for (size_t p = 0; p < kPictureCount; ++p)
            {
                const Picture &picture = kPictures[p];
                uint32_t hash = 0;
                for (const char *c = picture.name; *c; ++c)
                    hash = hash * 0x83u + static_cast<uint8_t>(*c);
                uint64_t sector = (4u + count * 16u + 2047u) / 2048u;
                size_t entry = 0;
                while (entry < count && index[entry * 4u] != hash)
                    sector += index[entry++ * 4u + 3u];
                const size_t size = static_cast<size_t>(picture.width) * picture.height;
                if (entry == count || index[entry * 4u + 1u] != kHeader + size + 1024u)
                    return false;
                Loaded &loaded = g_loaded[p];
                loaded.pixels.resize(size);
                loaded.palette.resize(1024u);
                file.seekg(static_cast<std::streamoff>(base + sector * 2048u + kHeader));
                if (!file.read(reinterpret_cast<char *>(loaded.pixels.data()), static_cast<std::streamsize>(size)) ||
                    !file.read(reinterpret_cast<char *>(loaded.palette.data()), 1024))
                    return false;
                loaded.first = static_cast<size_t>(picture.cell[0].y) * picture.width;
                loaded.offset = base + sector * 2048u + kHeader + loaded.first;
                const auto from = loaded.pixels.begin() + static_cast<std::ptrdiff_t>(loaded.first);
                loaded.versions = {{std::string(), {from, from + picture.cell[0].h * picture.width}}};
            }
            return true;
        }

        const Rows &version(size_t p, const std::string &letters)
        {
            Loaded &loaded = g_loaded[p];
            for (const Rows &rows : loaded.versions)
            {
                if (rows.letters == letters)
                    return rows;
            }
            const Picture &picture = kPictures[p];
            char text[4] = {};
            for (int i = 0; i < picture.cells; ++i)
                text[i] = letters[static_cast<size_t>(picture.buttons[i] - '0')];
            std::vector<uint8_t> pixels = loaded.pixels;
            drawCells(pixels.data(), picture.width, loaded.palette.data(), picture.cell, picture.cells, text, picture.cells > 1);
            const auto from = pixels.begin() + static_cast<std::ptrdiff_t>(loaded.first);
            loaded.versions.push_back({letters, {from, from + picture.cell[0].h * picture.width}});
            return loaded.versions.back();
        }

        // The 16 aligned bytes that tell a version apart best.
        size_t keyOf(const std::vector<uint8_t> &bytes)
        {
            size_t best = 0;
            int bestCount = -1;
            for (size_t at = 0; at + 16u <= bytes.size(); at += 16u)
            {
                bool seen[256] = {};
                int distinct = 0;
                for (size_t i = 0; i < 16u; ++i)
                {
                    distinct += !seen[bytes[at + i]];
                    seen[bytes[at + i]] = true;
                }
                if (distinct > bestCount)
                {
                    bestCount = distinct;
                    best = at;
                }
            }
            return best;
        }
    }

    void show(const std::string &letters)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_wanted = letters.size() == 4u ? letters : std::string();
    }

    void onRead(const std::filesystem::path &path, uint64_t offset, uint8_t *data, size_t count)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_failed || !data)
            return;
        if (!g_ready)
        {
            std::string name = path.filename().string();
            std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
            uint64_t base = 0;
            if (ps2x::disc::isOpen())
            {
                const ps2x::disc::File *wad = ps2x::disc::find("BARB.WAD");
                if (!wad)
                    return;
                base = static_cast<uint64_t>(wad->sector) * 2048u;
            }
            else if (name != "BARB.WAD")
            {
                return;
            }
            g_ready = readPictures(path, base);
            g_failed = !g_ready;
            if (g_failed)
            {
                std::fprintf(stderr, "prompts: button pictures not found, left as they are\n");
                return;
            }
        }
        for (size_t p = 0; p < kPictureCount; ++p)
        {
            const uint64_t start = g_loaded[p].offset;
            const uint64_t from = std::max(start, offset);
            const uint64_t to = std::min(start + g_loaded[p].versions[0].bytes.size(), offset + count);
            if (from >= to)
                continue;
            if (std::getenv("PS2X_PAD_LOG"))
                std::fprintf(stderr, "prompts: read %s, bytes %llu-%llu, showing \"%s\"\n", kPictures[p].name,
                             static_cast<unsigned long long>(from - start), static_cast<unsigned long long>(to - start), g_wanted.c_str());
            // The other big files share offsets with the WAD: check the contents.
            const std::vector<uint8_t> &original = g_loaded[p].versions[0].bytes;
            // The wanted letters, not the shown ones: the enemy markers go on to GS
            // memory at once, where update() can't reach them.
            if (!g_wanted.empty() && std::memcmp(data + (from - offset), original.data() + (from - start), to - from) == 0)
                std::memcpy(data + (from - offset), version(p, g_wanted).bytes.data() + (from - start), to - from);
        }
    }

    void update(uint8_t *rdram, size_t size)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_ready || g_wanted == g_shown)
            return;
        const auto begin = std::chrono::steady_clock::now();
        struct Search
        {
            uint64_t key[2];
            size_t at;
            const std::vector<uint8_t> *from;
            const std::vector<uint8_t> *to;
        };
        std::vector<Search> searches;
        for (size_t p = 0; p < kPictureCount; ++p)
        {
            version(p, g_wanted); // may move the others
            const std::vector<uint8_t> &to = version(p, g_wanted).bytes;
            for (const Rows &rows : g_loaded[p].versions)
            {
                if (rows.letters == g_wanted)
                    continue;
                Search search{{}, keyOf(rows.bytes), &rows.bytes, &to};
                std::memcpy(search.key, rows.bytes.data() + search.at, 16u);
                searches.push_back(search);
            }
        }
        int found = 0;
        for (size_t at = 0; at + 16u <= size; at += 16u)
        {
            uint64_t here[2];
            std::memcpy(here, rdram + at, 16u);
            for (const Search &search : searches)
            {
                if (here[0] != search.key[0] || here[1] != search.key[1] || at < search.at)
                    continue;
                uint8_t *start = rdram + at - search.at;
                if (at - search.at + search.from->size() > size || std::memcmp(start, search.from->data(), search.from->size()) != 0)
                    continue;
                std::memcpy(start, search.to->data(), search.to->size());
                ++found;
                break;
            }
        }
        g_shown = g_wanted;
        if (std::getenv("PS2X_PAD_LOG"))
            std::fprintf(stderr, "prompts: showing \"%s\", %d copies in memory changed, %.1f ms\n", g_shown.c_str(), found,
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count());
    }
}
