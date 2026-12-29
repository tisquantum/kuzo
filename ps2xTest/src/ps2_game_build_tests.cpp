// The cutting of the recompiler's output into units (ps2_game_build.cpp).
#include "MiniTest.h"
#include "runtime/ps2_game_build.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace
{
    std::string readFile(const std::filesystem::path &path)
    {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), {}};
    }

    std::string function(const std::string &name, const std::string &body)
    {
        return "// Function: " + name + "\n// Address: 0x1 - 0x2\nvoid " + name + "(uint8_t* rdram, R5900Context* ctx, PS2Runtime *runtime) {\n"
               "#ifdef PS2_FUNCTION_LOG_TRACKER\n    PS_LOG_ENTRY(\"" + name + "\");\n#endif\n" + body + "}\n\n\n";
    }

    int count(const std::string &text, const std::string &part)
    {
        int n = 0;
        for (size_t at = text.find(part); at != std::string::npos; at = text.find(part, at + 1u))
            ++n;
        return n;
    }
}

void register_ps2_game_build_tests()
{
    MiniTest::Case("GameBuild", [](TestCase &tc)
                   {
        const std::filesystem::path dir = std::filesystem::temp_directory_path() / "kuzo_split_test";
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        std::ofstream(dir / "code.txt", std::ios::binary)
            << "#include <stdexcept>\n#ifdef _DEBUG\n#include \"ps2_log.h\"\n#endif\n\n"
            << function("first_0x100", "    // a comment\r\n    second_0x200(rdram, ctx, runtime); return;\n    #ifdef PS2X_STRICT_RETURN_DIAGNOSTICS\n    a();\n    #else\n    b();\n    #endif\n")
            << function("second_0x200", "    ps2_stubs::sceFoo(rdram, ctx, runtime);\n");
        std::ofstream(dir / "table.txt", std::ios::binary)
            << "PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[12u] = {};\n"
            << "        g_ps2RecompiledFunctionTable[0] = first_0x100; // 0x100\n"
            << "        g_ps2RecompiledFunctionTable[2] = first_0x100; // 0x108\n"
            << "        g_ps2RecompiledFunctionTable[64] = second_0x200; // 0x200\n";

        tc.Run("Units hold every function and declare what they call", [dir](TestCase &t)
        {
            std::vector<ps2x::build::Unit> units;
            std::string error;
            t.IsTrue(ps2x::build::split(dir / "code.txt", dir / "table.txt", dir, 1u, units, error), "split");
            t.Equals(units.size(), size_t{3}, "one unit for each function, and the table");
            if (units.size() != 3u)
                return;
            const std::string first = readFile(units[0].path), second = readFile(units[1].path), table = readFile(units[2].path);
            t.IsTrue(first.rfind("#include \"kuzo_game.h\"\n", 0) == 0, "starts with the kit's header");
            t.IsTrue(count(first, "KUZO_GAME_FUNCTION(first_0x100)") == 1 && count(first, "KUZO_GAME_FUNCTION(second_0x200)") == 1, "declarations");
            t.IsTrue(count(first, "void first_0x100(uint8_t") == 1 && count(first, "void second") == 0, "its own function only");
            t.IsTrue(count(first, "comment") == 0 && count(first, "PS_LOG_ENTRY") == 0 && count(first, "ps2_log") == 0, "comments and logging gone");
            t.IsTrue(count(first, "#else") == 1 && count(first, "#endif") == 1, "other conditions kept");
            t.IsTrue(count(second, "KUZO_GAME_FUNCTION(") == 1 && count(second, "ps2_stubs::sceFoo(") == 1, "calls into the runtime aren't declared");
            t.IsTrue(count(table, "{0x100u,first_0x100}") == 1 && count(table, "{0x108u,first_0x100}") == 1 && count(table, "{0x200u,second_0x200}") == 1, "table entries");
            t.IsTrue(count(table, "g_kuzoEntryCount = 3u") == 1, "table size");
        });

        tc.Run("Small functions share a unit; no code is an error", [dir](TestCase &t)
        {
            std::vector<ps2x::build::Unit> units;
            std::string error;
            t.IsTrue(ps2x::build::split(dir / "code.txt", dir / "table.txt", dir, 1u << 20, units, error), "split");
            t.Equals(units.size(), size_t{2}, "one unit and the table");
            t.IsFalse(ps2x::build::split(dir / "none.txt", dir / "table.txt", dir, 1u, units, error), "missing file");
            t.IsFalse(error.empty(), "says why");
        }); });
}
