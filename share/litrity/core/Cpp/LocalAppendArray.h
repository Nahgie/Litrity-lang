#pragma once

#include "Cpp/ArrayValue.h"
#include "Cpp/ScalarRuntime.h"

#include <array>
#include <ranges>

namespace litrity::cpp_runtime
{

// Only a compiler-proved build-once, then readonly local owner group uses this
// backing. Its real Element array lives before, and longer than, every view.
template <Integer T, std::size_t Capacity> class LocalAppendArray
{
    static_assert(Capacity != 0 && Capacity <= 256 / sizeof(T));

public:
    struct Element
    {
        T value;
    };

    struct Backing
    {
        using value_type = Element;
        std::array<Element, Capacity> elements;
        MemoryDomain* memory = nullptr;
        std::size_t size = 0;
        std::size_t references = 0;

        // Default initialization starts real scalar object lifetimes without
        // filling the unread suffix. Only the published prefix is ever read.
        Backing() noexcept
        {
        }

        void emplace_back(T value) noexcept
        {
            elements.data()[size].value = value;
            ++size;
        }

        template <Integer Counter, typename Map> void appendGenerated(Counter first, Counter limit, Map&& map) noexcept
        {
            const auto count =
                static_cast<std::size_t>(static_cast<std::uint64_t>(limit) - static_cast<std::uint64_t>(first));
            auto* destination = elements.data() + size;
            for (Counter current = first; current < limit; ++current)
            {
                destination->value = map(static_cast<Counter>(current));
                ++destination;
            }
            size += count;
        }
    };

    static constexpr bool kEligible = sizeof(Backing) <= 512;
    static constexpr bool kContainsHostObjects = false;

    LocalAppendArray() noexcept = default;
    LocalAppendArray(const LocalAppendArray&) = delete;
    LocalAppendArray& operator=(const LocalAppendArray&) = delete;

    LocalAppendArray(LocalAppendArray&& other) noexcept
        : storage_(std::exchange(other.storage_, nullptr))
    {
    }

    LocalAppendArray& operator=(LocalAppendArray&& other) noexcept
    {
        if (this != &other)
        {
            release();
            storage_ = std::exchange(other.storage_, nullptr);
        }
        return *this;
    }

    ~LocalAppendArray()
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

    [[nodiscard]] std::expected<LocalAppendArray, DiagnosticCode> clone() const noexcept
    {
        if (storage_ != nullptr)
        {
            if (storage_->references == std::numeric_limits<std::size_t>::max())
            {
                return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
            }
            ++storage_->references;
        }
        LocalAppendArray result;
        result.storage_ = storage_;
        return result;
    }

    template <typename Fill>
    [[nodiscard]] static std::expected<LocalAppendArray, DiagnosticCode>
    create(MemoryDomain&, std::size_t count, Fill&&) noexcept
    {
        if (count != 0)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        return LocalAppendArray{};
    }

    template <Integer Size>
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
        if (!memory.valid() || *count != Capacity || storage_ != nullptr || backing.references != 0)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        backing.memory = &memory;
        backing.size = 0;
        backing.references = 1;
        storage_ = &backing;
        return {};
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> push(MemoryDomain& memory, const T& input) noexcept
    {
        // The proof establishes capacity and unique ownership for every push,
        // including the ordered fallback of the speculative loop emitter.
        if (storage_ == nullptr || storage_->memory != &memory || storage_->references != 1 ||
            storage_->size == Capacity)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        const T value = input;
        storage_->emplace_back(value);
        return {};
    }

    template <Integer Index> [[nodiscard]] std::expected<T, DiagnosticCode> get(Index index) const noexcept
    {
        const auto position = arraySize(index);
        if (!position || *position >= size())
        {
            return std::unexpected(DiagnosticCode::BoundsViolation);
        }
        return storage_->elements.data()[*position].value;
    }

    [[nodiscard]] Backing* guardedAppendElements(MemoryDomain& memory, std::uint64_t count) noexcept
    {
        if (!memory.exclusivelyValid() || storage_ == nullptr || storage_->memory != &memory ||
            storage_->references != 1 || count > Capacity - storage_->size)
        {
            return nullptr;
        }
        return storage_;
    }

    [[nodiscard]] auto guardedReadElements(MemoryDomain& memory) const noexcept
    {
        if (!memory.exclusivelyValid() || storage_ == nullptr || storage_->memory != &memory)
        {
            return std::span<const Element>{};
        }
        return std::span<const Element>(storage_->elements.data(), storage_->size);
    }

private:
    Backing* storage_ = nullptr;

    void release() noexcept
    {
        if (storage_ != nullptr)
        {
            --storage_->references;
        }
    }
};

struct EmptyLocalArrayBacking
{
};

// The closed scalar recurrence is modular even for element types narrower
// than int. Read only the constructed prefix of the real element storage.
template <Integer T, typename Element>
[[nodiscard]] T privateArraySum(const Element* data, std::size_t count, T initial) noexcept
{
    using Unsigned = std::make_unsigned_t<T>;
    using Arithmetic = std::common_type_t<Unsigned, unsigned int>;
    auto sum = static_cast<Unsigned>(initial);
    for (std::size_t index = 0; index < count; ++index)
    {
        sum = static_cast<Unsigned>(static_cast<Arithmetic>(sum) + static_cast<Arithmetic>(data[index].value));
    }
    return static_cast<T>(sum);
}

// The caller admits the same layout, extent and domain as bounded local
// reserve. No operation in either verified loop can call out or fail.
template <Integer T, std::size_t Capacity, Integer Counter, typename Map>
[[nodiscard]] T localMappedArraySum(Counter limit, T initial, Map map) noexcept
{
    std::array<typename LocalAppendArray<T, Capacity>::Element, Capacity> elements;
    for (Counter index = 0; index < limit; ++index)
    {
        elements.data()[static_cast<std::size_t>(index)].value = map(index);
    }
    return privateArraySum(elements.data(), static_cast<std::size_t>(limit), initial);
}

// All mapped elements exist before the read pass. Independent unsigned sums
// preserve the original wrapping recurrence, including for narrow integers.
template <Integer T, std::size_t Count, Integer Counter, typename Map>
[[nodiscard]] T fixedMappedArraySum(T initial, Map map) noexcept
{
    static_assert(Count > 0 && std::in_range<Counter>(Count));
    using Unsigned = std::make_unsigned_t<T>;
    using Arithmetic = std::common_type_t<Unsigned, unsigned int>;
    std::array<T, Count> elements;
    auto* const data = elements.data();
    constexpr std::size_t grouped = Count - Count % 4;

    for (std::size_t i = 0; i < grouped; i += 4)
    {
        data[i] = map(static_cast<Counter>(i));
        data[i + 1] = map(static_cast<Counter>(i + 1));
        data[i + 2] = map(static_cast<Counter>(i + 2));
        data[i + 3] = map(static_cast<Counter>(i + 3));
    }
    for (std::size_t i = grouped; i < Count; ++i)
    {
        data[i] = map(static_cast<Counter>(i));
    }

    Arithmetic first = static_cast<Unsigned>(initial);
    Arithmetic second = 0;
    Arithmetic third = 0;
    Arithmetic fourth = 0;
    for (std::size_t i = 0; i < grouped; i += 4)
    {
        first += static_cast<Unsigned>(data[i]);
        second += static_cast<Unsigned>(data[i + 1]);
        third += static_cast<Unsigned>(data[i + 2]);
        fourth += static_cast<Unsigned>(data[i + 3]);
    }
    for (std::size_t i = grouped; i < Count; ++i)
    {
        first += static_cast<Unsigned>(data[i]);
    }

    return static_cast<T>(static_cast<Unsigned>((first + second) + (third + fourth)));
}

template <Integer T, Integer Counter, typename Map>
[[nodiscard]] std::expected<T, Failure> heapMappedArraySum(MemoryDomain& memory,
                                                           Counter limit,
                                                           T initial,
                                                           Map map,
                                                           Location reserve,
                                                           Location endSnapshot,
                                                           Location endOwner,
                                                           std::uint32_t function) noexcept
{
    const auto count = arraySize(limit);
    if (!count)
    {
        return std::unexpected(Failure{count.error(), reserve, function});
    }
    const auto coldBytes = memory.coldArrayBuildBytes();
    T result = initial;
    {
        // create and reservePrivateEmpty use the same prepareFresh allocation
        // and unwind order. The owner cannot escape into either callback.
        auto owner = DynamicArray<T>::create(
            memory,
            *count,
            [&](auto& elements) noexcept -> std::expected<void, DiagnosticCode>
            {
                using Element = typename std::remove_reference_t<decltype(elements)>::value_type;
                const auto mappedValue = [&](Counter index) noexcept
                {
                    return Element{map(index)};
                };
                auto values = std::views::iota(Counter{0}, limit) | std::views::transform(mappedValue);
                // The completed reserve covers this entire first insertion. Expose that
                // fact at the append so the STL growth path can be eliminated here.
                if (!elements.empty() || elements.capacity() < std::ranges::size(values))
                {
                    return std::unexpected(DiagnosticCode::InternalFailure);
                }
                if (*count <= coldBytes / sizeof(Element))
                {
                    for (Counter index = 0; index < limit; ++index)
                    {
                        elements.emplace_back(map(index));
                    }
                }
                else
                {
                    elements.append_range(values);
                }
                result = privateArraySum(elements.data(), elements.size(), initial);
                return {};
            });
        if (!owner)
        {
            return std::unexpected(Failure{owner.error(), reserve, function});
        }
        // Ending the readonly snapshot cannot free this private owner. Retain
        // its validity check before the last owner's observable deallocations.
        if (!memory.valid())
        {
            return std::unexpected(Failure{DiagnosticCode::InternalFailure, endSnapshot, function});
        }
    }
    if (!memory.valid())
    {
        return std::unexpected(Failure{DiagnosticCode::InternalFailure, endOwner, function});
    }
    return result;
}

template <bool Metered, Integer T, std::size_t Capacity>
using ProfiledLocalAppendArray = std::
    conditional_t<!Metered && LocalAppendArray<T, Capacity>::kEligible, LocalAppendArray<T, Capacity>, DynamicArray<T>>;

template <bool Metered, Integer T, std::size_t Capacity>
using ProfiledLocalArrayBacking = std::conditional_t<!Metered && LocalAppendArray<T, Capacity>::kEligible,
                                                     typename LocalAppendArray<T, Capacity>::Backing,
                                                     EmptyLocalArrayBacking>;

template <Integer T, std::size_t Capacity, Integer Size>
[[nodiscard]] std::expected<void, DiagnosticCode>
reserveLocalArray(LocalAppendArray<T, Capacity>& array,
                  typename LocalAppendArray<T, Capacity>::Backing& backing,
                  MemoryDomain& memory,
                  Size requested) noexcept
{
    return array.reserve(backing, memory, requested);
}

template <Integer T, Integer Size>
[[nodiscard]] std::expected<void, DiagnosticCode>
reserveLocalArray(DynamicArray<T>& array, EmptyLocalArrayBacking&, MemoryDomain& memory, Size requested) noexcept
{
    return array.reserve(memory, requested);
}

// The runtime-extent proof excludes capacity observations and guarantees that
// the private owner receives at most the requested number of pushes. Expose
// only the initialized prefix while using the physical capacity of the array.
template <Integer T, std::size_t Capacity, Integer Size>
[[nodiscard]] std::expected<void, DiagnosticCode>
reserveBoundedLocalArray(LocalAppendArray<T, Capacity>& array,
                         typename LocalAppendArray<T, Capacity>::Backing& backing,
                         MemoryDomain& memory,
                         Size requested) noexcept
{
    const auto count = arraySize(requested);
    if (!count)
    {
        return std::unexpected(count.error());
    }
    if (*count > Capacity)
    {
        return std::unexpected(DiagnosticCode::InternalFailure);
    }
    return array.reserve(backing, memory, *count == 0 ? 0U : Capacity);
}

}
