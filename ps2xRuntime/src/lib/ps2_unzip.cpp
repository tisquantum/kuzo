// Unpacks the launcher's downloads on Windows: zip files with stored or
// deflated contents, up to 4 GB. (ps2_update.h)
#include "runtime/ps2_update.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace ps2x::update
{
    namespace
    {
        namespace fs = std::filesystem;

        constexpr uint64_t kMaxFile = 1'000'000'000u;  // one file, unpacked
        constexpr uint64_t kMaxTotal = 4'000'000'000u; // all of them

        uint32_t get16(const uint8_t *p) { return static_cast<uint32_t>(p[0] | (p[1] << 8)); }
        uint32_t get32(const uint8_t *p) { return get16(p) | (get16(p + 2) << 16); }

        uint32_t crc32(const std::vector<uint8_t> &data)
        {
            static const std::array<uint32_t, 256> table = []
            {
                std::array<uint32_t, 256> t{};
                for (uint32_t i = 0; i < 256u; ++i)
                {
                    uint32_t v = i;
                    for (int bit = 0; bit < 8; ++bit)
                        v = (v >> 1) ^ ((v & 1u) ? 0xEDB88320u : 0u);
                    t[i] = v;
                }
                return t;
            }();
            uint32_t sum = 0xFFFFFFFFu;
            for (const uint8_t byte : data)
                sum = table[(sum ^ byte) & 0xFFu] ^ (sum >> 8);
            return ~sum;
        }

        // Deflate (RFC 1951) into a buffer of the size that the zip promises.
        class Inflate
        {
        public:
            Inflate(const std::vector<uint8_t> &in, std::vector<uint8_t> &out) : m_in(in), m_out(out) {}

            bool run()
            {
                for (bool last = false; !last;)
                {
                    last = bits(1) != 0;
                    const uint32_t kind = bits(2);
                    if (!(kind == 0 ? stored() : kind == 1 ? fixed() : kind == 2 && dynamic()) || m_bad)
                        return false;
                }
                return m_made == m_out.size();
            }

        private:
            // A code of up to 15 bits is looked up whole: symbol << 4 | length.
            struct Codes
            {
                std::vector<uint16_t> table;
                int longest = 0;
            };

            void fill()
            {
                while (m_held <= 56)
                {
                    // Past the end come zeros; using them is what is an error.
                    m_bits |= static_cast<uint64_t>(m_at < m_in.size() ? m_in[m_at] : 0u) << m_held;
                    ++m_at;
                    m_held += 8;
                }
            }
            void drop(int count)
            {
                m_bits >>= count;
                m_held -= count;
                if (m_at - static_cast<size_t>(m_held / 8) > m_in.size())
                    m_bad = true;
            }
            uint32_t bits(int count)
            {
                if (count == 0)
                    return 0;
                fill();
                const uint32_t value = static_cast<uint32_t>(m_bits & ((1ull << count) - 1u));
                drop(count);
                return value;
            }

            static bool build(const uint8_t *lengths, size_t count, Codes &codes)
            {
                uint32_t used[16] = {}, next[16] = {};
                codes.longest = 0;
                for (size_t i = 0; i < count; ++i)
                {
                    ++used[lengths[i]];
                    codes.longest = lengths[i] > codes.longest ? lengths[i] : codes.longest;
                }
                used[0] = 0;
                uint32_t code = 0;
                for (int length = 1; length < 16; ++length)
                {
                    code = (code + used[length - 1]) << 1;
                    next[length] = code;
                    if (code + used[length] > (1u << length))
                        return false;
                }
                // Codes that no symbol has stay 0, which is an error when met.
                codes.table.assign(size_t(1) << codes.longest, 0);
                for (size_t i = 0; i < count; ++i)
                {
                    const int length = lengths[i];
                    if (length == 0)
                        continue;
                    uint32_t turned = 0;
                    for (uint32_t v = next[length]++, bit = 0; bit < static_cast<uint32_t>(length); ++bit, v >>= 1)
                        turned = (turned << 1) | (v & 1u);
                    for (size_t at = turned; at < codes.table.size(); at += size_t(1) << length)
                        codes.table[at] = static_cast<uint16_t>((i << 4) | static_cast<size_t>(length));
                }
                return true;
            }

            int symbol(const Codes &codes)
            {
                fill();
                const uint16_t found = codes.table[m_bits & (codes.table.size() - 1u)];
                if (found == 0)
                {
                    m_bad = true;
                    return -1;
                }
                drop(found & 15);
                return found >> 4;
            }

            bool stored()
            {
                drop(m_held % 8);
                const uint32_t size = bits(16), check = bits(16);
                if (m_bad || size != (~check & 0xFFFFu))
                    return false;
                m_at -= static_cast<size_t>(m_held / 8);
                m_bits = 0;
                m_held = 0;
                if (size > m_in.size() - m_at || size > m_out.size() - m_made)
                    return false;
                if (size != 0)
                    std::memcpy(m_out.data() + m_made, m_in.data() + m_at, size);
                m_at += size;
                m_made += size;
                return true;
            }

            bool fixed()
            {
                uint8_t lengths[288], far[30];
                for (int i = 0; i < 288; ++i)
                    lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
                std::memset(far, 5, sizeof(far));
                Codes symbols, distances;
                return build(lengths, 288, symbols) && build(far, 30, distances) && block(symbols, distances);
            }

            bool dynamic()
            {
                static constexpr uint8_t kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
                const uint32_t near = bits(5) + 257u, far = bits(5) + 1u, count = bits(4) + 4u;
                if (near > 286u || far > 30u)
                    return false;
                uint8_t lengths[320] = {};
                for (uint32_t i = 0; i < count; ++i)
                    lengths[kOrder[i]] = static_cast<uint8_t>(bits(3));
                Codes codes;
                if (!build(lengths, 19, codes))
                    return false;
                std::memset(lengths, 0, sizeof(lengths));
                for (uint32_t i = 0; i < near + far;)
                {
                    const int code = symbol(codes);
                    if (m_bad)
                        return false;
                    if (code < 16)
                    {
                        lengths[i++] = static_cast<uint8_t>(code);
                        continue;
                    }
                    if (code == 16 && i == 0)
                        return false;
                    const uint8_t value = code == 16 ? lengths[i - 1] : uint8_t(0);
                    const uint32_t times = code == 16 ? 3u + bits(2) : code == 17 ? 3u + bits(3) : 11u + bits(7);
                    if (i + times > near + far)
                        return false;
                    std::memset(lengths + i, value, times);
                    i += times;
                }
                Codes symbols, distances;
                return build(lengths, near, symbols) && build(lengths + near, far, distances) && block(symbols, distances);
            }

            bool block(const Codes &symbols, const Codes &distances)
            {
                static constexpr uint16_t kLength[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                                         35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
                static constexpr uint8_t kLengthBits[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
                static constexpr uint16_t kFar[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769,
                                                      1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
                for (;;)
                {
                    const int code = symbol(symbols);
                    if (m_bad)
                        return false;
                    if (code == 256)
                        return true;
                    if (code < 256)
                    {
                        if (m_made == m_out.size())
                            return false;
                        m_out[m_made++] = static_cast<uint8_t>(code);
                        continue;
                    }
                    if (code > 285)
                        return false;
                    const size_t length = kLength[code - 257] + bits(kLengthBits[code - 257]);
                    const int away = symbol(distances);
                    if (m_bad || away > 29)
                        return false;
                    const size_t back = kFar[away] + bits(away < 4 ? 0 : away / 2 - 1);
                    if (m_bad || back > m_made || length > m_out.size() - m_made)
                        return false;
                    // Byte by byte: the two may overlap, which repeats them.
                    for (size_t i = 0; i < length; ++i, ++m_made)
                        m_out[m_made] = m_out[m_made - back];
                }
            }

            const std::vector<uint8_t> &m_in;
            std::vector<uint8_t> &m_out;
            size_t m_at = 0, m_made = 0;
            uint64_t m_bits = 0;
            int m_held = 0;
            bool m_bad = false;
        };

        // Only names that stay inside the folder.
        bool safeName(const std::string &name)
        {
            if (name.empty() || name.front() == '/' || name.find_first_of(std::string("\\:\0", 3)) != std::string::npos)
                return false;
            for (size_t start = 0; start <= name.size();)
            {
                const size_t end = std::min(name.find('/', start), name.size());
                if (name.compare(start, end - start, "..") == 0)
                    return false;
                start = end + 1u;
            }
            return true;
        }

        bool read(std::ifstream &in, uint64_t at, std::vector<uint8_t> &data)
        {
            in.seekg(static_cast<std::streamoff>(at));
            return data.empty() || static_cast<bool>(in.read(reinterpret_cast<char *>(data.data()), static_cast<std::streamsize>(data.size())));
        }
    }

    bool unzip(const std::filesystem::path &file, const std::filesystem::path &folder)
    {
        std::error_code error;
        const uint64_t size = fs::file_size(file, error);
        std::ifstream in(file, std::ios::binary);
        if (error || !in || size < 22u)
            return false;

        // The list of files is at the end, before a comment of up to 64 KB.
        std::vector<uint8_t> tail(static_cast<size_t>(std::min<uint64_t>(size, 22u + 65535u)));
        if (!read(in, size - tail.size(), tail))
            return false;
        size_t end = tail.size() - 22u;
        while (get32(tail.data() + end) != 0x06054B50u)
        {
            if (end-- == 0)
                return false;
        }
        const uint32_t count = get16(tail.data() + end + 10), listSize = get32(tail.data() + end + 12), listAt = get32(tail.data() + end + 16);
        if (count == 0xFFFFu || uint64_t(listAt) + listSize > size) // also the 64-bit kind
            return false;
        std::vector<uint8_t> list(listSize);
        if (!read(in, listAt, list))
            return false;

        uint64_t total = 0;
        size_t at = 0;
        for (uint32_t i = 0; i < count; ++i)
        {
            if (list.size() - at < 46u || get32(list.data() + at) != 0x02014B50u)
                return false;
            const uint8_t *const entry = list.data() + at;
            const uint32_t flags = get16(entry + 8), method = get16(entry + 10), sum = get32(entry + 16);
            const uint32_t packedSize = get32(entry + 20), fullSize = get32(entry + 24), headerAt = get32(entry + 42);
            const size_t nameSize = get16(entry + 28), whole = 46u + nameSize + get16(entry + 30) + get16(entry + 32);
            if (list.size() - at < whole)
                return false;
            const std::string name(reinterpret_cast<const char *>(entry + 46), nameSize);
            at += whole;
            total += fullSize;
            if (!safeName(name) || (flags & 1u) || fullSize > kMaxFile || total > kMaxTotal)
                return false;
            const fs::path target = folder / fs::path(std::u8string(name.begin(), name.end()));
            if (name.back() == '/')
            {
                fs::create_directories(target, error);
                if (error)
                    return false;
                continue;
            }

            std::vector<uint8_t> header(30);
            if (uint64_t(headerAt) + header.size() > size || !read(in, headerAt, header) || get32(header.data()) != 0x04034B50u)
                return false;
            const uint64_t dataAt = uint64_t(headerAt) + 30u + get16(header.data() + 26) + get16(header.data() + 28);
            if (dataAt + packedSize > size)
                return false;
            std::vector<uint8_t> packed(packedSize), data;
            if (!read(in, dataAt, packed))
                return false;
            if (method == 0 && packedSize == fullSize)
                data = std::move(packed);
            else if (method == 8)
            {
                data.resize(fullSize);
                if (!Inflate(packed, data).run())
                    return false;
            }
            else
                return false;
            if (crc32(data) != sum)
                return false;

            fs::create_directories(target.parent_path(), error);
            std::ofstream out(target, std::ios::binary | std::ios::trunc);
            if (!data.empty())
                out.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
            out.close();
            if (!out)
                return false;
        }
        return true;
    }
}
