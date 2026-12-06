#pragma once

#include "Cpp/FixedArrayValue.h"

namespace litrity::cpp_runtime
{

// A projected borrow follows its stable array object, not an element address
// invalidated by COW. Verified IR owns the root lifetime and excludes structural
// mutation during the borrow. Bounds are still checked at creation and access.
template <typename T> class Reference
{
public:
    using Value = std::remove_const_t<T>;
    using Array = std::conditional_t<std::is_const_v<T>, const DynamicArray<Value>, DynamicArray<Value>>;

    Reference() noexcept = default;

    template <typename U>
        requires(std::is_const_v<T> && std::same_as<U, Value>)
    Reference(const Reference<U>& other) noexcept
        : index_(other.index_)
    {
        if (index_ == kDirect)
        {
            target_.direct = other.target_.direct;
        }
        else
        {
            target_.array = other.target_.array;
        }
    }

    [[nodiscard]] static Reference root(T& value) noexcept
    {
        Reference result;
        result.target_.direct = &value;
        return result;
    }

    template <Integer Index>
    [[nodiscard]] static std::expected<Reference, DiagnosticCode> element(Array& owner, Index index) noexcept
    {
        const auto position = arraySize(index);
        if (!position || *position >= owner.size())
        {
            return std::unexpected(DiagnosticCode::BoundsViolation);
        }
        // DynamicArray's checked element extent is below SIZE_MAX, leaving that
        // value available as the direct-root tag without pointer tagging.
        Reference result;
        result.target_.array = &owner;
        result.index_ = *position;
        return result;
    }

    [[nodiscard]] std::expected<Value, DiagnosticCode> load() const noexcept
    {
        if (index_ != kDirect)
        {
            return target_.array->get(index_);
        }
        if (target_.direct == nullptr)
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        return cloneElement(*target_.direct);
    }

    [[nodiscard]] std::expected<const Value*, DiagnosticCode> readPointer() const noexcept
    {
        if (index_ != kDirect)
        {
            return target_.array->element(index_);
        }
        if (target_.direct == nullptr)
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        return target_.direct;
    }

    [[nodiscard]] std::expected<Value*, DiagnosticCode> writePointer(MemoryDomain& memory) const noexcept
        requires(!std::is_const_v<T>)
    {
        if (index_ != kDirect)
        {
            return target_.array->mutableElement(memory, index_);
        }
        if (target_.direct == nullptr)
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        return target_.direct;
    }

    template <std::size_t Size, Integer Index>
    [[nodiscard]] static std::expected<Reference, DiagnosticCode> element(FixedArray<Value, Size>& owner,
                                                                          Index index) noexcept
    {
        const auto value = owner.element(index);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        // Inline frames never move, and disjoint writes cannot relocate an element.
        return root(**value);
    }

    template <std::size_t Size, Integer Index>
    [[nodiscard]] static std::expected<Reference, DiagnosticCode> element(const FixedArray<Value, Size>& owner,
                                                                          Index index) noexcept
        requires(std::is_const_v<T>)
    {
        const auto value = owner.element(index);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        return root(**value);
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> store(MemoryDomain& memory, const Value& input) const noexcept
        requires(!std::is_const_v<T>)
    {
        if (index_ != kDirect)
        {
            return target_.array->set(memory, index_, input);
        }
        if (target_.direct == nullptr)
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        auto value = cloneElement(input);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        *target_.direct = std::move(*value);
        return {};
    }

    // The host adapter prepared a distinct owner before asking for publication.
    // Root stores transfer directly; projected stores skip the overwritten COW
    // element instead of retaining and immediately discarding its old owner.
    [[nodiscard]] std::expected<void, DiagnosticCode> storeOwned(MemoryDomain& memory, Value&& input) const noexcept
        requires(!std::is_const_v<T>)
    {
        if (index_ != kDirect)
        {
            return target_.array->setOwned(memory, index_, std::move(input));
        }
        if (target_.direct == nullptr)
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        *target_.direct = std::move(input);
        return {};
    }

private:
    template <typename> friend class Reference;
    static constexpr auto kDirect = std::numeric_limits<std::size_t>::max();

    union Target
    {
        T* direct = nullptr;
        Array* array;
    };

    Target target_;
    std::size_t index_ = kDirect;
};

// The two approved scalar-output APIs only initialize their output on success.
// Stage that value before detaching/writing a projected output. Expected absence
// performs no mutation or allocation and keeps the original output unchanged.
template <typename T, typename Operation>
[[nodiscard]] std::expected<bool, DiagnosticCode>
writeScalarOnSuccess(MemoryDomain& memory, Reference<T> target, Operation&& operation) noexcept
{
    static_assert(std::is_arithmetic_v<T> && !std::is_const_v<T>);
    static_assert(std::is_nothrow_invocable_r_v<std::expected<bool, DiagnosticCode>, Operation&, T&>);
    T output{};
    const auto result = operation(output);
    if (!result || !*result)
    {
        return result;
    }
    const auto stored = target.store(memory, output);
    if (!stored)
    {
        return std::unexpected(stored.error());
    }
    return true;
}

}
