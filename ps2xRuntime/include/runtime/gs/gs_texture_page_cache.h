#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace GSMem
{
    class TexturePageCache
    {
    public:
        static constexpr uint32_t kPageSize = 8192u;

        void Invalidate() noexcept
        {
            m_pageBase = UINT32_MAX;
        }

        // A snapshot only differs from live VRAM while the draw writes the
        // pages it samples, so draws that cannot do that read VRAM directly.
        void SetBypass(bool bypass) noexcept
        {
            if (bypass && !m_bypass)
                Invalidate();
            m_bypass = bypass;
        }

        // byteAddress is the wrapped, swizzled VRAM address. The returned
        // pointer is valid only until the next miss or invalidation.
        const uint8_t* Resolve(const uint8_t* vram, uint32_t byteAddress) noexcept
        {
            if (m_bypass)
                return vram + byteAddress;
            const uint32_t pageBase = byteAddress & ~(kPageSize - 1u);
            if (m_pageBase != pageBase)
            {
                std::memcpy(m_bytes.data(), vram + pageBase, kPageSize);
                m_pageBase = pageBase;
            }
            return m_bytes.data() + (byteAddress & (kPageSize - 1u));
        }

    private:
        alignas(64) std::array<uint8_t, kPageSize> m_bytes{};
        uint32_t m_pageBase = UINT32_MAX;
        bool m_bypass = false;
    };

    // One GS page, stored in raster order. Sampling then touches consecutive
    // pixels instead of recomputing the swizzle for every texel. Writes that
    // land on a cached page drop it; the draw that caused the drop stops
    // refilling so a feedback loop cannot rebuild the page once per pixel.
    // Slots are invalidated by physical 8 KiB VRAM page, not by base pointer:
    // games upload with one BITBLTBUF base and sample with another.
    class LinearTextureCache
    {
    public:
        static constexpr uint32_t kMaxPixels = 64u * 64u;
        static constexpr uint32_t kSlots = 16u;
        static constexpr uint64_t kEmpty = ~uint64_t{0u};
        static constexpr uint16_t kNoPage = 0xFFFFu;

        void SetEnabled(bool enabled) noexcept
        {
            m_enabled = enabled;
            if (!enabled)
                DropAll();
        }

        void DropAll() noexcept
        {
            for (Slot &slot : m_slots)
                slot.key = kEmpty;
            m_live = 0u;
            m_recent = nullptr;
        }

        void Suspend() noexcept
        {
            m_suspended = true;
            m_recent = nullptr;
        }

        void BeginDraw() noexcept { m_poisoned = false; }

        void Resume() noexcept
        {
            m_suspended = false;
            m_poisoned = false;
        }

        bool Active() const noexcept
        {
            return m_enabled && !m_suspended && !m_poisoned;
        }

        void NoteWrite(uint16_t physA, uint16_t physB) noexcept
        {
            if (!m_enabled || m_live == 0u)
                return;
            for (Slot &slot : m_slots)
            {
                if (slot.key == kEmpty)
                    continue;
                const bool hit = slot.phys[0] == physA || slot.phys[1] == physA ||
                                 (physB != kNoPage && (slot.phys[0] == physB || slot.phys[1] == physB));
                if (!hit)
                    continue;
                drop(slot);
                m_poisoned = true;
            }
        }

        // Drops every slot backed by a physical page in [first, first + count),
        // wrapping at the end of VRAM. Does not poison: draws call this before
        // they write, for targets they do not sample.
        void NoteWriteRange(uint32_t first, uint32_t count) noexcept
        {
            if (!m_enabled || m_live == 0u)
                return;
            if (count >= kPageCount)
            {
                DropAll();
                return;
            }
            auto inRange = [&](uint16_t phys)
            {
                return phys != kNoPage && ((phys + kPageCount - first) & (kPageCount - 1u)) < count;
            };
            for (Slot &slot : m_slots)
            {
                if (slot.key != kEmpty && (inRange(slot.phys[0]) || inRange(slot.phys[1])))
                    drop(slot);
            }
        }

        // Last page returned by Lookup, valid until any drop or eviction.
        const uint32_t *Recent(uint64_t pageKey) const noexcept
        {
            return m_recent != nullptr && m_recent->key == pageKey && Active() ? m_recent->pixels.data() : nullptr;
        }

        template <typename Fill>
        const uint32_t *Lookup(uint64_t pageKey, uint16_t physA, uint16_t physB, uint32_t pixelCount, Fill &&fill)
        {
            if (!Active() || pixelCount == 0u || pixelCount > kMaxPixels)
                return nullptr;

            Slot *slot = nullptr;
            for (Slot &candidate : m_slots)
            {
                if (candidate.key == pageKey)
                {
                    slot = &candidate;
                    break;
                }
            }
            if (slot == nullptr)
            {
                slot = &m_slots[0];
                for (Slot &candidate : m_slots)
                {
                    if (candidate.key == kEmpty || candidate.stamp < slot->stamp)
                        slot = &candidate;
                }
                if (slot->key == kEmpty)
                    ++m_live;
                slot->key = pageKey;
                slot->phys[0] = physA;
                slot->phys[1] = physB;
                slot->count = pixelCount;
                for (uint32_t index = 0u; index < pixelCount; ++index)
                    slot->pixels[index] = fill(index);
            }
            slot->stamp = ++m_clock;
            m_recent = slot;
            return slot->pixels.data();
        }

    private:
        static constexpr uint32_t kPageCount = 512u;

        struct Slot;
        void drop(Slot &slot) noexcept
        {
            slot.key = kEmpty;
            if (m_live != 0u)
                --m_live;
            if (m_recent == &slot)
                m_recent = nullptr;
        }

        struct Slot
        {
            uint64_t key = kEmpty;
            uint16_t phys[2] = {kNoPage, kNoPage};
            uint32_t count = 0u;
            uint32_t stamp = 0u;
            std::array<uint32_t, kMaxPixels> pixels{};
        };

        std::array<Slot, kSlots> m_slots{};
        Slot *m_recent = nullptr;
        uint32_t m_clock = 0u;
        uint32_t m_live = 0u;
        bool m_enabled = true;
        bool m_suspended = false;
        bool m_poisoned = false;
    };
}
