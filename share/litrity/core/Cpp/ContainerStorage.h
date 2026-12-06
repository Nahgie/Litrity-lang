#pragma once

#include "Cpp/InlineValue.h"
#include "Runtime/ContainerKind.h"
#include "Runtime/ContainerOperation.h"

#include <limits>
#include <utility>

namespace litrity::cpp_runtime
{

// Owner references participate in COW. A scoped borrow keeps storage alive but
// must not itself make an otherwise unique owner detach on an element write.
struct ContainerStorageState
{
    explicit ContainerStorageState(MemoryDomain& domain) noexcept
        : memory(&domain)
    {
    }

    MemoryDomain* memory;
    std::size_t references = 1;
    std::size_t owners = 1;
    std::size_t borrows = 0;
};

using ContainerCursorMode = ContainerIterationMode;

template <typename Storage> void releaseContainerStorage(Storage* storage, bool owner) noexcept
{
    if (storage == nullptr)
    {
        return;
    }
    if (owner)
    {
        --storage->state.owners;
    }
    else
    {
        --storage->state.borrows;
    }
    if (--storage->state.references == 0)
    {
        auto* memory = storage->state.memory;
        std::destroy_at(storage);
        memory->deallocate(storage, sizeof(Storage), alignof(Storage));
    }
}

template <typename Storage>
[[nodiscard]] std::expected<void, DiagnosticCode> retainContainerStorage(Storage* storage, bool owner) noexcept
{
    if (storage != nullptr)
    {
        if (storage->state.references == std::numeric_limits<std::size_t>::max())
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        ++storage->state.references;
        if (owner)
        {
            ++storage->state.owners;
        }
        else
        {
            ++storage->state.borrows;
        }
    }
    return {};
}

template <typename Storage> class ContainerStorageOwner
{
public:
    ContainerStorageOwner() noexcept = default;
    ContainerStorageOwner(const ContainerStorageOwner&) = delete;
    ContainerStorageOwner& operator=(const ContainerStorageOwner&) = delete;

    ContainerStorageOwner(ContainerStorageOwner&& other) noexcept
        : storage_(std::exchange(other.storage_, nullptr))
    {
    }

    ContainerStorageOwner& operator=(ContainerStorageOwner&& other) noexcept
    {
        if (this != &other)
        {
            reset();
            storage_ = std::exchange(other.storage_, nullptr);
        }
        return *this;
    }

    ~ContainerStorageOwner()
    {
        reset();
    }

    [[nodiscard]] Storage* get() const noexcept
    {
        return storage_;
    }

    // Transfer the initial owner reference of a fully constructed allocation.
    [[nodiscard]] static ContainerStorageOwner adopt(Storage& storage) noexcept
    {
        ContainerStorageOwner result;
        result.storage_ = std::addressof(storage);
        return result;
    }

    void reset() noexcept
    {
        releaseContainerStorage(std::exchange(storage_, nullptr), true);
    }

    [[nodiscard]] std::expected<ContainerStorageOwner, DiagnosticCode> clone() const noexcept
    {
        const auto retained = retainContainerStorage(storage_, true);
        if (!retained)
        {
            return std::unexpected(retained.error());
        }
        ContainerStorageOwner result;
        result.storage_ = storage_;
        return result;
    }

    template <typename... Arguments>
    [[nodiscard]] static std::expected<ContainerStorageOwner, DiagnosticCode> create(MemoryDomain& memory,
                                                                                     Arguments&&... arguments) noexcept
    {
        return containAllocation(
            [&]() -> std::expected<ContainerStorageOwner, DiagnosticCode>
            {
                auto* allocation = memory.allocate(sizeof(Storage), alignof(Storage));
                try
                {
                    ContainerStorageOwner result;
                    result.storage_ = std::construct_at(
                        static_cast<Storage*>(allocation), memory, std::forward<Arguments>(arguments)...);
                    return result;
                }
                catch (...)
                {
                    memory.deallocate(allocation, sizeof(Storage), alignof(Storage));
                    throw;
                }
            });
    }

private:
    Storage* storage_ = nullptr;
};

template <typename Storage> class ContainerStorageLease
{
public:
    ContainerStorageLease() noexcept = default;
    ContainerStorageLease(const ContainerStorageLease&) = delete;
    ContainerStorageLease& operator=(const ContainerStorageLease&) = delete;

    ContainerStorageLease(ContainerStorageLease&& other) noexcept
        : storage_(std::exchange(other.storage_, nullptr))
        , mode_(other.mode_)
    {
    }

    ContainerStorageLease& operator=(ContainerStorageLease&& other) noexcept
    {
        if (this != &other)
        {
            release();
            storage_ = std::exchange(other.storage_, nullptr);
            mode_ = other.mode_;
        }
        return *this;
    }

    ~ContainerStorageLease()
    {
        release();
    }

    [[nodiscard]] static std::expected<ContainerStorageLease, DiagnosticCode> create(Storage* storage,
                                                                                     ContainerCursorMode mode) noexcept
    {
        const auto retained = retainContainerStorage(storage, mode == ContainerCursorMode::Snapshot);
        if (!retained)
        {
            return std::unexpected(retained.error());
        }
        ContainerStorageLease result;
        result.storage_ = storage;
        result.mode_ = mode;
        return result;
    }

    [[nodiscard]] Storage* get() const noexcept
    {
        return storage_;
    }

    [[nodiscard]] bool writable() const noexcept
    {
        return mode_ == ContainerCursorMode::MutableBorrow;
    }

    [[nodiscard]] const Storage* snapshotStorage() const noexcept
    {
        return mode_ == ContainerCursorMode::Snapshot ? storage_ : nullptr;
    }

    [[nodiscard]] bool valid() const noexcept
    {
        return storage_ == nullptr || mode_ == ContainerCursorMode::Snapshot ||
               (mode_ == ContainerCursorMode::MutableBorrow ? storage_->state.owners == 1
                                                            : storage_->state.owners != 0);
    }

private:
    Storage* storage_ = nullptr;
    ContainerCursorMode mode_ = ContainerCursorMode::Snapshot;

    void release() noexcept
    {
        releaseContainerStorage(std::exchange(storage_, nullptr), mode_ == ContainerCursorMode::Snapshot);
    }
};

template <typename Storage>
[[nodiscard]] std::expected<void, DiagnosticCode>
checkContainerMutation(const Storage* storage, const MemoryDomain& memory, bool structural) noexcept
{
    if (storage != nullptr && storage->state.memory != &memory)
    {
        return std::unexpected(DiagnosticCode::InternalFailure);
    }
    if (storage != nullptr && structural && storage->state.borrows != 0)
    {
        return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
    }
    return {};
}

} // namespace litrity::cpp_runtime
