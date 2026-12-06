#pragma once

#include "Cpp/ContainerStorage.h"

#include <array>
#include <vector>

namespace litrity::cpp_runtime
{

struct ContainerValueHandle
{
    std::size_t index = std::numeric_limits<std::size_t>::max();
    std::uint64_t generation = 0;
    bool operator==(const ContainerValueHandle&) const = default;
};

// Used only when a flat mapped value cannot safely relocate inline. Small
// scalar/string owners use the flat value sequence directly. Blocks cap both
// slot count and speculative bytes; a payload larger than the byte budget owns
// one intrinsic block, never eight speculative large values.
template <typename T> class ContainerValuePool
{
    static constexpr auto kNoIndex = std::numeric_limits<std::size_t>::max();

    struct Entry
    {
        RawValueSlot<T> value;
        std::size_t next = kNoIndex;
        std::uint64_t generation = 1;
        bool occupied = false;
    };

    static constexpr std::size_t kSlotsPerBlock =
        std::min(std::size_t{8}, std::max<std::size_t>(std::size_t{1}, 65536 / sizeof(Entry)));

    struct Block
    {
        std::array<Entry, kSlotsPerBlock> entries;
    };

public:
    explicit ContainerValuePool(MemoryDomain& memory)
        : memory_(memory)
        , blocks_(0, &memory)
    {
    }

    ContainerValuePool(const ContainerValuePool&) = delete;
    ContainerValuePool& operator=(const ContainerValuePool&) = delete;
    ContainerValuePool(ContainerValuePool&&) = delete;
    ContainerValuePool& operator=(ContainerValuePool&&) = delete;

    ~ContainerValuePool()
    {
        for (auto* block : blocks_)
        {
            for (auto& entry : block->entries)
            {
                if (entry.occupied)
                {
                    entry.value.destroy();
                }
            }
            std::destroy_at(block);
            memory_.deallocate(block, sizeof(Block), alignof(Block));
        }
    }

    [[nodiscard]] std::expected<ContainerValueHandle, DiagnosticCode> copy(const T& value) noexcept
    {
        return insert(
            [&](RawValueSlot<T>& slot) noexcept
            {
                return slot.copyConstruct(value);
            });
    }

    [[nodiscard]] std::expected<ContainerValueHandle, DiagnosticCode> move(T& value) noexcept
    {
        return insert(
            [&](RawValueSlot<T>& slot) noexcept
            {
                return slot.moveConstruct(value);
            });
    }

private:
    template <typename Construct>
    [[nodiscard]] std::expected<ContainerValueHandle, DiagnosticCode> insert(Construct construct) noexcept
    {
        const auto prepared = prepare();
        if (!prepared)
        {
            return std::unexpected(prepared.error());
        }
        auto& entry = at(free_);
        const auto copied = construct(entry.value);
        if (!copied)
        {
            return std::unexpected(copied.error());
        }
        const ContainerValueHandle handle{free_, entry.generation};
        free_ = entry.next;
        entry.next = kNoIndex;
        entry.occupied = true;
        ++size_;
        return handle;
    }

public:
    [[nodiscard]] std::expected<T*, DiagnosticCode> get(ContainerValueHandle handle) noexcept
    {
        if (!valid(handle))
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        return &at(handle.index).value.get();
    }

    [[nodiscard]] std::expected<const T*, DiagnosticCode> get(ContainerValueHandle handle) const noexcept
    {
        if (!valid(handle))
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        return &at(handle.index).value.get();
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> erase(ContainerValueHandle handle) noexcept
    {
        if (!valid(handle))
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        auto& entry = at(handle.index);
        entry.value.destroy();
        entry.occupied = false;
        --size_;
        if (entry.generation != std::numeric_limits<std::uint64_t>::max())
        {
            ++entry.generation;
            entry.next = free_;
            free_ = handle.index;
        }
        // Exhausted generations retire their slot permanently; no stale handle
        // can become live again by wrapping its generation.
        return {};
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return size_;
    }

    [[nodiscard]] std::size_t blockCount() const noexcept
    {
        return blocks_.size();
    }

    [[nodiscard]] static constexpr std::size_t slotsPerBlock() noexcept
    {
        return kSlotsPerBlock;
    }

private:
    MemoryDomain& memory_;
    std::pmr::vector<Block*> blocks_;
    std::size_t free_ = kNoIndex;
    std::size_t size_ = 0;

    [[nodiscard]] Entry& at(std::size_t index) noexcept
    {
        return blocks_[index / kSlotsPerBlock]->entries[index % kSlotsPerBlock];
    }

    [[nodiscard]] const Entry& at(std::size_t index) const noexcept
    {
        return blocks_[index / kSlotsPerBlock]->entries[index % kSlotsPerBlock];
    }

    [[nodiscard]] bool valid(ContainerValueHandle handle) const noexcept
    {
        return handle.index / kSlotsPerBlock < blocks_.size() && at(handle.index).occupied &&
               at(handle.index).generation == handle.generation;
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> prepare() noexcept
    {
        if (free_ != kNoIndex)
        {
            return {};
        }
        if (blocks_.size() == blocks_.max_size() || blocks_.size() >= kNoIndex / kSlotsPerBlock)
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        return containAllocation(
            [&]() -> std::expected<void, DiagnosticCode>
            {
                if (blocks_.size() == blocks_.capacity())
                {
                    const auto remaining = blocks_.max_size() - blocks_.size();
                    const auto growth = std::min(remaining, std::max(std::size_t{1}, blocks_.size()));
                    blocks_.reserve(blocks_.size() + growth);
                }
                auto* allocation = memory_.allocate(sizeof(Block), alignof(Block));
                static_assert(std::is_nothrow_default_constructible_v<Block>);
                auto* block = std::construct_at(static_cast<Block*>(allocation));
                const auto first = blocks_.size() * kSlotsPerBlock;
                for (std::size_t index = 0; index < kSlotsPerBlock; ++index)
                {
                    block->entries[index].next = index + 1 == kSlotsPerBlock ? kNoIndex : first + index + 1;
                }
                // Capacity was prepared before allocation. Publishing a pointer
                // neither allocates nor copies/moves any T or RawValueSlot.
                blocks_.push_back(block);
                free_ = first;
                return {};
            });
    }
};

} // namespace litrity::cpp_runtime
