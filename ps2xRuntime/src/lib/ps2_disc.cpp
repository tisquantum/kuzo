#include "runtime/ps2_disc.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>

namespace ps2x::disc
{
    namespace
    {
        constexpr uint32_t kSector = 2048u;

        std::filesystem::path g_image;
        std::vector<File> g_files; // set once before the game starts, then only read

        uint32_t le32(const uint8_t *at)
        {
            uint32_t value;
            std::memcpy(&value, at, 4);
            return value;
        }

        std::string normalized(std::string_view path)
        {
            std::string out(path.substr(0, path.find(';')));
            for (char &c : out)
                c = c == '\\' ? '/' : static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            out.erase(0, std::min(out.find_first_not_of('/'), out.size()));
            return out;
        }

        bool readDirectory(std::ifstream &in, uint64_t imageSize, uint32_t sector, uint32_t size, const std::string &prefix,
                           int depth, std::vector<File> &files)
        {
            if (depth > 8 || size > 4u * 1024u * 1024u || static_cast<uint64_t>(sector) * kSector + size > imageSize)
                return false;
            std::vector<uint8_t> bytes(size);
            in.clear();
            in.seekg(static_cast<std::streamoff>(sector) * kSector);
            if (!in.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(size)))
                return false;
            for (size_t at = 0; at + 34u <= size;)
            {
                const size_t length = bytes[at];
                if (length == 0u) // records do not cross sectors
                {
                    at = (at / kSector + 1u) * kSector;
                    continue;
                }
                const size_t nameLength = bytes[at + 32u];
                if (length < 34u || at + length > size || 33u + nameLength > length)
                    return false;
                const char *name = reinterpret_cast<const char *>(&bytes[at + 33u]);
                if (nameLength > 1u || static_cast<uint8_t>(name[0]) > 1u) // not "." or ".."
                {
                    File file{prefix + normalized({name, nameLength}), le32(&bytes[at + 2u]), le32(&bytes[at + 10u])};
                    if (bytes[at + 25u] & 2u)
                    {
                        if (!readDirectory(in, imageSize, file.sector, file.size, file.path + "/", depth + 1, files))
                            return false;
                    }
                    else
                    {
                        files.push_back(std::move(file));
                    }
                }
                at += length;
            }
            return true;
        }
    }

    bool open(const std::filesystem::path &image, std::string &error)
    {
        std::error_code code;
        const uint64_t size = std::filesystem::file_size(image, code);
        std::ifstream in(image, std::ios::binary);
        if (code || !in)
        {
            error = "The disc image can't be opened. Was it moved or renamed?";
            return false;
        }
        uint8_t volume[kSector] = {};
        in.seekg(16 * kSector);
        if (!in.read(reinterpret_cast<char *>(volume), kSector) || std::memcmp(volume + 1, "CD001", 5) != 0)
        {
            error = "This isn't a PlayStation 2 disc image. Pick the .iso file of your disc.";
            return false;
        }
        std::vector<File> files;
        if (!readDirectory(in, size, le32(volume + 158), le32(volume + 166), "", 0, files))
        {
            error = "The disc image is damaged or incomplete.";
            return false;
        }
        for (const File &file : files)
        {
            if (static_cast<uint64_t>(file.sector) * kSector + file.size > size)
            {
                error = "The disc image is cut off: " + file.path + " is not all there. Copy your disc again.";
                return false;
            }
        }
        g_image = image;
        g_files = std::move(files);
        return true;
    }

    void close() { g_files.clear(); }
    bool isOpen() { return !g_files.empty(); }
    const std::filesystem::path &image() { return g_image; }
    const std::vector<File> &files() { return g_files; }

    const File *find(std::string_view path)
    {
        const std::string wanted = normalized(path);
        const auto it = std::find_if(g_files.begin(), g_files.end(), [&](const File &file) { return file.path == wanted; });
        return it == g_files.end() ? nullptr : &*it;
    }

    bool extract(const File &file, const std::filesystem::path &target)
    {
        std::vector<char> bytes(file.size);
        std::ifstream in(g_image, std::ios::binary);
        in.seekg(static_cast<std::streamoff>(file.sector) * kSector);
        if (!in.read(bytes.data(), static_cast<std::streamsize>(bytes.size())))
            return false;
        std::error_code code;
        std::filesystem::create_directories(target.parent_path(), code);
        std::ofstream out(target, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        return static_cast<bool>(out.flush());
    }
}
