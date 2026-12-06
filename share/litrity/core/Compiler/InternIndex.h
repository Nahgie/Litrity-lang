#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory_resource>
#include <vector>

namespace litrity::detail
{

// Private append-only lookup accelerator. IDs refer to the owner's storage;
// no view or pointer survives a string/vector relocation. Small owners stay lazy.
class InternIndex
{
public:
    static constexpr std::size_t kLinearLimit = 32;
    static constexpr std::uint32_t kMissing = std::numeric_limits<std::uint32_t>::max();

    InternIndex()
        : slots_(std::size_t{0}, std::pmr::get_default_resource())
    {
    }

    [[nodiscard]] bool empty() const noexcept
    {
        return slots_.empty();
    }

    void reserve(std::size_t entries);
    void insert(std::size_t hash, std::uint32_t id) noexcept;

    template <typename Equal> [[nodiscard]] std::uint32_t find(std::size_t hash, Equal&& equal) const noexcept
    {
        const auto mask = slots_.size() - 1;
        auto position = hash & mask;
        for (;;)
        {
            const auto& slot = slots_[position];
            if (slot.id == kMissing || (slot.hash == hash && equal(slot.id)))
            {
                return slot.id;
            }
            position = (position + 1) & mask;
        }
    }

private:
    struct Slot
    {
        std::size_t hash = 0;
        std::uint32_t id = kMissing;
    };

    // Return obsolete tables immediately rather than retaining them in the
    // program's monotonic metadata arena. Capacity is always a power of two,
    // with at most half its slots occupied, including a prepared insertion.
    std::pmr::vector<Slot> slots_;
};

}
