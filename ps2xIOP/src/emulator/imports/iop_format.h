#pragma once

#include "../core/iop_cpu.h"
#include "../core/iop_memory.h"

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace ps2x::iop::detail
{
    // The arguments of a variadic call: registers a0..a3, then the stack.
    class IopCallArguments
    {
    public:
        IopCallArguments(const IopMemory &memory, const IopCpuState &cpu, uint32_t first)
            : m_memory(memory), m_cpu(&cpu), m_index(first) {}
        // A va_list: the values follow each other in memory.
        IopCallArguments(const IopMemory &memory, uint32_t list)
            : m_memory(memory), m_list(list) {}

        uint32_t next()
        {
            const uint32_t index = m_index++;
            if (m_cpu == nullptr)
                return m_memory.read32(m_list + index * 4u);
            return index < 4u ? m_cpu->gpr[4u + index] : m_memory.read32(m_cpu->gpr[29] + index * 4u);
        }

    private:
        const IopMemory &m_memory;
        const IopCpuState *m_cpu = nullptr;
        uint32_t m_list = 0u;
        uint32_t m_index = 0u;
    };

    inline std::string iopFormat(const IopMemory &memory, uint32_t formatAddress, IopCallArguments arguments)
    {
        const std::string format = memory.readString(formatAddress, 4096u);
        std::string out;
        for (size_t i = 0; i < format.size(); ++i)
        {
            if (format[i] != '%')
            {
                out += format[i];
                continue;
            }
            std::string spec = "%";
            for (++i; i < format.size(); ++i)
            {
                const char c = format[i];
                if (c == '*')
                    spec += std::to_string(static_cast<int32_t>(arguments.next()));
                else if (std::string_view("-+ #0123456789.").find(c) != std::string_view::npos)
                    spec += c;
                else if (c != 'l' && c != 'h') // every integer is 32 bits here
                    break;
            }
            if (i >= format.size())
                break;
            const char kind = format[i];
            char text[512];
            switch (kind)
            {
            case 'd':
            case 'i':
            case 'u':
            case 'x':
            case 'X':
            case 'o':
            case 'c':
                std::snprintf(text, sizeof(text), (spec + kind).c_str(), arguments.next());
                out += text;
                break;
            case 'p':
                std::snprintf(text, sizeof(text), "%08x", arguments.next());
                out += text;
                break;
            case 's':
            {
                const uint32_t address = arguments.next();
                const std::string value = address != 0u ? memory.readString(address, 256u) : "(null)";
                std::snprintf(text, sizeof(text), (spec + 's').c_str(), value.c_str());
                out += text;
                break;
            }
            case '%':
                out += '%';
                break;
            default:
                out += spec + kind;
                break;
            }
        }
        return out;
    }
}
