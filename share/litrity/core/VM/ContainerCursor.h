#pragma once

#include "Runtime/ContainerOperation.h"
#include "VM/ContainerStorage.h"

#include <cstdint>
#include <limits>
#include <span>

namespace litrity::detail
{
class VmContainerCursor
{
public:
    VmContainerCursor(std::shared_ptr<VmContainerStorage> owner, ContainerIterationMode mode, std::uint64_t identity)
        : owner_(std::move(owner))
        , walker_(checkedOwner(owner_, mode, identity), mode == ContainerIterationMode::Snapshot ? &readOnlyKey_ : nullptr)
        , mode_(mode)
        , identity_(identity)
        , ownerGeneration_(owner_->generation())
        , readOnlyKey_{.managed = VmManagedPayload(owner_->resource())}
    {
        if (mode_ != ContainerIterationMode::Snapshot)
        {
            owner_->pin();
        }
    }

    ~VmContainerCursor()
    {
        close();
    }

    VmContainerCursor(const VmContainerCursor&) = delete;
    VmContainerCursor& operator=(const VmContainerCursor&) = delete;

    [[nodiscard]] bool next()
    {
        if (!validOwner() || generation_ == std::numeric_limits<std::uint64_t>::max())
        {
            throw std::logic_error("invalid or exhausted container cursor");
        }

        ++generation_;
        readOnlyKey_.managed.clear();
        readOnlyKey_.initialized = false;
        current_ = walker_.next();
        return current_.value != nullptr;
    }

    [[nodiscard]] const VmValue* read(bool mapped) const noexcept
    {
        if (!validOwner() || !current_.value)
        {
            return nullptr;
        }

        return mapped || !current_.key ? current_.value : current_.key;
    }

    [[nodiscard]] VmValue* reference(bool writing)
    {
        if (!validOwner() || !current_.value || mode_ == ContainerIterationMode::Snapshot ||
            (writing && mode_ != ContainerIterationMode::MutableBorrow) || isMapContainerKind(owner_->kind()))
        {
            return nullptr;
        }

        if (current_.writable)
        {
            return current_.writable;
        }
        if (writing || !isSetContainerKind(owner_->kind()))
        {
            return nullptr;
        }

        // A set key is never made mutable. Its readonly reference uses a small
        // scalar/immutable-string value cache with the same cursor generation;
        // private set keys cannot own structs, containers or mutable payloads.
        if (!readOnlyKey_.initialized)
        {
            readOnlyKey_ = *current_.key;
        }
        return &readOnlyKey_;
    }

    [[nodiscard]] std::uint64_t identity() const noexcept
    {
        return identity_;
    }

    [[nodiscard]] std::uint64_t generation() const noexcept
    {
        return generation_;
    }

    [[nodiscard]] const std::shared_ptr<VmContainerStorage>& owner() const noexcept
    {
        return owner_;
    }

    void close() noexcept
    {
        current_ = {};
        readOnlyKey_.managed.clear();
        readOnlyKey_.initialized = false;

        if (owner_)
        {
            if (mode_ != ContainerIterationMode::Snapshot)
            {
                owner_->unpin();
            }
            owner_.reset();
        }
    }

private:
    [[nodiscard]] bool validOwner() const noexcept
    {
        return owner_ && owner_->generation() == ownerGeneration_ &&
               (mode_ != ContainerIterationMode::MutableBorrow ||
                static_cast<std::size_t>(owner_.use_count()) == 1 + owner_->pins());
    }

    [[nodiscard]] static VmContainerStorage&
    checkedOwner(const std::shared_ptr<VmContainerStorage>& owner, ContainerIterationMode mode, std::uint64_t identity)
    {
        if (!owner || identity == 0 || mode > ContainerIterationMode::MutableBorrow ||
            owner->kind() == ContainerKind::Queue ||
            (isMapContainerKind(owner->kind()) && mode != ContainerIterationMode::Snapshot) ||
            (isSetContainerKind(owner->kind()) && mode == ContainerIterationMode::MutableBorrow))
        {
            throw std::logic_error("invalid container cursor owner or mode");
        }

        return *owner;
    }

    std::shared_ptr<VmContainerStorage> owner_;
    VmContainerWalker<false> walker_;
    ContainerIterationMode mode_;
    std::uint64_t identity_;
    std::uint64_t ownerGeneration_;
    std::uint64_t generation_ = 0;
    VmContainerCell current_;
    VmValue readOnlyKey_;
};

inline constexpr std::size_t kCursorReferenceMarker = std::numeric_limits<std::size_t>::max();
inline constexpr std::uint32_t kReferenceWordBits =
    std::min<std::uint32_t>(64, std::numeric_limits<std::size_t>::digits);
inline constexpr std::uint32_t kReferenceWords = (64 + kReferenceWordBits - 1) / kReferenceWordBits;

inline void appendReferenceIdentity(VmManagedPayload::Path& path, std::uint64_t value)
{
    for (std::uint32_t word = 0; word < kReferenceWords; ++word)
    {
        path.push_back(static_cast<std::size_t>(value >> (word * kReferenceWordBits)));
    }
}

[[nodiscard]] inline std::optional<std::uint64_t> readReferenceIdentity(std::span<const std::size_t> path,
                                                                        std::size_t& position) noexcept
{
    if (position > path.size() || kReferenceWords > path.size() - position)
    {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    for (std::uint32_t word = 0; word < kReferenceWords; ++word)
    {
        value |= static_cast<std::uint64_t>(path[position++]) << (word * kReferenceWordBits);
    }
    return value;
}
} // namespace litrity::detail
