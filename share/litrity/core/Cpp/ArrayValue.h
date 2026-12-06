#pragma once

#include "Cpp/StringValue.h"

#include <span>
#include <string_view>
#include <utility>
#include <iterator>
#include <vector>

namespace litrity::cpp_runtime
{

template <typename Array> struct NativeArrayAccess;
template <typename Array> struct ArrayAlgorithmAccess;

template <typename T>
inline constexpr bool kContainsHostObjects = []() constexpr
{
    if constexpr (requires { T::kContainsHostObjects; })
    {
        return T::kContainsHostObjects;
    }
    else
    {
        return false;
    }
}();

template <typename T> [[nodiscard]] std::expected<T, DiagnosticCode> cloneElement(const T& value) noexcept
{
    if constexpr (requires { value.clone(); })
    {
        return value.clone();
    }
    else
    {
        static_assert(std::is_nothrow_copy_constructible_v<T>);
        return value;
    }
}

template <Integer T>
[[nodiscard]] std::expected<std::size_t, DiagnosticCode>
arraySize(T value, DiagnosticCode failure = DiagnosticCode::BoundsViolation) noexcept
{
    if constexpr (std::is_signed_v<T>)
    {
        if (value < 0)
        {
            return std::unexpected(failure);
        }
    }
    const auto size = static_cast<std::uint64_t>(value);
    if (size > std::numeric_limits<std::size_t>::max())
    {
        return std::unexpected(failure);
    }
    return static_cast<std::size_t>(size);
}

template <typename Elements, typename T>
[[nodiscard]] std::expected<void, DiagnosticCode> appendArrayElement(Elements& elements, const T& input) noexcept
{
    return containAllocation(
        [&]() -> std::expected<void, DiagnosticCode>
        {
            auto value = cloneElement(input);
            if (!value)
            {
                return std::unexpected(value.error());
            }
            elements.emplace_back(std::move(*value));
            return {};
        });
}

// Thread-confined, typed contiguous storage. Projected borrows follow the live
// array root; executor transfer still requires a separate ownership boundary.
template <typename T> class DynamicArray
{
public:
    static constexpr bool kContainsHostObjects = cpp_runtime::kContainsHostObjects<T>;

    [[nodiscard]] static constexpr std::size_t maximumSize() noexcept
    {
        return std::min<std::size_t>(
            static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) / sizeof(Element),
            static_cast<std::size_t>(std::numeric_limits<std::uint64_t>::max()) / sizeof(Element));
    }

    // Compiler-owned layout query for a bounded replacement's charge proof.
    // Zero rejects an unrepresentable request; no STL or Element layout is mirrored.
    [[nodiscard]] static constexpr std::size_t storageCharge(std::size_t count) noexcept
    {
        if (count > maximumSize())
        {
            return 0;
        }
        const auto header = MemoryDomain::allocationBytes(sizeof(Storage));
        const auto elements = MemoryDomain::allocationBytes(count * sizeof(Element));
        return header > std::numeric_limits<std::size_t>::max() - elements ? 0 : header + elements;
    }

    template <typename Snapshot>
    [[nodiscard]] std::expected<void, DiagnosticCode> snapshotWorker(Snapshot& snapshot) noexcept
    {
        const auto children = snapshot.children(size());
        if (!children)
        {
            return std::unexpected(children.error());
        }
        if (storage_ != nullptr && storage_->memory != &snapshot.memory)
        {
            auto replacement = create(snapshot.memory,
                                      size(),
                                      [&](auto& elements) noexcept -> std::expected<void, DiagnosticCode>
                                      {
                                          for (const auto& element : storage_->elements)
                                          {
                                              const auto copied = appendArrayElement(elements, element.value);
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
            if (size() != 0)
            {
                const auto detached = prepare(snapshot.memory);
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
                const auto prepared = snapshot.visit(storage_->elements[index - 1].value);
                if (!prepared)
                {
                    return prepared;
                }
            }
        }
        return {};
    }

    DynamicArray() noexcept = default;
    DynamicArray(const DynamicArray&) = delete;
    DynamicArray& operator=(const DynamicArray&) = delete;

    DynamicArray(DynamicArray&& other) noexcept
        : storage_(std::exchange(other.storage_, nullptr))
    {
    }

    DynamicArray& operator=(DynamicArray&& other) noexcept
    {
        if (this != &other)
        {
            release();
            storage_ = std::exchange(other.storage_, nullptr);
        }
        return *this;
    }

    ~DynamicArray()
    {
        // Keep the empty-owner gate visible even when storage teardown is outlined.
        if (storage_ != nullptr)
        {
            release();
        }
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return storage_ == nullptr ? 0 : storage_->elements.size();
    }

    [[nodiscard]] const void* storageIdentity() const noexcept
    {
        return storage_;
    }

    [[nodiscard]] bool ownsStorage(const MemoryDomain& memory) const noexcept
    {
        return storage_ == nullptr || storage_->memory == &memory;
    }

    [[nodiscard]] std::size_t referenceCount() const noexcept
    {
        return storage_ ? storage_->references : 0;
    }

    [[nodiscard]] std::size_t capacity() const noexcept
    {
        return storage_ == nullptr ? 0 : storage_->elements.capacity();
    }

    [[nodiscard]] std::expected<DynamicArray, DiagnosticCode> clone() const noexcept
    {
        if (storage_ != nullptr)
        {
            if (storage_->references == std::numeric_limits<std::size_t>::max())
            {
                return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
            }
            ++storage_->references;
        }
        DynamicArray result;
        result.storage_ = storage_;
        return result;
    }

    template <typename Fill>
    [[nodiscard]] static std::expected<DynamicArray, DiagnosticCode>
    create(MemoryDomain& memory, std::size_t count, Fill&& fill) noexcept
    {
        static_assert(
            std::is_nothrow_invocable_r_v<std::expected<void, DiagnosticCode>, Fill&, std::pmr::vector<Element>&>);
        if (count == 0)
        {
            return DynamicArray{};
        }
        return containAllocation(
            [&]() -> std::expected<DynamicArray, DiagnosticCode>
            {
                DynamicArray result;
                const auto allocated = result.prepareFresh(memory, count);
                if (!allocated)
                {
                    return std::unexpected(allocated.error());
                }
                // Build directly in final storage, without a stack array of
                // element pointers or values. Failure destroys unpublished data.
                const auto initialized = fill(result.storage_->elements);
                if (!initialized)
                {
                    return std::unexpected(initialized.error());
                }
                if (result.size() != count)
                {
                    return std::unexpected(DiagnosticCode::InternalFailure);
                }
                return result;
            });
    }

    template <Integer Index> [[nodiscard]] std::expected<T, DiagnosticCode> get(Index index) const noexcept
    {
        const auto position = checkedIndex(index, DiagnosticCode::BoundsViolation);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        return cloneElement(storage_->elements[*position].value);
    }

    // Compiler-owned, single-loop view. The caller proves all indices and
    // excludes owner changes, aliases, callbacks and allocation for its extent.
    // A false gate has no side effect or fatal result; the original path remains.
    [[nodiscard]] auto guardedUniqueElements(MemoryDomain& memory) noexcept
        requires(std::is_integral_v<T> && !std::is_const_v<T> && !std::is_volatile_v<T>)
    {
        if (!memory.exclusivelyValid() || storage_ == nullptr || storage_->memory != &memory ||
            storage_->references != 1)
        {
            return std::span<Element>{};
        }
        // Element, not its T subobject, is the real contiguous vector element.
        return std::span<Element>(storage_->elements.data(), storage_->elements.size());
    }

    // The retained snapshot owns these real Element objects for the complete
    // effect-free generated loop. Sharing does not permit mutation of this view.
    [[nodiscard]] auto guardedReadElements(MemoryDomain& memory) const noexcept
        requires((std::is_integral_v<T> || std::same_as<T, String>) && !std::is_const_v<T> && !std::is_volatile_v<T>)
    {
        if (!memory.exclusivelyValid() || storage_ == nullptr || storage_->memory != &memory)
        {
            return std::span<const Element>{};
        }
        return std::span<const Element>(storage_->elements.data(), storage_->elements.size());
    }

    // The caller proves a total, closed loop with at most count pushes.
    // The vector's emplace_back and resize maintain the lifetimes of the admitted elements.
    [[nodiscard]] auto guardedAppendElements(MemoryDomain& memory, std::uint64_t count) noexcept
        requires((std::is_integral_v<T> || std::same_as<T, String>) && !std::is_const_v<T> && !std::is_volatile_v<T>)
    {
        if (!memory.exclusivelyValid() || storage_ == nullptr || storage_->memory != &memory ||
            storage_->references != 1)
        {
            return static_cast<std::pmr::vector<Element>*>(nullptr);
        }
        auto& elements = storage_->elements;
        if (elements.size() > maximumSize() || std::cmp_greater(count, maximumSize() - elements.size()) ||
            std::cmp_greater(count, elements.capacity() - elements.size()))
        {
            return static_cast<std::pmr::vector<Element>*>(nullptr);
        }
        return &elements;
    }

    // Fresh import storage has reserved its full extent before publishing any
    // element. The constructed prefix owns partial managed elements on failure.
    [[nodiscard]] std::expected<T*, DiagnosticCode> appendConstruct() noexcept
    {
        static_assert(std::is_nothrow_default_constructible_v<T>);
        if (storage_ == nullptr || storage_->references != 1 || size() == capacity())
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        return &storage_->elements.emplace_back().value;
    }

    template <Integer Index> [[nodiscard]] std::expected<const T*, DiagnosticCode> element(Index index) const noexcept
    {
        const auto position = checkedIndex(index, DiagnosticCode::BoundsViolation);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        return &storage_->elements[*position].value;
    }

    // Transient resolution for a root-following path. The caller must not retain
    // this pointer across another mutation; persistent borrows store the path.
    template <Integer Index>
    [[nodiscard]] std::expected<T*, DiagnosticCode> mutableElement(MemoryDomain& memory, Index index) noexcept
    {
        const auto position = checkedIndex(index, DiagnosticCode::BoundsViolation);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        if (storage_->references == 1)
        {
            if (storage_->memory != &memory)
            {
                return std::unexpected(DiagnosticCode::InternalFailure);
            }
            // No callback or mutation separates the checked index from this
            // pointer. Unique storage needs neither detachment nor reserve(0).
            return &storage_->elements.data()[*position].value;
        }
        const auto prepared = prepare(memory);
        if (!prepared)
        {
            return std::unexpected(prepared.error());
        }
        return &storage_->elements[*position].value;
    }

    template <Integer Index>
    [[nodiscard]] std::expected<void, DiagnosticCode> set(MemoryDomain& memory, Index index, const T& input) noexcept
    {
        const auto position = checkedIndex(index, DiagnosticCode::BoundsViolation);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        auto value = cloneElement(input);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        if constexpr (std::is_arithmetic_v<T> && !std::is_volatile_v<T>)
        {
            if (storage_->references == 1)
            {
                if (storage_->memory != &memory)
                {
                    return std::unexpected(DiagnosticCode::InternalFailure);
                }
                // The checked index and scalar snapshot precede this store.
                // Neither can call out or invalidate the unique live extent;
                // no allocation, COW preparation or second bounds check is needed.
                storage_->elements.data()[*position].value = std::move(*value);
                return {};
            }
            return prepare(memory, 0, size(), &*value, *position);
        }
        else
        {
            const bool shared = storage_->references != 1;
            const auto prepared = prepare(memory, 0, size(), shared ? &*value : nullptr, *position);
            if (!prepared)
            {
                return prepared;
            }
            if (!shared)
            {
                storage_->elements[*position].value = std::move(*value);
            }
            return {};
        }
    }

    // Internal prepared-value transfer. Input is a distinct temporary and may
    // be consumed during failed replacement construction; the target remains
    // unchanged until preparation commits. Never pass an element of this array.
    template <Integer Index>
    [[nodiscard]] std::expected<void, DiagnosticCode> setOwned(MemoryDomain& memory, Index index, T&& input) noexcept
    {
        const auto position = checkedIndex(index, DiagnosticCode::BoundsViolation);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        const bool shared = storage_->references != 1;
        const auto prepared = prepare(memory, 0, size(), shared ? &input : nullptr, *position);
        if (!prepared)
        {
            return prepared;
        }
        if (!shared)
        {
            storage_->elements[*position].value = std::move(input);
        }
        return {};
    }

    // A generated producer evaluates only total scalar expressions and cannot observe the array.
    // Reserve has already acquired the complete range, so growing its logical size cannot allocate.
    template <typename Produce>
    [[nodiscard]] bool tryAppendIntegerBatch(MemoryDomain& memory, std::uint64_t count, Produce&& produce) noexcept
        requires std::same_as<T, String>
    {
        static_assert(std::is_nothrow_default_constructible_v<Element> && std::is_nothrow_invocable_v<Produce&> &&
                      Integer<std::invoke_result_t<Produce&>>);
        auto* elements = guardedAppendElements(memory, count);
        if (elements == nullptr)
        {
            return false;
        }
        const auto first = elements->size();
        elements->resize(first + static_cast<std::size_t>(count));
        for (auto& element : std::span(*elements).subspan(first))
        {
            element.value.writeFreshBatchInteger(produce());
        }
        return true;
    }

    // Only a fresh integer conversion immediately consumed by this append may
    // use the shortcut. A rejected gate leaves the ordinary conversion, push
    // and lifetime checks to the emitter, in their original order.
    template <Integer Value>
    [[nodiscard]] bool tryAppendInteger(MemoryDomain& memory, Value input) noexcept
        requires std::same_as<T, String>
    {
        if (!memory.exclusivelyValid() || storage_ == nullptr || storage_->memory != &memory ||
            storage_->references != 1 || storage_->elements.size() >= maximumSize() ||
            storage_->elements.size() == storage_->elements.capacity())
        {
            return false;
        }
        // With spare capacity this creates an empty inline String without a
        // callback. Fill that live object's bytes before returning to the caller.
        storage_->elements.emplace_back().value.writeFreshInteger(input);
        return true;
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> push(MemoryDomain& memory, const T& input) noexcept
    {
        if constexpr (std::is_arithmetic_v<T> && !std::is_volatile_v<T>)
        {
            if (storage_ != nullptr && storage_->references == 1 &&
                storage_->elements.size() < storage_->elements.capacity())
            {
                if (size() == maximumSize())
                {
                    return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
                }
                // Preserve the original snapshot before the domain check. With
                // spare capacity this typed construction cannot allocate, throw
                // or call out, so no exception-containment boundary is needed.
                T value = input;
                if (storage_->memory != &memory)
                {
                    return std::unexpected(DiagnosticCode::InternalFailure);
                }
                storage_->elements.emplace_back(std::move(value));
                return {};
            }
        }
        else if constexpr (std::same_as<T, String>)
        {
            const auto count = size();
            if (count == maximumSize())
            {
                return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
            }
            // String cloning cannot allocate or call out, and changes only its
            // own header count. Capture aliases before either insertion path,
            // preserving clone failure before the original domain check.
            auto cloned = input.clone();
            if (!cloned)
            {
                return std::unexpected(cloned.error());
            }
            if (storage_ != nullptr && storage_->references == 1 && count < storage_->elements.capacity())
            {
                if (storage_->memory != &memory)
                {
                    return std::unexpected(DiagnosticCode::InternalFailure);
                }
                // Spare capacity and String's noexcept move make preparation
                // and its allocation-containment boundary unnecessary here.
                storage_->elements.emplace_back(std::move(*cloned));
                return {};
            }
            return containAllocation(
                [&]() -> std::expected<void, DiagnosticCode>
                {
                    // Move ownership inside containment before any callback or
                    // failure, preserving destruction before exception mapping.
                    String captured(std::move(*cloned));
                    const auto prepared = preparePush(memory);
                    if (!prepared)
                    {
                        return prepared;
                    }
                    storage_->elements.emplace_back(std::move(captured));
                    return {};
                });
        }
        if constexpr (!std::same_as<T, String>)
        {
            return containAllocation(
                [&]() -> std::expected<void, DiagnosticCode>
                {
                    if (size() == maximumSize())
                    {
                        return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
                    }
                    auto value = cloneElement(input);
                    if (!value)
                    {
                        return std::unexpected(value.error());
                    }
                    const auto prepared = preparePush(memory);
                    if (!prepared)
                    {
                        return prepared;
                    }
                    storage_->elements.emplace_back(std::move(*value));
                    return {};
                });
        }
    }

    [[nodiscard]] std::expected<T, DiagnosticCode> pop(MemoryDomain& memory) noexcept
    {
        if (size() == 0)
        {
            return std::unexpected(DiagnosticCode::EmptyArrayPop);
        }
        const auto prepared = prepare(memory);
        if (!prepared)
        {
            return std::unexpected(prepared.error());
        }
        T result(std::move(storage_->elements.back().value));
        storage_->elements.pop_back();
        return result;
    }

    template <Integer Index>
    [[nodiscard]] std::expected<T, DiagnosticCode> remove(MemoryDomain& memory, Index index) noexcept
    {
        const auto position = checkedIndex(index, DiagnosticCode::InvalidArrayIndex);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        const auto prepared = prepare(memory);
        if (!prepared)
        {
            return std::unexpected(prepared.error());
        }
        auto& elements = storage_->elements;
        T result(std::move(elements[*position].value));
        elements.erase(elements.begin() + static_cast<std::ptrdiff_t>(*position));
        return result;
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
        return prepare(memory, *count);
    }

    // Compiler-only. A closed local has no published alias and is empty at
    // its sole reserve. Allocator callbacks cannot replace this receiver.
    template <bool Metered, Integer Size>
    [[nodiscard]] std::expected<void, DiagnosticCode> reservePrivateEmpty(MemoryDomain& memory, Size requested) noexcept
    {
        if constexpr (Metered)
        {
            return reserve(memory, requested);
        }
        const auto count = arraySize(requested);
        if (!count)
        {
            return std::unexpected(count.error());
        }
        if (*count == 0)
        {
            return {};
        }
        return prepareFresh(memory, *count);
    }

    template <Integer Size>
    [[nodiscard]] std::expected<void, DiagnosticCode>
    resize(MemoryDomain& memory, Size requested, const T& fill) noexcept
    {
        return containAllocation(
            [&]() -> std::expected<void, DiagnosticCode>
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
                const auto oldCapacity = capacity();
                const auto growth =
                    oldCapacity + std::min(oldCapacity / 2 + 1, maximumSize() - std::min(oldCapacity, maximumSize()));
                const auto required = *count > oldCapacity ? std::max<std::size_t>(*count, growth) : *count;
                const auto prepared = prepare(memory, required, *count);
                if (!prepared)
                {
                    return prepared;
                }
                auto& elements = storage_->elements;
                if (*count < elements.size())
                {
                    storage_->truncate(*count);
                    return {};
                }
                const auto original = elements.size();
                if constexpr (std::is_integral_v<T> && !std::is_const_v<T> && !std::is_volatile_v<T>)
                {
                    if (original < *count)
                    {
                        // Capture only after the original prepare/callback boundary.
                        // The full extent is reserved; integral copies cannot fail
                        // or call out, and existing elements remain in place.
                        const Element value(T{fill});
                        elements.resize(*count, value);
                    }
                }
                else
                {
                    while (elements.size() < *count)
                    {
                        auto value = cloneElement(fill);
                        if (!value)
                        {
                            storage_->truncate(original);
                            return std::unexpected(value.error());
                        }
                        elements.emplace_back(std::move(*value));
                    }
                }
                return {};
            });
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
            // Capacity is not semantic identity. Drop this shared owner without
            // copying elements solely to destroy those copies immediately.
            release();
            storage_ = nullptr;
        }
    }

private:
    friend struct NativeArrayAccess<DynamicArray>;
    friend struct ArrayAlgorithmAccess<DynamicArray>;

    // Wrapping preserves ordinary contiguous bool storage, without vector<bool>
    // proxy references or packed-bit read/modify/write behavior.
    struct Element
    {
        T value;

        explicit Element(T&& source) noexcept
            : value(std::move(source))
        {
        }

        Element(std::in_place_type_t<std::string_view> type, std::string_view source) noexcept
            requires std::same_as<T, String>
            : value(type, source)
        {
        }

        Element() noexcept
            requires std::is_nothrow_default_constructible_v<T>
            : value{}
        {
        }
    };

    struct Storage
    {
        MemoryDomain* memory;
        std::size_t references = 1;
        std::pmr::vector<Element> elements;

        explicit Storage(MemoryDomain& domain)
            : memory(&domain)
            // Empty range construction contains checked-library bookkeeping
            // allocation failures, including for non-default-constructible T.
            , elements(std::move_iterator<Element*>{}, std::move_iterator<Element*>{}, &domain)
        {
        }

        // A checked vector may allocate while constructing the header. The
        // matching placement delete then releases the unpublished header.
        static void* operator new(std::size_t bytes, MemoryDomain& memory)
        {
            return memory.allocate(bytes, alignof(Storage));
        }

        static void operator delete(void* storage, MemoryDomain& memory) noexcept
        {
            memory.deallocate(storage, sizeof(Storage), alignof(Storage));
        }

        ~Storage()
        {
            if constexpr (!std::is_trivially_destructible_v<T>)
            {
                truncate(0);
            }
        }

        void truncate(std::size_t count) noexcept
        {
            if constexpr (std::is_trivially_destructible_v<T>)
            {
                // Scalar teardown has no observable order and needs no walk.
                elements.erase(elements.begin() + static_cast<std::ptrdiff_t>(count), elements.end());
            }
            else
            {
                // STL bulk erasure does not define the language's cleanup order.
                while (elements.size() > count)
                {
                    elements.pop_back();
                }
            }
        }
    };

    static_assert(std::is_nothrow_move_constructible_v<T> && std::is_nothrow_move_assignable_v<T> &&
                  std::is_nothrow_destructible_v<T>);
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

    // Only unpublished empty owners may use this path. Publish only after the
    // header and vector reserve succeed, preserving prepare's unwind order.
    [[nodiscard]] std::expected<void, DiagnosticCode> prepareFresh(MemoryDomain& memory, std::size_t capacity) noexcept
    {
        return containAllocation(
            [&]() -> std::expected<void, DiagnosticCode>
            {
                if (capacity > maximumSize())
                {
                    return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
                }
                DynamicArray replacement;
                replacement.storage_ = new (memory) Storage(memory);
                replacement.storage_->elements.reserve(capacity);
                storage_ = std::exchange(replacement.storage_, nullptr);
                return {};
            });
    }

    // Reserve the suffix before copying a shared prefix. Otherwise detachment
    // reserves exactly size(), and the following append immediately reallocates
    // and moves that whole prefix again. Keep ordinary unique vector growth.
    [[nodiscard]] std::expected<void, DiagnosticCode> preparePush(MemoryDomain& memory) noexcept
    {
        return storage_ != nullptr && storage_->references != 1 ? prepareAppend(memory, 1) : prepare(memory);
    }

    // Shared by closed binary/insert operations and ordinary shared pushes.
    // This is the existing resize growth policy, including checked size limits.
    [[nodiscard]] std::expected<void, DiagnosticCode> prepareAppend(MemoryDomain& memory, std::size_t count) noexcept
    {
        const auto current = size();
        const auto maximum = maximumSize();
        if (current > maximum || count > maximum - current)
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        const auto available = capacity();
        const auto growth = available + std::min(available / 2 + 1, maximum - std::min(available, maximum));
        const auto total = current + count;
        return prepare(memory, total > available ? std::max(total, growth) : total);
    }

    [[nodiscard]] std::expected<void, DiagnosticCode>
    prepare(MemoryDomain& memory,
            std::size_t capacity = 0,
            std::size_t retained = std::numeric_limits<std::size_t>::max(),
            T* assignedValue = nullptr,
            std::size_t assignedIndex = 0) noexcept
    {
        return containAllocation(
            [&]() -> std::expected<void, DiagnosticCode>
            {
                if (capacity > maximumSize())
                {
                    return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
                }
                if (storage_ != nullptr && storage_->memory != &memory)
                {
                    return std::unexpected(DiagnosticCode::InternalFailure);
                }
                if (storage_ != nullptr && storage_->references == 1)
                {
                    storage_->elements.reserve(capacity);
                    return {};
                }
                DynamicArray replacement;
                replacement.storage_ = new (memory) Storage(memory);
                auto& elements = replacement.storage_->elements;
                const auto copied = std::min(retained, size());
                elements.reserve(std::max(capacity, copied));
                if (storage_ != nullptr)
                {
                    if constexpr ((std::is_integral_v<T> || std::same_as<T, float> || std::same_as<T, double>) &&
                                  !std::is_const_v<T> && !std::is_volatile_v<T>)
                    {
                        // Allocation and callback boundaries are complete. Built-in
                        // scalar copies perform no arithmetic or clone callbacks;
                        // construct the retained prefix in one reserved range, then
                        // apply the already captured replacement.
                        if (copied != 0)
                        {
                            const auto& source = storage_->elements;
                            elements.insert(
                                elements.end(), source.begin(), source.begin() + static_cast<std::ptrdiff_t>(copied));
                        }
                        if (assignedValue != nullptr && assignedIndex < copied)
                        {
                            elements[assignedIndex].value = std::move(*assignedValue);
                        }
                    }
                    else
                    {
                        for (std::size_t index = 0; index < copied; ++index)
                        {
                            if (assignedValue != nullptr && index == assignedIndex)
                            {
                                elements.emplace_back(std::move(*assignedValue));
                                continue;
                            }
                            auto value = cloneElement(storage_->elements[index].value);
                            if (!value)
                            {
                                return std::unexpected(value.error());
                            }
                            elements.emplace_back(std::move(*value));
                        }
                    }
                }
                *this = std::move(replacement);
                return {};
            });
    }

    void release() noexcept
    {
        if (storage_ != nullptr && --storage_->references == 0)
        {
            auto* memory = storage_->memory;
            std::destroy_at(storage_);
            memory->deallocate(storage_, sizeof(Storage), alignof(Storage));
        }
    }
};

}
