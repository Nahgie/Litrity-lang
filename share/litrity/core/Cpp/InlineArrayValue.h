#pragma once

#include "Cpp/InlineValue.h"

#include <span>

namespace litrity::cpp_runtime
{

// Contiguous COW storage for immovable inline elements. The standard allocator
// starts an array lifetime without constructing its elements; checked transfers
// construct only the live prefix. No large element travels by value or occupies
// a temporary native-stack slot. A verified result register owns output values.
template <InlineValue T> class InlineArray
{
public:
    static constexpr bool kContainsHostObjects = cpp_runtime::kContainsHostObjects<T>;

    [[nodiscard]] static constexpr std::size_t maximumSize() noexcept
    {
        return std::min<std::size_t>(static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) / sizeof(T),
                                     static_cast<std::size_t>(std::numeric_limits<std::uint64_t>::max()) / sizeof(T));
    }

    template <typename Snapshot>
    [[nodiscard]] std::expected<void, DiagnosticCode> snapshotWorker(Snapshot& snapshot) noexcept
    {
        const auto children = snapshot.children(size());
        if (!children)
        {
            return std::unexpected(children.error());
        }
        if (!ownsStorage(snapshot.memory))
        {
            auto replacement = create(snapshot.memory,
                                      size(),
                                      [&](auto& elements) noexcept -> std::expected<void, DiagnosticCode>
                                      {
                                          for (std::size_t index = 0; index < size(); ++index)
                                          {
                                              const auto copied = elements.appendCopy(storage_->elements[index]);
                                              if (!copied)
                                              {
                                                  return copied;
                                              }
                                          }
                                          return {};
                                      });
            if (!replacement)
            {
                return std::unexpected(replacement.error());
            }
            *this = std::move(*replacement);
        }
        else if constexpr (kContainsHostObjects)
        {
            if (size() != 0 && storage_->references != 1)
            {
                const auto detached = relocate(snapshot.memory, size(), size(), nullptr);
                if (!detached)
                {
                    return detached;
                }
            }
        }
        if constexpr (Snapshot::template kNeedsVisit<T>)
        {
            for (auto index = size(); index != 0; --index)
            {
                const auto prepared = snapshot.visit(storage_->elements[index - 1]);
                if (!prepared)
                {
                    return prepared;
                }
            }
        }
        return {};
    }

    InlineArray() noexcept = default;
    InlineArray(const InlineArray&) = delete;
    InlineArray& operator=(const InlineArray&) = delete;

    InlineArray(InlineArray&& other) noexcept
        : storage_(std::exchange(other.storage_, nullptr))
    {
    }

    InlineArray& operator=(InlineArray&& other) noexcept
    {
        if (this != &other)
        {
            release();
            storage_ = std::exchange(other.storage_, nullptr);
        }
        return *this;
    }

    ~InlineArray()
    {
        release();
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return storage_ == nullptr ? 0 : storage_->size;
    }

    [[nodiscard]] const void* storageIdentity() const noexcept
    {
        return storage_;
    }

    [[nodiscard]] bool ownsStorage(const MemoryDomain& memory) const noexcept
    {
        return storage_ == nullptr || storage_->memory == &memory;
    }

    // Borrow one existing initialized element only for a compiler-proved region
    // with no calls, owner changes, publication, allocation or suspension.
    template <Integer Index> [[nodiscard]] T* guardedMutableElement(MemoryDomain& memory, Index index) noexcept
        requires requires(const T& value) {
            { value.initialized() } noexcept -> std::same_as<bool>;
        }
    {
        const auto position = arraySize(index);
        if (!position || !memory.exclusivelyValid() || !storage_ || storage_->memory != &memory ||
            storage_->references != 1 || *position >= storage_->size)
        {
            return nullptr;
        }
        auto* element = storage_->elements + *position;
        return element->initialized() ? element : nullptr;
    }

    // Compiler-proved scalar loops may borrow this existing unique buffer.
    // Rejection has no effects: the caller must execute its original checked
    // path. It also proves no owner/alias mutation, callbacks or lifetime end
    // while using the span; this observation does not grant those guarantees.
    template <Integer Count>
    [[nodiscard]] std::span<T> guardedMutableElements(MemoryDomain& memory, Count requested) noexcept
        requires requires(const T& value) {
            { value.initialized() } noexcept -> std::same_as<bool>;
        }
    {
        if (!memory.exclusivelyValid() || storage_ == nullptr || storage_->size == 0 || storage_->memory != &memory ||
            storage_->references != 1)
        {
            return {};
        }
        const auto count = arraySize(requested);
        if (!count || *count == 0 || *count > storage_->size)
        {
            return {};
        }
        for (std::size_t index = 0; index < *count; ++index)
        {
            if (!storage_->elements[index].initialized())
            {
                return {};
            }
        }
        return {storage_->elements, *count};
    }

    // A compiler-proved read-only region keeps its original snapshot owner.
    // Shared value storage is stable: the selected body cannot mutate an owner,
    // call, allocate, retire storage or change domain state. A failed gate has
    // no effects and leaves every original check and failure order in place.
    template <Integer Count>
    [[nodiscard]] std::span<const T> guardedElements(MemoryDomain& memory, Count requested) const noexcept
        requires requires(const T& value) {
            { value.initialized() } noexcept -> std::same_as<bool>;
        }
    {
        if (!memory.exclusivelyValid() || storage_ == nullptr || storage_->size == 0 || storage_->memory != &memory)
        {
            return {};
        }
        const auto count = arraySize(requested);
        if (!count || *count == 0 || *count > storage_->size)
        {
            return {};
        }
        for (std::size_t index = 0; index < *count; ++index)
        {
            if (!storage_->elements[index].initialized())
            {
                return {};
            }
        }
        return {storage_->elements, *count};
    }

    [[nodiscard]] std::size_t referenceCount() const noexcept
    {
        return storage_ ? storage_->references : 0;
    }

    [[nodiscard]] std::size_t capacity() const noexcept
    {
        return storage_ == nullptr ? 0 : decodedCapacity(storage_->capacity);
    }

    [[nodiscard]] std::expected<InlineArray, DiagnosticCode> clone() const noexcept
    {
        if (storage_ != nullptr)
        {
            if (storage_->references == std::numeric_limits<std::size_t>::max())
            {
                return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
            }
            ++storage_->references;
        }
        InlineArray result;
        result.storage_ = storage_;
        return result;
    }

    template <typename Fill>
    [[nodiscard]] static std::expected<InlineArray, DiagnosticCode>
    create(MemoryDomain& memory, std::size_t count, Fill&& fill) noexcept
    {
        static_assert(std::is_nothrow_invocable_r_v<std::expected<void, DiagnosticCode>, Fill&, InlineArray&>);
        auto result = allocate(memory, count);
        if (!result || count == 0)
        {
            return result;
        }
        const auto filled = fill(*result);
        if (!filled)
        {
            return std::unexpected(filled.error());
        }
        if (result->size() != count)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        return result;
    }

    // Used by the static literal initializer, after capacity has been charged.
    [[nodiscard]] std::expected<void, DiagnosticCode> appendCopy(const T& value) noexcept
    {
        if (storage_ == nullptr || storage_->references != 1 || size() == capacity())
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        const auto added = constructValueCopy(storage_->elements + size(), value);
        if (added)
        {
            ++storage_->size;
        }
        return added;
    }

    // A joined task result has a single consumer. Construct directly in the
    // reserved destination, preserving the ordinary checked inline move path.
    [[nodiscard]] std::expected<void, DiagnosticCode> appendMove(T& value) noexcept
    {
        if (storage_ == nullptr || storage_->references != 1 || size() == capacity())
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        const auto added = constructValueMove(storage_->elements + size(), value);
        if (added)
        {
            ++storage_->size;
        }
        return added;
    }

    // This is used only while constructing a fresh, uniquely owned array.
    // Publishing the prefix first makes every failure path destructible without
    // moving a potentially large inline element through temporary storage.
    [[nodiscard]] std::expected<T*, DiagnosticCode> appendConstruct() noexcept
    {
        if (storage_ == nullptr || storage_->references != 1 || size() == capacity())
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        auto* value = ::new (static_cast<void*>(storage_->elements + size())) T;
        ++storage_->size;
        return value;
    }

    template <Integer Index> [[nodiscard]] std::expected<const T*, DiagnosticCode> element(Index index) const noexcept
    {
        const auto position = checkedIndex(index, DiagnosticCode::BoundsViolation);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        return storage_->elements + *position;
    }

    template <Integer Index>
    [[nodiscard]] std::expected<void, DiagnosticCode> copyElementTo(Index index, T& destination) const noexcept
    {
        const auto source = element(index);
        if (!source)
        {
            return std::unexpected(source.error());
        }
        return destination.copyFrom(**source);
    }

    template <Integer Index>
    [[nodiscard]] std::expected<T*, DiagnosticCode> mutableElement(MemoryDomain& memory, Index index) noexcept
    {
        const auto position = checkedIndex(index, DiagnosticCode::BoundsViolation);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        if (!ownsStorage(memory))
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        if (storage_->references != 1)
        {
            const auto detached = relocate(memory, size(), size(), nullptr);
            if (!detached)
            {
                return std::unexpected(detached.error());
            }
        }
        return storage_->elements + *position;
    }

    template <Integer Index>
    [[nodiscard]] std::expected<void, DiagnosticCode> set(MemoryDomain& memory, Index index, const T& input) noexcept
    {
        const auto position = checkedIndex(index, DiagnosticCode::BoundsViolation);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        if (!ownsStorage(memory))
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        if (storage_->references == 1)
        {
            return storage_->elements[*position].copyFrom(input);
        }
        auto replacement = allocate(memory, size());
        if (!replacement)
        {
            return std::unexpected(replacement.error());
        }
        for (std::size_t current = 0; current < size(); ++current)
        {
            // Copy the replacement directly, without cloning the overwritten
            // element or making a second temporary snapshot of the input.
            const auto copied = replacement->appendCopy(current == *position ? input : storage_->elements[current]);
            if (!copied)
            {
                return copied;
            }
        }
        *this = std::move(*replacement);
        return {};
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> push(MemoryDomain& memory, const T& value) noexcept
    {
        if (size() == maximumSize())
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        if (!ownsStorage(memory))
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        if (storage_ != nullptr && storage_->references == 1 && size() < capacity())
        {
            // One append owns its failed partial construction and only advances
            // size on success. No resize loop or prefix rollback is needed.
            return appendCopy(value);
        }
        return resize(memory, size() + 1, value);
    }

    // Input is a distinct prepared owner, never an element of this array. A
    // failed shared replacement may consume it; the published array stays intact.
    template <Integer Index>
    [[nodiscard]] std::expected<void, DiagnosticCode> setOwned(MemoryDomain& memory, Index index, T&& input) noexcept
    {
        const auto position = checkedIndex(index, DiagnosticCode::BoundsViolation);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        if (!ownsStorage(memory))
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        if (storage_->references == 1)
        {
            return storage_->elements[*position].moveFrom(input);
        }
        auto replacement = allocate(memory, size());
        if (!replacement)
        {
            return std::unexpected(replacement.error());
        }
        for (std::size_t current = 0; current < size(); ++current)
        {
            auto* destination = replacement->storage_->elements + current;
            const auto transferred = current == *position
                                         ? constructValueMove(destination, input)
                                         : constructValueCopy(destination, storage_->elements[current]);
            if (!transferred)
            {
                return transferred;
            }
            ++replacement->storage_->size;
        }
        *this = std::move(*replacement);
        return {};
    }

    template <Integer Size>
    [[nodiscard]] std::expected<void, DiagnosticCode> reserve(MemoryDomain& memory, Size requested) noexcept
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
        return relocate(memory, *count, size(), nullptr);
    }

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
        if (*count == 0)
        {
            clear();
            return {};
        }
        if (!ownsStorage(memory))
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        if (storage_ != nullptr && storage_->references == 1 && *count <= capacity())
        {
            if (*count < size())
            {
                storage_->truncate(*count);
                return {};
            }
            const auto original = size();
            while (size() < *count)
            {
                const auto copied = appendCopy(fill);
                if (!copied)
                {
                    storage_->truncate(original);
                    return copied;
                }
            }
            return {};
        }
        const auto current = capacity();
        const auto grown = current + std::min(current / 2 + 1, maximumSize() - current);
        return relocate(memory, *count > current ? std::max<std::size_t>(*count, grown) : *count, *count, &fill);
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> popTo(MemoryDomain& memory, T& destination) noexcept
    {
        if (size() == 0)
        {
            return std::unexpected(DiagnosticCode::EmptyArrayPop);
        }
        return removeTo(memory, size() - 1, destination);
    }

    // Destination is an independent live register, never an element borrow.
    // This is the same verified result-ownership precondition as inline returns.
    template <Integer Index>
    [[nodiscard]] std::expected<void, DiagnosticCode>
    removeTo(MemoryDomain& memory, Index index, T& destination) noexcept
    {
        const auto position = checkedIndex(index, DiagnosticCode::InvalidArrayIndex);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        if (!ownsStorage(memory))
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        if (storage_->references == 1)
        {
            const auto transferred = destination.moveFrom(storage_->elements[*position]);
            if (!transferred)
            {
                return transferred;
            }
            for (auto current = *position; current + 1 < size(); ++current)
            {
                const auto shifted = storage_->elements[current].moveFrom(storage_->elements[current + 1]);
                if (!shifted)
                {
                    return shifted;
                }
            }
            storage_->truncate(size() - 1);
            return {};
        }
        const auto copied = destination.copyFrom(storage_->elements[*position]);
        if (!copied)
        {
            return copied;
        }
        auto replacement = allocate(memory, size() - 1);
        if (!replacement)
        {
            return std::unexpected(replacement.error());
        }
        for (std::size_t current = 0; current < size(); ++current)
        {
            if (current == *position)
            {
                continue;
            }
            const auto retained = replacement->appendCopy(storage_->elements[current]);
            if (!retained)
            {
                return retained;
            }
        }
        *this = std::move(*replacement);
        return {};
    }

    void clear() noexcept
    {
        if (storage_ == nullptr)
        {
            return;
        }
        if (storage_->references == 1)
        {
            storage_->truncate(0);
        }
        else
        {
            release();
            storage_ = nullptr;
        }
    }

private:
    friend struct ArrayAlgorithmAccess<InlineArray>;
    static constexpr std::size_t kCombinedTag = std::size_t{1} << (std::numeric_limits<std::size_t>::digits - 1);
    static constexpr bool kCanTagCapacity = maximumSize() < kCombinedTag;
    static constexpr std::size_t kMaximumCombinedPayload = 256;

    [[nodiscard]] static constexpr std::size_t decodedCapacity(std::size_t value) noexcept
    {
        if constexpr (kCanTagCapacity)
        {
            return value & ~kCombinedTag;
        }
        else
        {
            return value;
        }
    }

    [[nodiscard]] static constexpr bool combinedCapacity(std::size_t value) noexcept
    {
        if constexpr (kCanTagCapacity)
        {
            return (value & kCombinedTag) != 0;
        }
        else
        {
            return false;
        }
    }

    struct Storage
    {
        MemoryDomain* memory;
        T* elements = nullptr;
        std::size_t size = 0;
        std::size_t capacity = 0;
        std::size_t references = 1;

        explicit Storage(MemoryDomain& domain) noexcept
            : memory(&domain)
        {
        }

        ~Storage()
        {
            truncate(0);
            if (elements != nullptr && !combinedCapacity(capacity))
            {
                std::pmr::polymorphic_allocator<T>(memory).deallocate(elements, capacity);
            }
        }

        void truncate(std::size_t count) noexcept
        {
            while (size > count)
            {
                std::destroy_at(elements + --size);
            }
        }
    };

    // This view owns no storage and never calls an upstream allocator. The
    // standard memory_resource::allocate + polymorphic_allocator<T>::allocate
    // operations create the actual T array without constructing spare elements.
    // Only the original MemoryDomain block owner may release this storage.
    class PayloadResource final : public std::pmr::memory_resource
    {
    public:
        explicit PayloadResource(void* buffer) noexcept
            : buffer_(buffer)
        {
        }

    private:
        void* buffer_;

        // This private resource is used by exactly one allocate(capacity) call
        // of polymorphic_allocator<T>. Its live aligned backing region already
        // has capacity * sizeof(T) bytes. Neither resource nor allocator escapes;
        // creating the actual T array constructs no element and calls no user code.
        void* do_allocate(std::size_t, std::size_t) noexcept override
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

    [[nodiscard]] static constexpr std::size_t combinedOffset() noexcept
    {
        return ((sizeof(Storage) + alignof(T) - 1) / alignof(T)) * alignof(T);
    }

    [[nodiscard]] static constexpr std::size_t combinedBytes(std::size_t capacity) noexcept
    {
        return combinedOffset() + capacity * sizeof(T);
    }

    [[nodiscard]] static bool tryAllocateCombined(MemoryDomain& memory, std::size_t capacity, InlineArray& result)
    {
        if constexpr (kCanTagCapacity && sizeof(Storage) <= kMaximumCombinedPayload &&
                      alignof(T) <= kMaximumCombinedPayload && sizeof(T) <= kMaximumCombinedPayload)
        {
            if (capacity > kMaximumCombinedPayload / sizeof(T))
            {
                return false;
            }
            if constexpr (kMaximumCombinedPayload / sizeof(T) < std::numeric_limits<std::size_t>::digits)
            {
                constexpr auto eligibleCapacities = []() constexpr
                {
                    std::size_t mask = 0;
                    for (std::size_t count = 0; count <= kMaximumCombinedPayload / sizeof(T); ++count)
                    {
                        const auto separateCharge = MemoryDomain::allocationBytes(sizeof(Storage)) +
                                                    MemoryDomain::allocationBytes(count * sizeof(T));
                        if (MemoryDomain::allocationBytes(combinedBytes(count)) == separateCharge)
                        {
                            mask |= std::size_t{1} << count;
                        }
                    }
                    return mask;
                }();
                // The capacity bound above keeps every shift inside one word.
                if ((eligibleCapacities & (std::size_t{1} << capacity)) == 0)
                {
                    return false;
                }
            }
            else
            {
                const auto payload = capacity * sizeof(T);
                const auto separateCharge =
                    MemoryDomain::allocationBytes(sizeof(Storage)) + MemoryDomain::allocationBytes(payload);
                if (MemoryDomain::allocationBytes(combinedBytes(capacity)) != separateCharge)
                {
                    return false;
                }
            }
            const auto bytes = combinedBytes(capacity);
            constexpr auto alignment = std::max(alignof(Storage), alignof(T));
            auto* allocation = memory.allocate(bytes, alignment);
            // The original second allocation observed a poisoned first callback.
            // Keep that observation before any header/element construction.
            if (!memory.valid())
            {
                memory.deallocate(allocation, bytes, alignment);
                throw runtime::OperationFailure{runtime::OperationFailureKind::InternalFailure,
                                                "allocator cleanup failed"};
            }
            auto* buffer = ::new (allocation) std::byte[bytes];
            if (buffer == nullptr)
            {
                memory.deallocate(allocation, bytes, alignment);
                throw std::bad_alloc{};
            }
            result.storage_ = std::construct_at(static_cast<Storage*>(allocation), memory);
            result.storage_->capacity = kCombinedTag | capacity;
            // An array is an implicit-lifetime type even when its element type
            // is not. memory_resource::allocate creates the array; ordinary
            // live-prefix operations still construct and destroy each element.
            // This performs no representation read or extra allocation.
            PayloadResource payloadResource(buffer + combinedOffset());
            result.storage_->elements = std::pmr::polymorphic_allocator<T>(&payloadResource).allocate(capacity);
            return true;
        }
        else
        {
            return false;
        }
    }

    // Growth snapshots the added suffix before moving a possibly aliased old
    // element. This guard owns that second constructed interval until the
    // ordinary prefix catches up; failure destroys each interval exactly once.
    struct Suffix
    {
        T* values;
        std::size_t count = 0;

        ~Suffix()
        {
            while (count != 0)
            {
                std::destroy_at(values + --count);
            }
        }
    };

    static_assert(std::is_nothrow_default_constructible_v<T> && std::is_nothrow_destructible_v<T>);
    Storage* storage_ = nullptr;

    template <Integer Index>
    [[nodiscard]] std::expected<std::size_t, DiagnosticCode> checkedIndex(Index index,
                                                                          DiagnosticCode failure) const noexcept
    {
        const auto position = arraySize(index, failure);
        if (!position || *position >= size())
        {
            return std::unexpected(failure);
        }
        return *position;
    }

    [[nodiscard]] static std::expected<InlineArray, DiagnosticCode> allocate(MemoryDomain& memory,
                                                                             std::size_t capacity) noexcept
    {
        if (capacity > maximumSize())
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        return containAllocation(
            [&]() -> std::expected<InlineArray, DiagnosticCode>
            {
                InlineArray result;
                if (capacity != 0)
                {
                    if (tryAllocateCombined(memory, capacity, result))
                    {
                        return result;
                    }
                    auto* allocation = memory.allocate(sizeof(Storage), alignof(Storage));
                    result.storage_ = std::construct_at(static_cast<Storage*>(allocation), memory);
                    result.storage_->elements = std::pmr::polymorphic_allocator<T>(&memory).allocate(capacity);
                    result.storage_->capacity = capacity;
                }
                return result;
            });
    }

    [[nodiscard]] std::expected<void, DiagnosticCode>
    relocate(MemoryDomain& memory, std::size_t capacity, std::size_t count, const T* fill) noexcept
    {
        const auto sourceSize = size();
        if (!ownsStorage(memory) || capacity < count || (count > sourceSize && fill == nullptr))
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        const auto retained = std::min(count, sourceSize);
        auto replacement = allocate(memory, capacity);
        if (!replacement)
        {
            return std::unexpected(replacement.error());
        }
        auto* destination = replacement->storage_ == nullptr ? nullptr : replacement->storage_->elements;
        Suffix suffix{destination == nullptr ? nullptr : destination + retained};
        if (fill != nullptr)
        {
            while (retained + suffix.count < count)
            {
                const auto copied = constructValueCopy(suffix.values + suffix.count, *fill);
                if (!copied)
                {
                    return copied;
                }
                ++suffix.count;
            }
        }
        for (std::size_t index = 0; index < retained; ++index)
        {
            const auto transferred = storage_->references == 1
                                         ? constructValueMove(destination + index, storage_->elements[index])
                                         : constructValueCopy(destination + index, storage_->elements[index]);
            if (!transferred)
            {
                return transferred;
            }
            ++replacement->storage_->size;
        }
        if (replacement->storage_ != nullptr)
        {
            replacement->storage_->size = count;
        }
        suffix.count = 0;
        *this = std::move(*replacement);
        return {};
    }

    void release() noexcept
    {
        if (storage_ != nullptr && --storage_->references == 0)
        {
            auto* memory = storage_->memory;
            void* allocation = static_cast<void*>(storage_);
            const auto combined = combinedCapacity(storage_->capacity);
            const auto bytes = combined ? combinedBytes(decodedCapacity(storage_->capacity)) : sizeof(Storage);
            const auto alignment = combined ? std::max(alignof(Storage), alignof(T)) : alignof(Storage);
            std::destroy_at(storage_);
            memory->deallocate(allocation, bytes, alignment);
        }
    }
};

template <InlineValue T>
[[nodiscard]] std::expected<void, DiagnosticCode> appendArrayElement(InlineArray<T>& elements, const T& input) noexcept
{
    return elements.appendCopy(input);
}

template <InlineValue T, typename Source>
[[nodiscard]] std::expected<void, DiagnosticCode> copyArrayElements(InlineArray<T>& elements,
                                                                    const Source& source) noexcept
{
    for (std::size_t index = 0; index < source.size(); ++index)
    {
        const auto value = source.element(index);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        const auto copied = elements.appendCopy(**value);
        if (!copied)
        {
            return copied;
        }
    }
    return {};
}

}
