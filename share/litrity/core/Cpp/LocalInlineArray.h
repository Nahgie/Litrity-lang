#pragma once

#include "Cpp/InlineArrayValue.h"

#include <array>

namespace litrity::cpp_runtime
{

// A whole-function compiler proof confines every owner and reference to this
// backing, proves one full-capacity scalar build, and rejects shared mutation.
template <InlineValue T, std::size_t Capacity, bool SingleBuild = false> class LocalInlineArray
{
    static_assert(Capacity != 0);
    static_assert(std::is_nothrow_default_constructible_v<T> && std::is_nothrow_destructible_v<T>);
    static_assert(requires(T& value, const T& input) {
        { input.initialized() } noexcept -> std::same_as<bool>;
    });

public:
    class Backing
    {
    public:
        Backing() noexcept
            : Backing(std::make_index_sequence<Capacity>{})
        {
        }

        Backing(const Backing&) = delete;
        Backing& operator=(const Backing&) = delete;

        ~Backing()
        {
            destroy(std::make_index_sequence<Capacity>{});
        }

        // This active union member is one genuine T[Capacity] array. Every
        // element is constructed by its array initializer, never fabricated
        // by treating independent subobjects as an array.
        union
        {
            T elements[Capacity];
        };

        MemoryDomain* memory = nullptr;
        std::size_t size = 0;
        std::size_t references = 0;

    private:
        template <std::size_t... Index>
        explicit Backing(std::index_sequence<Index...>) noexcept
            : elements{(static_cast<void>(Index), T{})...}
        {
        }

        template <std::size_t... Index> void destroy(std::index_sequence<Index...>) noexcept
        {
            (std::destroy_at(elements + (Capacity - 1 - Index)), ...);
        }
    };

    static constexpr bool kContainsHostObjects = cpp_runtime::kContainsHostObjects<T>;
    static constexpr bool kEligible = Capacity <= 32 && !kContainsHostObjects && sizeof(Backing) <= 256;

    LocalInlineArray() noexcept = default;
    LocalInlineArray(const LocalInlineArray&) = delete;
    LocalInlineArray& operator=(const LocalInlineArray&) = delete;

    LocalInlineArray(LocalInlineArray&& other) noexcept
        : storage_(std::exchange(other.storage_, nullptr))
    {
    }

    LocalInlineArray& operator=(LocalInlineArray&& other) noexcept
    {
        if (this != &other)
        {
            release();
            storage_ = std::exchange(other.storage_, nullptr);
        }
        return *this;
    }

    ~LocalInlineArray()
    {
        release();
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return storage_ == nullptr ? 0 : storage_->size;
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

    [[nodiscard]] bool ownsStorage(const MemoryDomain& memory) const noexcept
    {
        return storage_ == nullptr || storage_->memory == &memory;
    }

    [[nodiscard]] std::expected<LocalInlineArray, DiagnosticCode> clone() const noexcept
    {
        if (storage_ != nullptr)
        {
            if (storage_->references == std::numeric_limits<std::size_t>::max())
            {
                return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
            }
            ++storage_->references;
        }
        LocalInlineArray result;
        result.storage_ = storage_;
        return result;
    }

    template <typename Fill>
    [[nodiscard]] static std::expected<LocalInlineArray, DiagnosticCode>
    create(MemoryDomain&, std::size_t count, Fill&&) noexcept
    {
        if (count != 0)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        return LocalInlineArray{};
    }

    template <bool Exclusive = false, Integer Size>
    [[nodiscard]] std::expected<void, DiagnosticCode>
    reserve(Backing& backing, MemoryDomain& memory, Size requested) noexcept
    {
        const auto count = arraySize(requested);
        if (!count)
        {
            return std::unexpected(count.error());
        }
        if (*count <= capacity())
        {
            return {};
        }
        if (!ownsStorage(memory) || (!Exclusive && !memory.valid()) || *count != Capacity || storage_ != nullptr ||
            backing.references != 0 || (SingleBuild && backing.memory != nullptr))
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        backing.memory = &memory;
        backing.size = 0;
        backing.references = 1;
        storage_ = &backing;
        return {};
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> appendCopy(const T& input) noexcept
    {
        if (storage_ == nullptr || storage_->references != 1 || size() == Capacity)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        auto& destination = std::data(storage_->elements)[size()];
        const auto copied = destination.copyFrom(input);
        if (copied)
        {
            ++storage_->size;
        }
        else
        {
            endValueLifetime(destination);
        }
        return copied;
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> push(MemoryDomain& memory, const T& input) noexcept
    {
        if (!ownsStorage(memory))
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        return appendCopy(input);
    }

    [[nodiscard]] std::expected<T*, DiagnosticCode> appendConstruct() noexcept
    {
        if (storage_ == nullptr || storage_->references != 1 || size() == Capacity)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        return std::data(storage_->elements) + storage_->size++;
    }

    template <Integer Index> [[nodiscard]] std::expected<const T*, DiagnosticCode> element(Index index) const noexcept
    {
        const auto position = checkedIndex(index);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        return std::data(storage_->elements) + *position;
    }

    template <Integer Index>
    [[nodiscard]] std::expected<void, DiagnosticCode> copyElementTo(Index index, T& destination) const noexcept
    {
        const auto input = element(index);
        return input ? destination.copyFrom(**input) : std::unexpected(input.error());
    }

    template <Integer Index>
    [[nodiscard]] std::expected<T*, DiagnosticCode> mutableElement(MemoryDomain& memory, Index index) noexcept
    {
        const auto position = checkedIndex(index);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        if (!ownsStorage(memory) || storage_->references != 1)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        return std::data(storage_->elements) + *position;
    }

    template <Integer Index>
    [[nodiscard]] std::expected<void, DiagnosticCode> set(MemoryDomain& memory, Index index, const T& input) noexcept
    {
        const auto destination = mutableElement(memory, index);
        return destination ? (*destination)->copyFrom(input) : std::unexpected(destination.error());
    }

    template <Integer Index>
    [[nodiscard]] std::expected<void, DiagnosticCode> setOwned(MemoryDomain& memory, Index index, T&& input) noexcept
    {
        const auto destination = mutableElement(memory, index);
        return destination ? (*destination)->moveFrom(input) : std::unexpected(destination.error());
    }

    template <Integer Count>
    [[nodiscard]] std::span<T> guardedMutableElements(MemoryDomain& memory, Count requested) noexcept
    {
        if (storage_ == nullptr || storage_->references != 1)
        {
            return {};
        }
        const auto observed = guardedElements(memory, requested);
        return observed.empty() ? std::span<T>{} : std::span<T>(std::data(storage_->elements), observed.size());
    }

    // The emitter proves that only complete scalar construction reaches this access and that subsequent
    // writes target individual fields. Check ownership and the physical full extent before exposing them.
    template <bool Exclusive = false, Integer Count>
    [[nodiscard]] std::span<T> provenMutableElements(MemoryDomain& memory, Count requested) noexcept
    {
        if (!hasFullExtent<Exclusive>(memory, requested) || storage_->references != 1)
        {
            return {};
        }
        return {std::data(storage_->elements), Capacity};
    }

    template <bool Exclusive, Integer Count>
    [[nodiscard]] std::span<const T> provenSnapshotElements(MemoryDomain& memory, Count requested) const noexcept
    {
        // The same complete construction proof applies to copies of the owner.
        // Reading its live snapshot does not require uniqueness.
        if (!hasFullExtent<Exclusive>(memory, requested))
        {
            return {};
        }
        return {std::data(storage_->elements), Capacity};
    }

    template <Integer Count>
    [[nodiscard]] std::span<const T> guardedElements(MemoryDomain& memory, Count requested) const noexcept
    {
        if (!memory.exclusivelyValid() || storage_ == nullptr || size() == 0 || !ownsStorage(memory))
        {
            return {};
        }
        const auto count = arraySize(requested);
        if (!count || *count == 0 || *count > size())
        {
            return {};
        }
        for (std::size_t index = 0; index < *count; ++index)
        {
            if (!std::data(storage_->elements)[index].initialized())
            {
                return {};
            }
        }
        return {std::data(storage_->elements), *count};
    }

private:
    Backing* storage_ = nullptr;

    template <bool Exclusive, Integer Count>
    [[nodiscard]] bool hasFullExtent(MemoryDomain& memory, Count requested) const noexcept
    {
        const auto count = arraySize(requested);
        return count && *count == Capacity && (Exclusive || memory.exclusivelyValid()) && storage_ != nullptr &&
               storage_->memory == &memory && storage_->size == Capacity;
    }

    template <Integer Index>
    [[nodiscard]] std::expected<std::size_t, DiagnosticCode> checkedIndex(Index index) const noexcept
    {
        const auto position = arraySize(index, DiagnosticCode::BoundsViolation);
        if (!position || *position >= size())
        {
            return std::unexpected(DiagnosticCode::BoundsViolation);
        }
        return position;
    }

    void release() noexcept
    {
        if (storage_ == nullptr || --storage_->references != 0)
        {
            return;
        }
        // In a single-build scalar backing the actual array destroys its fields
        // at scope exit. No later reserve can observe or reuse the retired slots.
        if constexpr (!SingleBuild)
        {
            while (storage_->size != 0)
            {
                endValueLifetime(std::data(storage_->elements)[--storage_->size]);
            }
        }
    }
};

struct EmptyLocalInlineBacking
{
};

template <bool Exclusive, InlineValue T, std::size_t Capacity, bool SingleBuild, Integer Count>
[[nodiscard]] std::span<const T> localSnapshotElements(const LocalInlineArray<T, Capacity, SingleBuild>& owner,
                                                       MemoryDomain& memory,
                                                       Count count) noexcept
{
    return owner.template provenSnapshotElements<Exclusive>(memory, count);
}

template <bool Exclusive, InlineValue T, Integer Count>
[[nodiscard]] std::span<const T>
localSnapshotElements(const InlineArray<T>& owner, MemoryDomain& memory, Count count) noexcept
{
    return owner.guardedElements(memory, count);
}

template <bool Exclusive = false, InlineValue T, std::size_t Capacity, bool SingleBuild, Integer Count>
[[nodiscard]] std::span<T> provenLocalMutableElements(LocalInlineArray<T, Capacity, SingleBuild>& array,
                                                      MemoryDomain& memory,
                                                      Count count) noexcept
{
    return array.template provenMutableElements<Exclusive>(memory, count);
}

template <bool Exclusive = false, InlineValue T, Integer Count>
[[nodiscard]] std::span<T> provenLocalMutableElements(InlineArray<T>& array, MemoryDomain& memory, Count count) noexcept
{
    // A large platform layout can select the ordinary implementation even with a valid compiler plan.
    return array.guardedMutableElements(memory, count);
}

template <bool Metered, InlineValue T, std::size_t Capacity, bool SingleBuild = false>
using ProfiledLocalInlineArray = std::conditional_t<!Metered && LocalInlineArray<T, Capacity, SingleBuild>::kEligible,
                                                    LocalInlineArray<T, Capacity, SingleBuild>,
                                                    InlineArray<T>>;

template <bool Metered, InlineValue T, std::size_t Capacity, bool SingleBuild = false>
using ProfiledLocalInlineBacking = std::conditional_t<!Metered && LocalInlineArray<T, Capacity, SingleBuild>::kEligible,
                                                      typename LocalInlineArray<T, Capacity, SingleBuild>::Backing,
                                                      EmptyLocalInlineBacking>;

template <bool Exclusive = false, InlineValue T, std::size_t Capacity, bool SingleBuild, Integer Size>
[[nodiscard]] std::expected<void, DiagnosticCode>
reserveLocalInlineArray(LocalInlineArray<T, Capacity, SingleBuild>& value,
                        typename LocalInlineArray<T, Capacity, SingleBuild>::Backing& backing,
                        MemoryDomain& memory,
                        Size requested) noexcept
{
    return value.template reserve<Exclusive>(backing, memory, requested);
}

template <bool Exclusive = false, InlineValue T, Integer Size>
[[nodiscard]] std::expected<void, DiagnosticCode>
reserveLocalInlineArray(InlineArray<T>& value, EmptyLocalInlineBacking&, MemoryDomain& memory, Size requested) noexcept
{
    return value.reserve(memory, requested);
}

}
