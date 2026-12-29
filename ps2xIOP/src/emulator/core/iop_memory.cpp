#include "iop_memory.h"

#include <algorithm>
#include <cstring>

namespace ps2x::iop::detail
{
    namespace
    {
        // Channel registers: address, block control, channel control.
        constexpr uint32_t kSoundDma[2] = {0x1F8010C0u, 0x1F801500u};
        constexpr uint32_t kDmaStart = 1u << 24u;
        constexpr uint32_t kDmaFromRam = 1u;

        bool isSound(uint32_t phys)
        {
            return phys >= IopMemory::Spu2Base && phys < IopMemory::Spu2End;
        }

        uint32_t alignUp(uint32_t value, uint32_t alignment)
        {
            return (value + alignment - 1u) & ~(alignment - 1u);
        }
    }

    IopMemory::IopMemory()
        : m_ram(RamSize), m_owned(RamSize), m_scratch(ScratchSize), m_spu2(m_ram)
    {
        reset();
    }

    void IopMemory::reset()
    {
        std::fill(m_ram.begin(), m_ram.end(), uint8_t{0});
        std::fill(m_owned.begin(), m_owned.end(), uint8_t{0});
        std::fill(m_scratch.begin(), m_scratch.end(), uint8_t{0});
        m_hardware.clear();
        m_allocations.clear();
        m_moduleEnd = HeapBase;
        m_interruptStatus = 0;
        m_interruptMask = 0;
        m_interruptControl = 1;
        m_dmaStart.reset();
        m_spu2.reset();
    }

    uint32_t IopMemory::physicalAddress(uint32_t address) noexcept
    {
        return address & 0x1FFFFFFFu;
    }

    uint8_t IopMemory::read8(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if (phys < RamSize)
            return m_ram[phys];
        if (phys >= ScratchBase && phys < ScratchBase + ScratchSize)
            return m_scratch[phys - ScratchBase];
        const uint32_t value = readHardware32(phys & ~3u);
        return static_cast<uint8_t>(value >> ((phys & 3u) * 8u));
    }

    uint16_t IopMemory::read16(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if (phys + 1u < RamSize)
        {
            uint16_t value;
            std::memcpy(&value, m_ram.data() + phys, sizeof(value));
            return value;
        }
        if (isSound(phys))
            return m_spu2.read(phys - Spu2Base);
        return static_cast<uint16_t>(read8(address) | (static_cast<uint16_t>(read8(address + 1u)) << 8u));
    }

    uint32_t IopMemory::read32(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if ((phys & 3u) == 0u && phys + 3u < RamSize)
        {
            uint32_t value;
            std::memcpy(&value, m_ram.data() + phys, sizeof(value));
            return value;
        }
        if ((phys & 3u) == 0u && phys >= ScratchBase && phys + 3u < ScratchBase + ScratchSize)
        {
            uint32_t value;
            std::memcpy(&value, m_scratch.data() + (phys - ScratchBase), sizeof(value));
            return value;
        }
        if ((phys & 3u) == 0u && isHardwareAddress(phys))
            return readHardware32(phys);

        return static_cast<uint32_t>(read8(address)) |
               (static_cast<uint32_t>(read8(address + 1u)) << 8u) |
               (static_cast<uint32_t>(read8(address + 2u)) << 16u) |
               (static_cast<uint32_t>(read8(address + 3u)) << 24u);
    }

    void IopMemory::write8(uint32_t address, uint8_t value)
    {
        const uint32_t phys = physicalAddress(address);
        if (phys < RamSize)
        {
            m_ram[phys] = value;
            markOwned(phys, sizeof(value));
            return;
        }
        if (phys >= ScratchBase && phys < ScratchBase + ScratchSize)
        {
            m_scratch[phys - ScratchBase] = value;
            return;
        }
        const uint32_t aligned = phys & ~3u;
        uint32_t current = readHardware32(aligned);
        const uint32_t shift = (phys & 3u) * 8u;
        current = (current & ~(0xFFu << shift)) | (static_cast<uint32_t>(value) << shift);
        writeHardware32(aligned, current);
    }

    void IopMemory::write16(uint32_t address, uint16_t value)
    {
        const uint32_t phys = physicalAddress(address);
        if (phys + 1u < RamSize)
        {
            std::memcpy(m_ram.data() + phys, &value, sizeof(value));
            markOwned(phys, sizeof(value));
            return;
        }
        if (isSound(phys))
        {
            m_spu2.write(phys - Spu2Base, value);
            return;
        }
        write8(address, static_cast<uint8_t>(value));
        write8(address + 1u, static_cast<uint8_t>(value >> 8u));
    }

    void IopMemory::write32(uint32_t address, uint32_t value)
    {
        const uint32_t phys = physicalAddress(address);
        if ((phys & 3u) == 0u && phys + 3u < RamSize)
        {
            std::memcpy(m_ram.data() + phys, &value, sizeof(value));
            markOwned(phys, sizeof(value));
            return;
        }
        if ((phys & 3u) == 0u && phys >= ScratchBase && phys + 3u < ScratchBase + ScratchSize)
        {
            std::memcpy(m_scratch.data() + (phys - ScratchBase), &value, sizeof(value));
            return;
        }
        if ((phys & 3u) == 0u)
        {
            writeHardware32(phys, value);
            return;
        }
        write8(address, static_cast<uint8_t>(value));
        write8(address + 1u, static_cast<uint8_t>(value >> 8u));
        write8(address + 2u, static_cast<uint8_t>(value >> 16u));
        write8(address + 3u, static_cast<uint8_t>(value >> 24u));
    }

    bool IopMemory::readRam(uint32_t address, void *destination, size_t size) const
    {
        const uint32_t phys = physicalAddress(address);
        if ((!destination && size != 0u) || phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
            std::memcpy(destination, m_ram.data() + phys, size);
        return true;
    }

    bool IopMemory::writeRam(uint32_t address, const void *source, size_t size)
    {
        const uint32_t phys = physicalAddress(address);
        if ((!source && size != 0u) || phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
        {
            std::memcpy(m_ram.data() + phys, source, size);
            markOwned(phys, size);
        }
        return true;
    }

    bool IopMemory::zeroRam(uint32_t address, size_t size)
    {
        const uint32_t phys = physicalAddress(address);
        if (phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
        {
            std::memset(m_ram.data() + phys, 0, size);
            markOwned(phys, size);
        }
        return true;
    }

    bool IopMemory::ownsRamRange(uint32_t address, size_t size) const
    {
        const uint32_t phys = physicalAddress(address);
        if (phys > RamSize || size > RamSize - phys)
            return false;
        return std::all_of(m_owned.begin() + phys, m_owned.begin() + phys + size,
                           [](uint8_t value)
                           { return value != 0u; });
    }

    void IopMemory::markOwned(uint32_t address, size_t size)
    {
        if (address > RamSize || size > RamSize - address)
            return;
        std::fill(m_owned.begin() + address, m_owned.begin() + address + size, uint8_t{1});
    }

    bool IopMemory::isHardwareAddress(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        return (phys >= HardwareBase && phys < HardwareEnd) ||
               (phys >= Spu2Base && phys < Spu2End) ||
               (phys >= SifBase && phys < SifEnd);
    }

    uint32_t IopMemory::readHardware32(uint32_t address) const
    {
        if (isSound(address)) // 16-bit registers
            return m_spu2.read(address - Spu2Base) |
                   (static_cast<uint32_t>(m_spu2.read(address + 2u - Spu2Base)) << 16u);
        for (uint32_t core = 0; core < 2u; ++core)
            if (address == kSoundDma[core] && m_spu2.dmaAddress(core) != 0u)
                return m_spu2.dmaAddress(core);
        const auto value = m_hardware.find(address);
        if (value != m_hardware.end())
            return value->second;
        switch (address)
        {
        case 0x1F801070u:
            return m_interruptStatus;
        case 0x1F801074u:
            return m_interruptMask;
        case 0x1F801078u:
            return m_interruptControl;
        default:
            return 0u;
        }
    }

    void IopMemory::writeHardware32(uint32_t address, uint32_t value)
    {
        if (isSound(address))
        {
            m_spu2.write(address - Spu2Base, static_cast<uint16_t>(value));
            m_spu2.write(address + 2u - Spu2Base, static_cast<uint16_t>(value >> 16u));
            return;
        }
        switch (address)
        {
        case 0x1F801070u:
            m_interruptStatus &= value;
            return;
        case 0x1F801074u:
            m_interruptMask = value;
            return;
        case 0x1F801078u:
            m_interruptControl = value & 1u;
            return;
        default:
            break;
        }

        m_hardware[address] = value;
        for (uint32_t core = 0; core < 2u; ++core)
            if (address == kSoundDma[core] + 8u)
                startSoundDma(core, value);
    }

    void IopMemory::startSoundDma(uint32_t core, uint32_t control)
    {
        if ((control & kDmaStart) == 0u)
        {
            m_spu2.stopDma(core);
            return;
        }
        m_hardware[kSoundDma[core] + 8u] = control & ~kDmaStart;

        const uint32_t blockControl = m_hardware[kSoundDma[core] + 4u];
        const uint32_t words = std::max<uint32_t>(blockControl & 0xFFFFu, 1u) *
                               std::max<uint32_t>(blockControl >> 16u, 1u);
        const uint64_t delay = m_spu2.startDma(core, m_hardware[kSoundDma[core]], words * 4u,
                                               (control & kDmaFromRam) != 0u);
        if (delay != 0u)
            m_dmaStart = DmaStart{soundDmaIrq(core), delay};
    }

    std::optional<IopMemory::DmaStart> IopMemory::takeDmaStart() noexcept
    {
        std::optional<DmaStart> result = m_dmaStart;
        m_dmaStart.reset();
        return result;
    }

    // Free ranges, lowest first: the space the loaded modules left below the
    // heap, then the heap itself.
    template <typename Visit>
    void IopMemory::forEachGap(Visit &&visit) const
    {
        uint32_t cursor = m_moduleEnd;
        const auto gap = [&](uint32_t end)
        {
            if (cursor < HeapBase && end > HeapBase)
            {
                visit(cursor, HeapBase);
                cursor = HeapBase;
            }
            if (cursor < end)
                visit(cursor, end);
        };
        for (const auto &block : m_allocations) // sorted by address
        {
            gap(block.address);
            cursor = std::max(cursor, block.address + block.size);
        }
        gap(HeapLimit);
    }

    uint32_t IopMemory::allocate(uint32_t size, uint32_t alignment, std::optional<uint32_t> fixed)
    {
        size = alignUp(std::max(size, 1u), 16u);
        alignment = std::max<uint32_t>(alignment, 4u);
        std::optional<uint32_t> address;
        std::optional<uint32_t> spill;
        if (fixed)
        {
            const uint32_t end = *fixed + size;
            const bool taken = std::any_of(m_allocations.begin(), m_allocations.end(), [&](const Allocation &block)
                                           { return *fixed < block.address + block.size && block.address < end; });
            if (*fixed >= m_moduleEnd && end > *fixed && end <= HeapLimit && !taken)
                address = *fixed;
        }
        else
        {
            forEachGap([&](uint32_t begin, uint32_t end)
                       {
                           const uint32_t start = alignUp(begin, alignment);
                           if (start > end || size > end - start)
                               return;
                           if (begin >= HeapBase)
                           {
                               if (!address)
                                   address = start;
                           }
                           else // as far as possible from modules still to come
                               spill = (end - size) & ~(alignment - 1u);
                       });
            if (!address)
                address = spill;
        }
        if (!address)
            return 0u;
        const auto after = std::find_if(m_allocations.begin(), m_allocations.end(), [&](const Allocation &block)
                                        { return block.address > *address; });
        m_allocations.insert(after, {*address, size});
        markOwned(*address, size);
        return *address;
    }

    uint32_t IopMemory::moduleLimit() const
    {
        return m_allocations.empty() ? HeapBase : std::min(HeapBase, m_allocations.front().address);
    }

    bool IopMemory::freeAllocation(uint32_t address)
    {
        const auto block = std::find_if(m_allocations.begin(), m_allocations.end(),
                                        [&](const Allocation &candidate)
                                        { return candidate.address == address; });
        if (block == m_allocations.end())
            return false;
        std::fill(m_owned.begin() + block->address,
                  m_owned.begin() + block->address + block->size,
                  uint8_t{0});
        m_allocations.erase(block);
        return true;
    }

    uint32_t IopMemory::maxFreeMemory() const
    {
        uint32_t largest = 0u;
        forEachGap([&](uint32_t begin, uint32_t end)
                   { largest = std::max(largest, end - begin); });
        return largest;
    }

    uint32_t IopMemory::totalFreeMemory() const
    {
        uint32_t total = 0u;
        forEachGap([&](uint32_t begin, uint32_t end)
                   { total += end - begin; });
        return total;
    }

    std::optional<IopMemory::Allocation> IopMemory::allocationContaining(uint32_t address) const
    {
        const auto block = std::find_if(m_allocations.begin(), m_allocations.end(),
                                        [&](const Allocation &candidate)
                                        {
                                            return address >= candidate.address &&
                                                   address < candidate.address + candidate.size;
                                        });
        if (block == m_allocations.end())
            return std::nullopt;
        return *block;
    }

    std::string IopMemory::readString(uint32_t address, size_t limit) const
    {
        std::string result;
        result.reserve(std::min<size_t>(limit, 64u));
        for (size_t i = 0; i < limit; ++i)
        {
            const char ch = static_cast<char>(read8(address + static_cast<uint32_t>(i)));
            if (ch == '\0')
                break;
            result.push_back(ch);
        }
        return result;
    }
}
