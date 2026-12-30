// The launcher's updates (ps2_update.cpp), without the network, the Xbox button
// pictures (ps2_prompts.cpp), and ray tracing's way back from the screen to the
// level (ps2_remix.cpp).
#include "MiniTest.h"
#include "runtime/ps2_prompts.h"
#include "runtime/ps2_remix.h"
#include "runtime/ps2_update.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace
{
    namespace fs = std::filesystem;

    std::string readFile(const fs::path &path)
    {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), {}};
    }

    void writeFile(const fs::path &path, const std::string &text)
    {
        fs::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << text;
    }

    std::string answer(const std::string &tag, const std::string &url, const std::string &digest)
    {
        return R"({"url":"https://api.github.com/x","html_url":"https://github.com/tisquantum/kuzo/releases/tag/)" + tag +
               R"(","author":{"login":"a \"b\" \u00e9","id":1},"tag_name":")" + tag + R"(","draft":false,"assets":[)" +
               R"({"name":"kuzo-linux-x64.tar.xz","size":5,"digest":null,"browser_download_url":"https://github.com/tisquantum/kuzo/releases/download/l"},)" +
               R"({"name":"kuzo-windows-x64.zip","uploader":{"name":"not this"},"size":78037813,"digest":")" + digest +
               R"(","browser_download_url":")" + url + R"("}],"body":"* one\n* {two}, [three]"} )";
    }
}

void register_ps2_update_tests()
{
    MiniTest::Case("Update", [](TestCase &tc)
                   {
        using namespace ps2x::update;
        const std::string good = "https://github.com/tisquantum/kuzo/releases/download/v0.2.4/kuzo.zip";
        const std::string sum = "sha256:" + std::string(64, 'a');

        tc.Run("versions compare by number", [](TestCase &t)
               {
            t.IsTrue(newer("0.2.10", "0.2.9"), "10 is after 9");
            t.IsTrue(newer("v1.0.0", "0.9.9"), "a tag's v doesn't matter");
            t.IsFalse(newer("0.2.3", "0.2.3"), "the same");
            t.IsFalse(newer("0.2.2", "0.2.3"), "older");
            t.IsFalse(newer("0.3", "0.2.3"), "not a full version");
            t.IsFalse(newer("0.3.0-beta", "0.2.3"), "not a release version");
            t.IsFalse(newer("0.3.0", "release-check"), "a build without a version"); });

        tc.Run("a release's file for this system is found", [=](TestCase &t)
               {
            Release release;
            t.IsTrue(parseRelease(answer("v0.2.4", good, sum), "-windows-x64.zip", release), "read");
            t.Equals(release.version, std::string("0.2.4"), "version");
            t.Equals(release.url, good, "address");
            t.Equals(release.size, uint64_t(78037813), "size");
            t.Equals(release.sha256, std::string(64, 'a'), "checksum"); });

        tc.Run("answers that can't be trusted are refused", [=](TestCase &t)
               {
            Release release;
            t.IsFalse(parseRelease(answer("v0.2.4", good, ""), "-windows-x64.zip", release), "no checksum");
            t.IsFalse(parseRelease(answer("v0.2.4", good, sum), "-linux-x64.tar.xz", release), "a null checksum");
            t.IsFalse(parseRelease(answer("v0.2.4", "https://example.com/kuzo.zip", sum), "-windows-x64.zip", release), "a file from elsewhere");
            t.IsFalse(parseRelease(answer("nightly", good, sum), "-windows-x64.zip", release), "not a version");
            const std::string whole = answer("v0.2.4", good, sum);
            t.IsFalse(parseRelease(whole.substr(0, whole.size() - 20u), "-windows-x64.zip", release), "cut off");
            t.IsFalse(parseRelease("", "-windows-x64.zip", release), "nothing");
            t.IsFalse(parseRelease(std::string(100000, '['), "-windows-x64.zip", release), "nested too deep"); });

        const fs::path dir = fs::temp_directory_path() / "kuzo_update_test";
        fs::remove_all(dir);

        tc.Run("sha256", [=](TestCase &t)
               {
            writeFile(dir / "abc", "abc");
            t.Equals(sha256(dir / "abc"), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "abc");
            writeFile(dir / "none", "");
            t.Equals(sha256(dir / "none"), std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"), "an empty file");
            writeFile(dir / "a", std::string(1000000, 'a'));
            t.Equals(sha256(dir / "a"), std::string("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"), "a million a"); });

        tc.Run("new files take the old ones' place, the player's stay", [=](TestCase &t)
               {
            writeFile(dir / "to/kuzo.exe", "old");
            writeFile(dir / "to/kit/gone.h", "old");
            writeFile(dir / "to/saves/mc0", "mine");
            writeFile(dir / "from/kuzo.exe", "new");
            writeFile(dir / "from/kit/config.toml", "new");
            std::string error;
            t.IsTrue(replaceFiles(dir / "from", dir / "to", error), "replaced: " + error);
            t.Equals(readFile(dir / "to/kuzo.exe"), std::string("new"), "the program");
            t.Equals(readFile(dir / "to/kit/config.toml"), std::string("new"), "the kit");
            t.IsFalse(fs::exists(dir / "to/kit/gone.h"), "a folder is replaced whole");
            t.Equals(readFile(dir / "to/saves/mc0"), std::string("mine"), "saves");
            t.Equals(readFile(dir / "to/kuzo.exe.kuzo-old"), std::string("old"), "the old program waits to be cleared"); });

#if defined(_WIN32)
        tc.Run("a file that can't be replaced brings all the old ones back", [=](TestCase &t)
               {
            fs::remove_all(dir / "from");
            fs::remove_all(dir / "to");
            for (const char *name : {"a.dll", "m.dll", "z.dll"})
            {
                writeFile(dir / "to" / name, "old");
                writeFile(dir / "from" / name, "new");
            }
            std::ifstream held(dir / "to/m.dll"); // open files can't be renamed
            std::string error;
            t.IsFalse(replaceFiles(dir / "from", dir / "to", error), "refused");
            held.close();
            for (const char *name : {"a.dll", "m.dll", "z.dll"})
                t.Equals(readFile(dir / "to" / name), std::string("old"), name);
            t.IsFalse(error.empty(), "says so"); });
#endif
        fs::remove_all(dir); });

    MiniTest::Case("Prompts", [](TestCase &tc)
                   {
        tc.Run("Xbox buttons get their own colours and leave the rest alone", [](TestCase &t)
               {
            // A 32x16 picture: two 16x16 buttons in palette entries 2 and 3
            // over 1, and a pixel of other text in entry 4.
            std::vector<uint8_t> pixels(64u * 16u, 1), palette(1024u);
            auto entry = [&](int i) { return palette.data() + ((i & ~0x18) | ((i & 8) << 1) | ((i & 16) >> 1)) * 4; };
            for (int i = 0; i < 256; ++i)
                entry(i)[3] = 128;
            for (int c = 0; c < 3; ++c)
                entry(1)[c] = 40;
            entry(2)[0] = 250; // red and blue symbols
            entry(3)[2] = 250;
            entry(4)[1] = 200;
            for (int i = 4; i < 12; ++i)
            {
                pixels[static_cast<size_t>(i) * 64u + 7u] = 2;
                pixels[7u * 64u + 16u + static_cast<size_t>(i)] = 3;
            }
            pixels[40] = 4;
            const ps2x::prompts::Cell cells[] = {{0, 0, 16, 16}, {16, 0, 16, 16}};
            ps2x::prompts::drawXboxCells(pixels.data(), 64, 16, palette.data(), cells, 2, "AB", true);
            auto strongest = [&](int from)
            {
                std::vector<int> best(3);
                for (int y = 0; y < 16; ++y)
                {
                    for (int x = from; x < from + 16; ++x)
                    {
                        const uint8_t *p = entry(pixels[static_cast<size_t>(y) * 64u + static_cast<size_t>(x)]);
                        if (p[0] + p[1] + p[2] > best[0] + best[1] + best[2])
                            best = {p[0], p[1], p[2]};
                    }
                }
                return best;
            };
            const std::vector<int> a = strongest(0), b = strongest(16);
            t.IsTrue(a[1] > 150 && a[1] > a[0] + 50 && a[1] > a[2] + 50, "A is green");
            t.IsTrue(b[0] > 200 && b[0] > b[1] + 100 && b[0] > b[2] + 100, "B is red");
            t.Equals(static_cast<int>(pixels[40]), 4, "other pixels stay");
            t.Equals(static_cast<int>(entry(4)[1]), 200, "and their colours");
            t.Equals(static_cast<int>(entry(1)[0]), 40, "and the button's"); }); });

    MiniTest::Case("Remix", [](TestCase &tc)
                   {
        tc.Run("a point on the screen goes back to where it was", [](TestCase &t)
               {
            ps2x::remix::Camera camera;
            camera.scale[0] = 400.0f;
            camera.scale[1] = -350.0f;
            camera.centre[0] = camera.centre[1] = 2048.0f;
            camera.nearest = 0.1f;
            camera.farthest = 500.0f;
            // Depth 16000000 at the near end and 1000 at the far one.
            camera.depthC = (1000.0f * 500.0f - 16000000.0f * 0.1f) / 499.9f;
            camera.depthD = 500.0f * 0.1f * (16000000.0f - 1000.0f) / 499.9f;
            // Looking along +x, at (10, 20, 30).
            const float matrix[16] = {0, 0, -1, 0, 0, 1, 0, 0, 1, 0, 0, 0, 10, 20, 30, 1};
            std::copy(matrix, matrix + 16, camera.toWorld);
            const float x = 2048.0f + 400.0f * 3.0f / 25.0f, y = 2048.0f - 350.0f * 2.0f / 25.0f;
            float world[3];
            const float distance = ps2x::remix::distanceOf(camera, camera.depthC + camera.depthD / 25.0f);
            t.IsTrue(std::fabs(distance - 25.0f) < 0.01f, "distance from the depth");
            ps2x::remix::unproject(camera, x, y, distance, world);
            t.IsTrue(std::fabs(world[0] - 35.0f) < 0.01f && std::fabs(world[1] - 22.0f) < 0.01f && std::fabs(world[2] - 27.0f) < 0.01f, "in the level");
            t.Equals(ps2x::remix::distanceOf(camera, 0.0f), 0.0f, "no depth of this camera"); }); });
}
