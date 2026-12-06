#pragma once

#include "Cpp/ArrayValue.h"

#include <array>
#include <memory>

namespace litrity::cpp_runtime
{

// Admitted only for a compiler-proved closed owner group.
// Every nonempty owner has exactly Capacity elements; no owner escapes, changes
// extent, exposes a reference, invokes callbacks or crosses another function.
template <Integer T, std::size_t Capacity> class BoundedCowArray
{
    static_assert(Capacity != 0 && Capacity <= 256 / sizeof(T));

    struct Element
    {
        T value;
    };

    enum class Lifetime : std::size_t
    {
        Domain,
        Frame
    };

    struct Storage
    {
        MemoryDomain* memory;
        Element* elements = nullptr;
        std::size_t size = 0;
        Lifetime lifetime = Lifetime::Domain;
        std::size_t references = 1;

        explicit Storage(MemoryDomain* domain) noexcept
            : memory(domain)
        {
        }
    };

    class PayloadResource final : public std::pmr::memory_resource
    {
    public:
        explicit PayloadResource(void* buffer) noexcept
            : buffer_(buffer)
        {
        }

    private:
        void* buffer_;

        void* do_allocate(std::size_t, std::size_t) override
        {
            return buffer_;
        }

        void do_deallocate(void*, std::size_t, std::size_t) noexcept override
        {
        }

        bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override
        {
            return this == &other;
        }
    };

    static constexpr auto kOffset = ((sizeof(Storage) + alignof(Element) - 1) / alignof(Element)) * alignof(Element);
    static constexpr auto kBytes = kOffset + Capacity * sizeof(Element);
    static constexpr auto kAlignment = std::max(alignof(Storage), alignof(Element));
    Storage* storage_ = nullptr;

public:
    // The emitter declares one slot before all owners in a closed function.
    // A cloned or moved array keeps the slot until the final owner releases it.
    class Scratch
    {
        friend class BoundedCowArray;
        std::array<Element, Capacity> elements_;
        Storage storage_{nullptr};

    public:
        Scratch() noexcept
        {
            storage_.elements = elements_.data();
            storage_.size = Capacity;
            storage_.lifetime = Lifetime::Frame;
            storage_.references = 0;
        }

        Scratch(const Scratch&) = delete;
        Scratch& operator=(const Scratch&) = delete;
    };

    static constexpr bool kEligible = DynamicArray<T>::storageCharge(Capacity) != 0 &&
                                      MemoryDomain::allocationBytes(kBytes) == DynamicArray<T>::storageCharge(Capacity);
    static constexpr bool kContainsHostObjects = false;

    BoundedCowArray() noexcept = default;
    BoundedCowArray(const BoundedCowArray&) = delete;
    BoundedCowArray& operator=(const BoundedCowArray&) = delete;

    BoundedCowArray(BoundedCowArray&& other) noexcept
        : storage_(std::exchange(other.storage_, nullptr))
    {
    }

    BoundedCowArray& operator=(BoundedCowArray&& other) noexcept
    {
        if (this != &other)
        {
            release();
            storage_ = std::exchange(other.storage_, nullptr);
        }
        return *this;
    }

    ~BoundedCowArray()
    {
        release();
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        // Allocation is private until every element has been constructed.
        return storage_ == nullptr ? 0 : Capacity;
    }

    [[nodiscard]] std::size_t capacity() const noexcept
    {
        return storage_ == nullptr ? 0 : Capacity;
    }

    [[nodiscard]] const void* storageIdentity() const noexcept
    {
        return storage_;
    }

    [[nodiscard]] std::size_t referenceCount() const noexcept
    {
        return storage_ == nullptr ? 0 : storage_->references;
    }

    [[nodiscard]] std::expected<BoundedCowArray, DiagnosticCode> clone() const noexcept
    {
        if (storage_ != nullptr)
        {
            if (storage_->references == std::numeric_limits<std::size_t>::max())
            {
                return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
            }
            ++storage_->references;
        }
        BoundedCowArray result;
        result.storage_ = storage_;
        return result;
    }

    template <typename Fill>
    [[nodiscard]] static std::expected<BoundedCowArray, DiagnosticCode>
    create(MemoryDomain&, std::size_t count, Fill&&) noexcept
    {
        // The compiler admits only an empty ArrayLiteral for this owner group.
        if (count != 0)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        return BoundedCowArray{};
    }

    template <Integer Index> [[nodiscard]] std::expected<T, DiagnosticCode> get(Index index) const noexcept
    {
        const auto position = checkedIndex(index);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        return storage_->elements[*position].value;
    }

    template <Integer Index>
    [[nodiscard]] std::expected<void, DiagnosticCode> set(MemoryDomain& memory, Index index, const T& input) noexcept
    {
        return assign(nullptr, memory, index, input);
    }

    template <Integer Index>
    [[nodiscard]] std::expected<void, DiagnosticCode>
    setWithScratch(Scratch& scratch, MemoryDomain& memory, Index index, const T& input) noexcept
    {
        return assign(&scratch, memory, index, input);
    }

private:
    template <Integer Index>
    [[nodiscard]] std::expected<void, DiagnosticCode>
    assign(Scratch* scratch, MemoryDomain& memory, Index index, const T& input) noexcept
    {
        const auto position = checkedIndex(index);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        const T value = input;
        if (storage_->memory != &memory)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        if (storage_->references == 1)
        {
            storage_->elements[*position].value = value;
            return {};
        }
        if (scratch != nullptr && scratch->storage_.references == 0 && memory.permitsBoundedLocalReserve())
        {
            std::copy_n(storage_->elements, Capacity, scratch->elements_.data());
            scratch->elements_[*position].value = value;
            scratch->storage_.memory = &memory;
            scratch->storage_.references = 1;
            // The old storage is shared, so releasing this owner cannot call out.
            --storage_->references;
            storage_ = &scratch->storage_;
            return {};
        }
        return detachAndSet(memory, *position, value);
    }

    [[nodiscard]] std::expected<void, DiagnosticCode>
    detachAndSet(MemoryDomain& memory, std::size_t position, T value) noexcept
    {
        auto replacement = allocate(memory);
        if (!replacement)
        {
            return std::unexpected(replacement.error());
        }
        std::uninitialized_copy_n(storage_->elements, Capacity, replacement->storage_->elements);
        replacement->storage_->size = Capacity;
        replacement->storage_->elements[position].value = value;
        *this = std::move(*replacement);
        return {};
    }

public:
    template <Integer Size>
    [[nodiscard]] std::expected<void, DiagnosticCode>
    resize(MemoryDomain& memory, Size requested, const T& fill) noexcept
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
        // Only the initial empty-to-Capacity resize is admitted by the proof.
        if (*count != Capacity || storage_ != nullptr)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        auto replacement = allocate(memory);
        if (!replacement)
        {
            return std::unexpected(replacement.error());
        }
        const Element value{fill};
        std::uninitialized_fill_n(replacement->storage_->elements, Capacity, value);
        replacement->storage_->size = Capacity;
        *this = std::move(*replacement);
        return {};
    }

    [[nodiscard]] auto guardedUniqueElements(MemoryDomain& memory) noexcept
    {
        if (!memory.exclusivelyValid() || storage_ == nullptr || storage_->memory != &memory ||
            storage_->references != 1)
        {
            return std::span<Element>{};
        }
        return std::span<Element>(storage_->elements, Capacity);
    }

    [[nodiscard]] auto guardedReadElements(MemoryDomain& memory) const noexcept
    {
        if (!memory.exclusivelyValid() || storage_ == nullptr || storage_->memory != &memory)
        {
            return std::span<const Element>{};
        }
        return std::span<const Element>(storage_->elements, Capacity);
    }

private:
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

    [[nodiscard]] static std::expected<BoundedCowArray, DiagnosticCode> allocate(MemoryDomain& memory) noexcept
    {
        static_assert(kEligible);
        return containAllocation(
            [&]() -> std::expected<BoundedCowArray, DiagnosticCode>
            {
                auto* allocation = memory.allocate(kBytes, kAlignment);
                if (!memory.valid())
                {
                    memory.deallocate(allocation, kBytes, kAlignment);
                    return std::unexpected(DiagnosticCode::InternalFailure);
                }
                auto* buffer = ::new (allocation) std::byte[kBytes];
                BoundedCowArray result;
                result.storage_ = std::construct_at(static_cast<Storage*>(allocation), &memory);
                PayloadResource resource(buffer + kOffset);
                result.storage_->elements = std::pmr::polymorphic_allocator<Element>(&resource).allocate(Capacity);
                return result;
            });
    }

    void release() noexcept
    {
        if (storage_ != nullptr && --storage_->references == 0 && storage_->lifetime == Lifetime::Domain)
        {
            auto* memory = storage_->memory;
            if (storage_->size != 0)
            {
                std::destroy_n(storage_->elements, storage_->size);
            }
            std::destroy_at(storage_);
            memory->deallocate(storage_, kBytes, kAlignment);
        }
    }
};

template <Integer T, std::size_t Capacity>
using ProvenCapacityScalarArray =
    std::conditional_t<BoundedCowArray<T, Capacity>::kEligible, BoundedCowArray<T, Capacity>, DynamicArray<T>>;

template <bool Metered, Integer T, std::size_t Capacity>
using ProfiledCowArray = std::conditional_t<Metered, DynamicArray<T>, ProvenCapacityScalarArray<T, Capacity>>;

struct EmptyCowScratch
{
};

template <bool Metered, Integer T, std::size_t Capacity>
using ProfiledCowScratch = std::conditional_t<!Metered && BoundedCowArray<T, Capacity>::kEligible,
                                              typename BoundedCowArray<T, Capacity>::Scratch,
                                              EmptyCowScratch>;

template <typename Array, typename Scratch, Integer Index, Integer T>
[[nodiscard]] std::expected<void, DiagnosticCode>
setWithCowScratch(Array& array, Scratch& scratch, MemoryDomain& memory, Index index, T value) noexcept
{
    if constexpr (std::same_as<Scratch, EmptyCowScratch>)
    {
        return array.set(memory, index, value);
    }
    else
    {
        return array.setWithScratch(scratch, memory, index, value);
    }
}

}
