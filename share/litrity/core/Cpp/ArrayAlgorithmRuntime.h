#pragma once

#include "Cpp/LibraryWork.h"

#include "Cpp/FrameStorage.h"
#include "Cpp/InlineArrayValue.h"
#include "Cpp/FixedArrayValue.h"
#include "Runtime/ArrayAlgorithms.h"
#include "Runtime/ArrayAlgorithmOperation.h"
#include "Runtime/ArrayIndexIterator.h"
#include "Runtime/FloatingArithmetic.h"
#include "Runtime/IntegerWrapping.h"

#include <tuple>

namespace litrity::cpp_runtime
{
template <typename T> struct ArrayAlgorithmAccess<DynamicArray<T>>
{
    using Element = T;

    static std::expected<void, DiagnosticCode> validate(const DynamicArray<T>&) noexcept
    {
        return {};
    }

    static std::expected<void, DiagnosticCode> prepare(DynamicArray<T>& array, MemoryDomain& memory) noexcept
    {
        return array.size() == 0 ? std::expected<void, DiagnosticCode>{} : array.prepare(memory);
    }

    // Prepare a bounded append once, including a single shared-owner copy.
    // The caller owns construction/publication of the prepared suffix.
    static auto prepareAppend(DynamicArray<T>& array, MemoryDomain& memory, std::size_t count) noexcept
    {
        using Result = std::expected<decltype(&array.storage_->elements), DiagnosticCode>;
        const auto prepared = array.prepareAppend(memory, count);
        if (!prepared)
        {
            return Result(std::unexpected(prepared.error()));
        }
        return Result(&array.storage_->elements);
    }

    template <class Checkpoint>
    static std::expected<void, DiagnosticCode>
    insert(DynamicArray<T>& array, MemoryDomain& memory, std::size_t position, const T& input, Checkpoint checkpoint)
    {
        if (array.storage_ && array.storage_->memory != &memory)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        auto value = cloneElement(input);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        const auto size = array.size();
        if (array.storage_ && array.storage_->references != 1)
        {
            DynamicArray<T> replacement;
            const auto capacity = array.capacity();
            const auto maximum = array.maximumSize();
            if (size >= maximum)
            {
                return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
            }
            const auto grown = capacity + std::min(capacity / 2 + 1, maximum - std::min(capacity, maximum));
            const auto required = size + 1 > capacity ? std::max(size + 1, grown) : size + 1;
            const auto allocated = replacement.prepare(memory, required);
            if (!allocated)
            {
                return allocated;
            }
            for (std::size_t index = 0; index <= size; ++index)
            {
                checkpoint(1);
                if (index == position)
                {
                    replacement.storage_->elements.emplace_back(std::move(*value));
                }
                else
                {
                    const auto copied = appendArrayElement(
                        replacement.storage_->elements,
                        array.storage_->elements[index - static_cast<std::size_t>(index > position)].value);
                    if (!copied)
                    {
                        return copied;
                    }
                }
            }
            array = std::move(replacement);
            return {};
        }
        const auto prepared = prepareAppend(array, memory, 1);
        if (!prepared)
        {
            return std::unexpected(prepared.error());
        }
        auto& elements = **prepared;
        if (position == size)
        {
            elements.emplace_back(std::move(*value));
            return {};
        }
        elements.emplace_back(std::move(elements.back().value));
        for (auto index = size - 1; index > position; --index)
        {
            checkpoint(1);
            elements[index].value = std::move(elements[index - 1].value);
        }
        elements[position].value = std::move(*value);
        return {};
    }

    static T& element(DynamicArray<T>& array, std::size_t index) noexcept
    {
        return array.storage_->elements[index].value;
    }

    static const T& element(const DynamicArray<T>& array, std::size_t index) noexcept
    {
        return array.storage_->elements[index].value;
    }

    // These spans expose actual Element array objects, including bool wrappers.
    // Bounds/liveness/COW are established by the compiler-owned caller first.
    static auto contiguous(DynamicArray<T>& array) noexcept
        requires(std::is_trivially_copyable_v<T>)
    {
        return std::span(array.storage_->elements);
    }

    static auto contiguous(const DynamicArray<T>& array) noexcept
        requires(std::is_trivially_copyable_v<T>)
    {
        return std::span(std::as_const(array.storage_->elements));
    }

    static void truncate(DynamicArray<T>& array, std::size_t count) noexcept
    {
        if (array.storage_)
        {
            array.storage_->elements.erase(array.storage_->elements.begin() + static_cast<std::ptrdiff_t>(count),
                                           array.storage_->elements.end());
        }
    }
};

template <typename T, std::size_t Size> struct ArrayAlgorithmAccess<FixedArray<T, Size>>
{
    using Element = T;

    static std::expected<void, DiagnosticCode> validate(const FixedArray<T, Size>& array) noexcept
    {
        return array.initialized_ == Size ? std::expected<void, DiagnosticCode>{}
                                          : std::unexpected(DiagnosticCode::InvalidReferenceAccess);
    }

    static std::expected<void, DiagnosticCode> prepare(FixedArray<T, Size>& array, MemoryDomain&) noexcept
    {
        return validate(array);
    }

    static T& element(FixedArray<T, Size>& array, std::size_t index) noexcept
    {
        return *std::launder(array.slot(index));
    }

    static const T& element(const FixedArray<T, Size>& array, std::size_t index) noexcept
    {
        return *std::launder(const_cast<FixedArray<T, Size>&>(array).slot(index));
    }
};

template <InlineValue T> struct ArrayAlgorithmAccess<InlineArray<T>>
{
    using Element = T;

    static std::expected<void, DiagnosticCode> validate(const InlineArray<T>&) noexcept
    {
        return {};
    }

    static std::expected<void, DiagnosticCode> prepare(InlineArray<T>& array, MemoryDomain& memory) noexcept
    {
        if (!array.ownsStorage(memory))
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        return array.storage_ && array.storage_->references != 1
                   ? array.relocate(memory, array.size(), array.size(), nullptr)
                   : std::expected<void, DiagnosticCode>{};
    }

    static T& element(InlineArray<T>& array, std::size_t index) noexcept
    {
        return array.storage_->elements[index];
    }

    static const T& element(const InlineArray<T>& array, std::size_t index) noexcept
    {
        return array.storage_->elements[index];
    }

    // The frontend captures input in an independent value register before
    // receiver mutation, as it already does for push and fill.
    template <class Checkpoint>
    static std::expected<void, DiagnosticCode>
    insert(InlineArray<T>& array, MemoryDomain& memory, std::size_t position, const T& input, Checkpoint checkpoint)
    {
        if (!array.ownsStorage(memory))
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        const auto size = array.size();
        if (size == array.maximumSize())
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        if (array.storage_ && array.storage_->references == 1 && size < array.capacity())
        {
            if (position == size)
            {
                return array.appendCopy(input);
            }
            const auto appended = array.appendMove(array.storage_->elements[size - 1]);
            if (!appended)
            {
                return appended;
            }
            for (auto index = size - 1; index > position; --index)
            {
                checkpoint(1);
                const auto shifted = moveValue(array.storage_->elements[index], array.storage_->elements[index - 1]);
                if (!shifted)
                {
                    return shifted;
                }
            }
            return assignValue(array.storage_->elements[position], input);
        }
        const auto capacity = array.capacity();
        const auto grown = capacity + std::min(capacity / 2 + 1, array.maximumSize() - capacity);
        const auto required = size + 1 > capacity ? std::max(size + 1, grown) : size + 1;
        auto replacement = InlineArray<T>::allocate(memory, required);
        if (!replacement)
        {
            return std::unexpected(replacement.error());
        }
        for (std::size_t index = 0; index <= size; ++index)
        {
            checkpoint(1);
            const auto copied = index == position ? replacement->appendCopy(input)
                                : array.storage_->references == 1
                                    ? replacement->appendMove(
                                          array.storage_->elements[index - static_cast<std::size_t>(index > position)])
                                    : replacement->appendCopy(
                                          array.storage_->elements[index - static_cast<std::size_t>(index > position)]);
            if (!copied)
            {
                return copied;
            }
        }
        array = std::move(*replacement);
        return {};
    }
};

namespace array_algorithm_detail
{
template <bool Mutable, typename Reference>
[[nodiscard]] auto pointer(MemoryDomain& memory, const Reference& reference) noexcept
{
    if constexpr (std::is_pointer_v<Reference>)
    {
        if constexpr (Mutable)
        {
            static_assert(!std::is_const_v<std::remove_pointer_t<Reference>>);
        }
        return reference
                   ? std::expected<Reference, DiagnosticCode>(reference)
                   : std::expected<Reference, DiagnosticCode>(std::unexpected(DiagnosticCode::InvalidReferenceAccess));
    }
    else if constexpr (Mutable)
    {
        return reference.writePointer(memory);
    }
    else
    {
        return reference.readPointer();
    }
}

template <runtime::LibraryOperation Operation, typename T>
using Result = std::conditional_t<
    runtime::kLibrarySignatures[static_cast<std::uint32_t>(Operation)].result == runtime::LibraryResult::Void,
    void,
    std::conditional_t<
        runtime::kLibrarySignatures[static_cast<std::uint32_t>(Operation)].result == runtime::LibraryResult::Bool,
        bool,
        std::conditional_t<
            runtime::kLibrarySignatures[static_cast<std::uint32_t>(Operation)].result == runtime::LibraryResult::U64,
            std::uint64_t,
            std::conditional_t<runtime::kLibrarySignatures[static_cast<std::uint32_t>(Operation)].result ==
                                   runtime::LibraryResult::Array,
                               DynamicArray<T>,
                               T>>>>;

struct Equal
{
    template <typename T> bool operator()(const T& left, const T& right) const noexcept
    {
        if constexpr (std::same_as<T, String>)
        {
            return left.view() == right.view();
        }
        else
        {
            return left == right;
        }
    }
};

struct Less
{
    template <typename T> bool operator()(const T& left, const T& right) const noexcept
    {
        if constexpr (std::same_as<T, String>)
        {
            return left.view() < right.view();
        }
        else
        {
            return runtime::ArrayLess{}(left, right);
        }
    }
};

template <bool Wrapping, bool Multiply, typename T>
std::expected<T, DiagnosticCode> arithmetic(T left, T right) noexcept
{
    if constexpr (std::is_floating_point_v<T>)
    {
        T result{};
        runtime::calculateFloating<Multiply ? runtime::FloatingOperation::Multiply : runtime::FloatingOperation::Add>(
            left, right, result);
        return result;
    }
    else if constexpr (Wrapping)
    {
        return Multiply ? runtime::wrappingMultiply(left, right) : runtime::wrappingAdd(left, right);
    }
    else
    {
        return Multiply ? cpp_runtime::multiply(left, right) : cpp_runtime::add(left, right);
    }
}

template <typename Target, typename T>
std::expected<bool, DiagnosticCode> publish(MemoryDomain& memory, const Target& target, const T& source) noexcept
{
    auto value = cloneElement(source);
    if (!value)
    {
        return std::unexpected(value.error());
    }
    if constexpr (std::is_pointer_v<Target>)
    {
        if (!target)
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        *target = std::move(*value);
    }
    else
    {
        const auto stored = target.storeOwned(memory, std::move(*value));
        if (!stored)
        {
            return std::unexpected(stored.error());
        }
    }
    return true;
}
}

template <runtime::LibraryOperation Operation,
          bool Wrapping,
          typename Receiver,
          typename Checkpoint,
          typename... Arguments>
[[nodiscard]] auto arrayAlgorithm(MemoryDomain& memory,
                                  const Receiver& receiver,
                                  Checkpoint checkpoint,
                                  const Arguments&... arguments) noexcept
{
    constexpr bool kMutates = runtime::arrayAlgorithmMutates(Operation);
    using Pointer = typename decltype(array_algorithm_detail::pointer<kMutates>(memory, receiver))::value_type;
    using Array = std::remove_const_t<std::remove_pointer_t<Pointer>>;
    using Access = ArrayAlgorithmAccess<Array>;
    using T = typename Access::Element;
    using Result = array_algorithm_detail::Result<Operation, T>;
    using runtime::LibraryOperation;
    const auto inputs = std::tie(arguments...);
    return containAllocation(
        [&]() -> std::expected<Result, DiagnosticCode>
        {
            const auto resolved = array_algorithm_detail::pointer<kMutates>(memory, receiver);
            if (!resolved)
            {
                return std::unexpected(resolved.error());
            }
            auto& array = **resolved;
            if constexpr (kMutates && requires { array.ownsStorage(memory); })
            {
                if (array.size() < runtime::arrayAlgorithmMutationMinimum(Operation))
                {
                    if (!array.ownsStorage(memory))
                    {
                        return std::unexpected(DiagnosticCode::InternalFailure);
                    }
                    // The writable path is live. No element or length can change;
                    // uniqueAdjacent's value-initialized result is zero.
                    return {};
                }
            }
            const auto prepared = [&]()
            {
                if constexpr (kMutates)
                {
                    return Access::prepare(array, memory);
                }
                else
                {
                    return Access::validate(array);
                }
            }();
            if (!prepared)
            {
                return std::unexpected(prepared.error());
            }
            auto access = [&](std::ptrdiff_t index) -> decltype(auto)
            {
                checkpoint(1);
                return Access::element(array, static_cast<std::size_t>(index));
            };
            const runtime::ArrayIndexIterator first(access, 0);
            const runtime::ArrayIndexIterator last(access, static_cast<std::ptrdiff_t>(array.size()));
            if constexpr (Operation == LibraryOperation::ArrayContains)
            {
                return runtime::arrayContains(first, last, std::get<0>(inputs), array_algorithm_detail::Equal{});
            }
            else if constexpr (Operation == LibraryOperation::ArrayCount)
            {
                return runtime::arrayCount(first, last, std::get<0>(inputs), array_algorithm_detail::Equal{});
            }
            else if constexpr (Operation == LibraryOperation::ArrayTryIndexOf ||
                               Operation == LibraryOperation::ArrayTryBinarySearch)
            {
                std::uint64_t index = 0;
                const auto found = [&]() -> std::expected<bool, DiagnosticCode>
                {
                    if constexpr (Operation == LibraryOperation::ArrayTryIndexOf)
                    {
                        return runtime::arrayTryIndexOf(
                            first, last, std::get<0>(inputs), index, array_algorithm_detail::Equal{});
                    }
                    else
                    {
                        return runtime::arrayTryBinarySearch(
                            first, last, std::get<0>(inputs), index, array_algorithm_detail::Less{});
                    }
                }();
                if (!found || !*found)
                {
                    return found;
                }
                return array_algorithm_detail::publish(memory, std::get<1>(inputs), index);
            }
            else if constexpr (Operation == LibraryOperation::ArrayLowerBound)
            {
                return runtime::arrayLowerBound(first, last, std::get<0>(inputs), array_algorithm_detail::Less{});
            }
            else if constexpr (Operation == LibraryOperation::ArrayUpperBound)
            {
                return runtime::arrayUpperBound(first, last, std::get<0>(inputs), array_algorithm_detail::Less{});
            }
            else if constexpr (Operation == LibraryOperation::ArrayFill)
            {
                // The frontend captured input before acquiring this mutable access.
                for (auto iterator = first; iterator != last; ++iterator)
                {
                    const auto assigned = assignValue(*iterator, std::get<0>(inputs));
                    if (!assigned)
                    {
                        return std::unexpected(assigned.error());
                    }
                }
                return {};
            }
            else if constexpr (Operation == LibraryOperation::ArrayReverse)
            {
                if constexpr (InlineValue<T>)
                {
                    if (array.size() < 2)
                    {
                        return {};
                    }
                    auto temporary = FrameStorage<T>::create(memory);
                    if (!temporary)
                    {
                        return std::unexpected(temporary.error());
                    }
                    for (std::size_t index = 0; index < array.size() / 2; ++index)
                    {
                        checkpoint(1);
                        auto& left = Access::element(array, index);
                        auto& right = Access::element(array, array.size() - 1 - index);
                        auto moved = moveValue(temporary->value(), left);
                        if (moved)
                        {
                            moved = moveValue(left, right);
                        }
                        if (moved)
                        {
                            moved = moveValue(right, temporary->value());
                        }
                        if (!moved)
                        {
                            return std::unexpected(moved.error());
                        }
                    }
                }
                else
                {
                    runtime::arrayReverse(first, last);
                }
                return {};
            }
            else if constexpr (Operation == LibraryOperation::ArraySort ||
                               Operation == LibraryOperation::ArraySortDescending ||
                               Operation == LibraryOperation::ArrayStableSort ||
                               Operation == LibraryOperation::ArrayStableSortDescending ||
                               Operation == LibraryOperation::ArrayIsSorted ||
                               Operation == LibraryOperation::ArrayIsSortedDescending)
            {
                const auto less = [&](const T& left, const T& right)
                {
                    checkpoint(1);
                    if constexpr (Operation == LibraryOperation::ArraySortDescending ||
                                  Operation == LibraryOperation::ArrayStableSortDescending ||
                                  Operation == LibraryOperation::ArrayIsSortedDescending)
                    {
                        return array_algorithm_detail::Less{}(right, left);
                    }
                    else
                    {
                        return array_algorithm_detail::Less{}(left, right);
                    }
                };
                if constexpr (Operation == LibraryOperation::ArrayIsSorted ||
                              Operation == LibraryOperation::ArrayIsSortedDescending)
                {
                    return runtime::arrayIsSorted(first, last, less);
                }
                else
                {
                    if constexpr (Operation == LibraryOperation::ArrayStableSort ||
                                  Operation == LibraryOperation::ArrayStableSortDescending)
                    {
                        runtime::arrayStableSort(first, last, &memory, less);
                    }
                    else
                    {
                        runtime::arraySort(first, last, less);
                    }
                    return {};
                }
            }
            else if constexpr (Operation == LibraryOperation::ArrayUniqueAdjacent)
            {
                const auto kept = runtime::arrayUniqueAdjacent(first, last, array_algorithm_detail::Equal{}) - first;
                const auto removed = array.size() - static_cast<std::size_t>(kept);
                Access::truncate(array, static_cast<std::size_t>(kept));
                return static_cast<std::uint64_t>(removed);
            }
            else if constexpr (Operation == LibraryOperation::ArrayTryMin || Operation == LibraryOperation::ArrayTryMax)
            {
                if (first == last)
                {
                    return false;
                }
                auto selected = first;
                for (auto iterator = first + 1; iterator != last; ++iterator)
                {
                    const auto prefer = [&]()
                    {
                        if constexpr (std::same_as<T, String>)
                        {
                            return Operation == LibraryOperation::ArrayTryMax ? (*selected).view() < (*iterator).view()
                                                                              : (*iterator).view() < (*selected).view();
                        }
                        else
                        {
                            return runtime::ArrayPreferExtremum<Operation == LibraryOperation::ArrayTryMax>{}(
                                *iterator, *selected);
                        }
                    };
                    if (prefer())
                    {
                        selected = iterator;
                    }
                }
                return array_algorithm_detail::publish(memory, std::get<0>(inputs), *selected);
            }
            else
            {
                const auto add = array_algorithm_detail::arithmetic<Wrapping, false, T>;
                const auto multiply = array_algorithm_detail::arithmetic<Wrapping, true, T>;
                if constexpr (Operation == LibraryOperation::ArraySum)
                {
                    return runtime::arraySum(first, last, std::get<0>(inputs), add);
                }
                else if constexpr (Operation == LibraryOperation::ArrayProduct)
                {
                    return runtime::arrayProduct(first, last, std::get<0>(inputs), multiply);
                }
                else if constexpr (Operation == LibraryOperation::ArrayIota)
                {
                    return runtime::arrayIota(first, last, std::get<0>(inputs), add);
                }
                else if constexpr (Operation == LibraryOperation::ArrayDot)
                {
                    const auto other = array_algorithm_detail::pointer<false>(memory, std::get<0>(inputs));
                    if (!other)
                    {
                        return std::unexpected(other.error());
                    }
                    using Other = std::remove_const_t<std::remove_pointer_t<typename decltype(other)::value_type>>;
                    auto otherAccess = [&](std::ptrdiff_t index) -> const T&
                    {
                        checkpoint(1);
                        return ArrayAlgorithmAccess<Other>::element(**other, static_cast<std::size_t>(index));
                    };
                    return runtime::arrayDot(
                        first,
                        last,
                        runtime::ArrayIndexIterator(otherAccess, 0),
                        runtime::ArrayIndexIterator(otherAccess, static_cast<std::ptrdiff_t>((*other)->size())),
                        std::get<1>(inputs),
                        add,
                        multiply);
                }
                else
                {
                    static_assert(Operation == LibraryOperation::ArrayPrefixSum);
                    // create's noexcept fill boundary contains checkpoint exceptions.
                    return DynamicArray<T>::create(memory,
                                                   array.size(),
                                                   [&](auto& elements) noexcept -> std::expected<void, DiagnosticCode>
                                                   {
                                                       return containAllocation(
                                                           [&]() -> std::expected<void, DiagnosticCode>
                                                           {
                                                               T value = std::get<0>(inputs);
                                                               for (auto iterator = first; iterator != last; ++iterator)
                                                               {
                                                                   const auto next = add(value, *iterator);
                                                                   if (!next)
                                                                   {
                                                                       return std::unexpected(next.error());
                                                                   }
                                                                   value = *next;
                                                                   elements.emplace_back(T{value});
                                                               }
                                                               return {};
                                                           });
                                                   });
                }
            }
        });
}
}
