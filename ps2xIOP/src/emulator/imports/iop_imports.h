#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "../core/iop_memory.h"

namespace ps2x::iop::detail
{
    class IopMemory;

    struct IopImportCall
    {
        std::string library;
        uint16_t ordinal = 0;
        uint16_t version = 0;
    };

    class IopImportRegistry
    {
    public:
        explicit IopImportRegistry(IopMemory &memory) noexcept;

        void reset();
        // The import a stub at pc stands for. Asked for every instruction, so
        // it is found once per stub and checked against memory after that.
        [[nodiscard]] const IopImportCall *decode(uint32_t pc)
        {
            return m_memory.read32(pc) == 0x03E00008u ? decodeStub(pc) : nullptr;
        }
        [[nodiscard]] bool registerExportTable(uint32_t address);
        [[nodiscard]] bool releaseExportTable(uint32_t address);
        [[nodiscard]] uint32_t findTable(std::string_view library, std::optional<uint16_t> version = std::nullopt) const;
        [[nodiscard]] uint32_t resolve(std::string_view library, uint16_t ordinal, std::optional<uint16_t> version = std::nullopt) const;
        [[nodiscard]] int32_t setRebootTimeLibraryHandlingMode(uint32_t address, uint32_t mode);
        void eraseRange(uint32_t base, uint32_t size);

    private:
        struct KnownStub
        {
            uint32_t table = 0;
            uint32_t delay = 0;
            uint32_t words[3]{}; // version and name in the table
            IopImportCall call;
        };
        [[nodiscard]] const IopImportCall *decodeStub(uint32_t pc);
        [[nodiscard]] std::optional<IopImportCall> search(uint32_t pc, uint32_t &tableAddress) const;

        std::unordered_map<uint32_t, KnownStub> m_stubs;

        struct ExportLibrary
        {
            uint32_t tableAddress = 0;
            uint16_t version = 0;
            std::string name;
            std::vector<uint32_t> functions;
        };

        [[nodiscard]] const ExportLibrary *findLibrary(std::string_view name, std::optional<uint16_t> version) const;

        IopMemory &m_memory;
        std::map<uint32_t, ExportLibrary> m_libraries;
    };
}
