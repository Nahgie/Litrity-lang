#pragma once

#include "Cpp/BoundedCowArray.h"

#include <array>

namespace litrity::cpp_runtime
{

// The compiler proves one full initialization and no escaping views. Mutation
// requires a unique owner; proved readonly copies may coexist. Backing precedes
// every owner in the frame, including adjacent construction temporaries.
template <Integer T, std::size_t Capacity> class LocalUniqueArray
{
    static_assert(Capacity != 0 && Capacity <= 256 / sizeof(T));

public:
    struct Element
    {
        T value;
    };

    struct Backing
    {
        std::array<Element, Capacity> elements;
        MemoryDomain* memory = nullptr;
        std::size_t size = 0;
        std::size_t references = 0;

        // Real scalar lifetimes start here; resize writes the entire array
        // before publishing it, so default initialization need not fill it.
        Backing() noexcept
        {
        }

        Backing(const Backing&) = delete;
        Backing& operator=(const Backing&) = delete;
        Backing(Backing&&) = delete;
        Backing& operator=(Backing&&) = delete;
    };

    static constexpr bool kEligible = sizeof(Backing) <= 512;
    static constexpr bool kContainsHostObjects = false;

    LocalUniqueArray() noexcept = default;
    LocalUniqueArray(const LocalUniqueArray&) = delete;
    LocalUniqueArray& operator=(const LocalUniqueArray&) = delete;

    LocalUniqueArray(LocalUniqueArray&& other) noexcept
        : storage_(std::exchange(other.storage_, nullptr))
    {
    }

    LocalUniqueArray& operator=(LocalUniqueArray&& other) noexcept
    {
        if (this != &other)
        {
            release();
            storage_ = std::exchange(other.storage_, nullptr);
        }
        return *this;
    }

    ~LocalUniqueArray()
    {
        release();
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return storage_ == nullptr ? 0 : Capacity;
    }

    [[nodiscard]] std::size_t capacity() const noexcept
    {
        return storage_ == nullptr ? 0 : Capacity;
    }

    [[nodiscard]] std::size_t referenceCount() const noexcept
    {
        return storage_ == nullptr ? 0 : storage_->references;
    }

    [[nodiscard]] const void* storageIdentity() const noexcept
    {
        return storage_;
    }

    [[nodiscard]] std::expected<LocalUniqueArray, DiagnosticCode> clone() const noexcept
    {
        if (storage_ != nullptr)
        {
            if (storage_->references == std::numeric_limits<std::size_t>::max())
            {
                return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
            }
            ++storage_->references;
        }
        LocalUniqueArray result;
        result.storage_ = storage_;
        return result;
    }

    template <typename Fill>
    [[nodiscard]] static std::expected<LocalUniqueArray, DiagnosticCode>
    create(MemoryDomain&, std::size_t count, Fill&&) noexcept
    {
        if (count != 0)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        return LocalUniqueArray{};
    }

    template <Integer Size>
    [[nodiscard]] std::expected<void, DiagnosticCode>
    resize(Backing& backing, MemoryDomain& memory, Size requested, const T& fill) noexcept
    {
        const auto count = arraySize(requested);
        if (!count)
        {
            return std::unexpected(count.error());
        }
        if (*count == size())
        {
            return {};
        }
        if (*count != Capacity || storage_ != nullptr || backing.references != 0 || !memory.valid())
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        const Element value{fill};
        std::fill_n(backing.elements.data(), Capacity, value);
        backing.memory = &memory;
        backing.size = Capacity;
        backing.references = 1;
        storage_ = &backing;
        return {};
    }

    template <Integer Index> [[nodiscard]] std::expected<T, DiagnosticCode> get(Index index) const noexcept
    {
        const auto position = checkedIndex(index);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        return storage_->elements.data()[*position].value;
    }

    template <Integer Index>
    [[nodiscard]] std::expected<void, DiagnosticCode> set(MemoryDomain& memory, Index index, const T& input) noexcept
    {
        const auto position = checkedIndex(index);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        const T value = input;
        // A nonempty snapshot is outside the compiler proof. Direct misuse
        // fails before writing instead of silently modifying a shared value.
        if (storage_->memory != &memory || storage_->references != 1)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        storage_->elements.data()[*position].value = value;
        return {};
    }

    [[nodiscard]] auto guardedUniqueElements(MemoryDomain& memory) noexcept
    {
        if (!memory.exclusivelyValid() || storage_ == nullptr || storage_->memory != &memory ||
            storage_->references != 1)
        {
            return std::span<Element>{};
        }
        return std::span<Element>(storage_->elements.data(), Capacity);
    }

    [[nodiscard]] auto guardedReadElements(MemoryDomain& memory) const noexcept
    {
        if (!memory.exclusivelyValid() || storage_ == nullptr || storage_->memory != &memory)
        {
            return std::span<const Element>{};
        }
        return std::span<const Element>(storage_->elements.data(), Capacity);
    }

private:
    Backing* storage_ = nullptr;

    template <Integer Index>
    [[nodiscard]] std::expected<std::size_t, DiagnosticCode> checkedIndex(Index index) const noexcept
    {
        const auto position = arraySize(index);
        if (!position || *position >= size())
        {
            return std::unexpected(DiagnosticCode::BoundsViolation);
        }
        return *position;
    }

    void release() noexcept
    {
        if (storage_ != nullptr && --storage_->references == 0)
        {
            storage_->size = 0;
            storage_->memory = nullptr;
        }
    }
};

struct EmptyLocalUniqueBacking
{
};

template <bool Metered, Integer T, std::size_t Capacity>
using ProfiledLocalUniqueArray = std::conditional_t<!Metered && LocalUniqueArray<T, Capacity>::kEligible,
                                                    LocalUniqueArray<T, Capacity>,
                                                    ProfiledCowArray<Metered, T, Capacity>>;

template <bool Metered, Integer T, std::size_t Capacity>
using ProfiledLocalUniqueBacking = std::conditional_t<!Metered && LocalUniqueArray<T, Capacity>::kEligible,
                                                      typename LocalUniqueArray<T, Capacity>::Backing,
                                                      EmptyLocalUniqueBacking>;

template <Integer T, std::size_t Capacity, Integer Size>
[[nodiscard]] std::expected<void, DiagnosticCode>
resizeLocalUniqueArray(LocalUniqueArray<T, Capacity>& array,
                       typename LocalUniqueArray<T, Capacity>::Backing& backing,
                       MemoryDomain& memory,
                       Size requested,
                       const T& fill) noexcept
{
    return array.resize(backing, memory, requested, fill);
}

template <Integer T, std::size_t Capacity, Integer Size>
[[nodiscard]] std::expected<void, DiagnosticCode> resizeLocalUniqueArray(BoundedCowArray<T, Capacity>& array,
                                                                         EmptyLocalUniqueBacking&,
                                                                         MemoryDomain& memory,
                                                                         Size requested,
                                                                         const T& fill) noexcept
{
    return array.resize(memory, requested, fill);
}

template <Integer T, Integer Size>
[[nodiscard]] std::expected<void, DiagnosticCode> resizeLocalUniqueArray(
    DynamicArray<T>& array, EmptyLocalUniqueBacking&, MemoryDomain& memory, Size requested, const T& fill) noexcept
{
    return array.resize(memory, requested, fill);
}

}
