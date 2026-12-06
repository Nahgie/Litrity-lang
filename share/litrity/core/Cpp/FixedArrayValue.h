#pragma once

#include "Cpp/InlineValue.h"

#include <array>
#include <cstring>
#include <memory>
#include <type_traits>

namespace litrity::cpp_runtime
{

// Inline contiguous values, not a COW handle. Construction starts each element
// lifetime in aligned byte-array storage. Uninitialized registers touch only the
// prefix count, without clearing a potentially large scalar/string payload.
// Generated frames own these immovable arrays in charged FrameStorage; all
// aggregate producers write into final destinations instead of returning a large
// std::expected<FixedArray> or materializing a native-stack array temporary.
template <typename T, std::size_t Size> class FixedArray
{
public:
    static constexpr bool kContainsHostObjects = cpp_runtime::kContainsHostObjects<T>;

    template <typename Snapshot>
    [[nodiscard]] std::expected<void, DiagnosticCode> snapshotWorker(Snapshot& snapshot) noexcept
    {
        if (initialized_ != Size)
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        const auto children = snapshot.children(Size);
        if (!children)
        {
            return std::unexpected(children.error());
        }
        if constexpr (Snapshot::template kNeedsVisit<T>)
        {
            for (auto index = Size; index != 0; --index)
            {
                const auto prepared = snapshot.visit(*std::launder(slot(index - 1)));
                if (!prepared)
                {
                    return prepared;
                }
            }
        }
        return {};
    }

    FixedArray() noexcept
        : initialized_(0)
    {
    }

    FixedArray(const FixedArray&) = delete;
    FixedArray& operator=(const FixedArray&) = delete;
    FixedArray(FixedArray&&) = delete;
    FixedArray& operator=(FixedArray&&) = delete;

    ~FixedArray()
    {
        reset();
    }

    [[nodiscard]] static constexpr std::size_t size() noexcept
    {
        return Size;
    }

    template <typename Fill> [[nodiscard]] std::expected<void, DiagnosticCode> initialize(Fill&& fill) noexcept
    {
        static_assert(std::is_nothrow_invocable_r_v<std::expected<void, DiagnosticCode>, Fill&, FixedArray&>);
        reset();
        const auto result = fill(*this);
        if (!result)
        {
            return result;
        }
        if (initialized_ != Size)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        return {};
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> append(T&& value) noexcept
        requires(!InlineValue<T>)
    {
        if (initialized_ == Size)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        // Each element is an individual T object in contiguous byte storage;
        // pointer arithmetic is on bytes, never beyond a fictitious T array.
        std::construct_at(slot(initialized_), std::move(value));
        ++initialized_;
        return {};
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> appendCopy(const T& source) noexcept
    {
        if (initialized_ == Size)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        const auto constructed = constructValueCopy(slot(initialized_), source);
        if (constructed)
        {
            ++initialized_;
        }
        return constructed;
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> appendMove(T& source) noexcept
    {
        if (initialized_ == Size)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        const auto constructed = constructValueMove(slot(initialized_), source);
        if (constructed)
        {
            ++initialized_;
        }
        return constructed;
    }

    // Compiler-owned iterative import constructs each payload at its final
    // address. The prefix owns even an incompletely filled nested value.
    [[nodiscard]] std::expected<T*, DiagnosticCode> appendConstruct() noexcept
    {
        static_assert(std::is_nothrow_default_constructible_v<T>);
        if (initialized_ == Size)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        auto* value = ::new (static_cast<void*>(slot(initialized_))) T;
        ++initialized_;
        return value;
    }

    template <Integer Index> [[nodiscard]] std::expected<T*, DiagnosticCode> element(Index index) noexcept
    {
        const auto position = checkedIndex(index);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        return std::launder(slot(*position));
    }

    template <Integer Index> [[nodiscard]] std::expected<const T*, DiagnosticCode> element(Index index) const noexcept
    {
        const auto position = checkedIndex(index);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        return std::launder(reinterpret_cast<const T*>(storage_.data() + *position * sizeof(T)));
    }

    template <Integer Index>
    [[nodiscard]] std::expected<T, DiagnosticCode> get(Index index) const noexcept
        requires(!InlineValue<T>)
    {
        const auto value = element(index);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        return cloneElement(**value);
    }

    template <Integer Index>
    [[nodiscard]] std::expected<void, DiagnosticCode> copyElementTo(Index index, T& destination) const noexcept
    {
        const auto source = element(index);
        if (!source)
        {
            return std::unexpected(source.error());
        }
        return assignValue(destination, **source);
    }

    template <Integer Index>
    [[nodiscard]] std::expected<void, DiagnosticCode> set(MemoryDomain&, Index index, const T& input) noexcept
    {
        const auto target = element(index);
        if (!target)
        {
            return std::unexpected(target.error());
        }
        return assignValue(**target, input);
    }

    template <typename Array> [[nodiscard]] std::expected<void, DiagnosticCode> copyFrom(const Array& source) noexcept
    {
        if constexpr (std::same_as<Array, FixedArray>)
        {
            if (this == &source)
            {
                return initialized_ == Size ? std::expected<void, DiagnosticCode>{}
                                            : std::unexpected(DiagnosticCode::InvalidReferenceAccess);
            }
        }
        if (source.size() != Size)
        {
            return std::unexpected(DiagnosticCode::ArrayLengthMismatch);
        }
        if constexpr (std::same_as<Array, FixedArray> && std::is_arithmetic_v<T> && std::is_trivially_copyable_v<T> &&
                      !std::is_const_v<T> && !std::is_volatile_v<T>)
        {
            if (source.initialized_ == Size)
            {
                // The arrays are distinct complete objects (self-copy returned
                // above). memcpy begins the implicit-lifetime scalar objects in
                // the byte-array backing and preserves every object byte. No
                // fictitious T[] or T-pointer arithmetic is introduced. Reuse
                // ends the old trivial lifetimes; publish the full prefix once.
                if constexpr (Size != 0)
                {
                    std::memcpy(storage_.data(), source.storage_.data(), Size * sizeof(T));
                }
                initialized_ = Size;
                return {};
            }
            if (source.initialized_ != 0)
            {
                std::memcpy(storage_.data(), source.storage_.data(), source.initialized_ * sizeof(T));
            }
            initialized_ = source.initialized_;
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        // Assignment failure is fatal to the invocation, not an absence status.
        // Keep every constructed prefix destructible; no failed value escapes.
        reset();
        for (std::size_t index = 0; index < Size; ++index)
        {
            if constexpr (InlineValue<T>)
            {
                // The live prefix owns this empty nested destination even if
                // its checked copy later stops with a partially built value.
                auto* value = ::new (static_cast<void*>(slot(index))) T;
                ++initialized_;
                const auto copied = source.copyElementTo(index, *value);
                if (!copied)
                {
                    return copied;
                }
            }
            else
            {
                auto value = source.get(index);
                if (!value)
                {
                    return std::unexpected(value.error());
                }
                const auto added = append(std::move(*value));
                if (!added)
                {
                    return added;
                }
            }
        }
        return {};
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> moveFrom(FixedArray& source) noexcept
    {
        if (source.initialized_ != Size)
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        if (this == &source)
        {
            return {};
        }
        reset();
        for (std::size_t index = 0; index < Size; ++index)
        {
            auto* value = std::launder(source.slot(index));
            if constexpr (InlineValue<T>)
            {
                const auto moved = constructValueMove(slot(index), *value);
                if (!moved)
                {
                    return moved;
                }
                ++initialized_;
            }
            else
            {
                std::construct_at(slot(index), std::move(*value));
                std::destroy_at(value);
            }
        }
        initialized_ = Size;
        if constexpr (InlineValue<T>)
        {
            // Nested transfer can fail. Until all transfers succeed, keep every
            // source object alive so its unchanged prefix remains destructible.
            source.reset();
        }
        else
        {
            source.initialized_ = 0;
        }
        return {};
    }

private:
    friend struct NativeArrayAccess<FixedArray>;
    friend struct ArrayAlgorithmAccess<FixedArray>;

    static_assert(Size <= static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) / sizeof(T));
    static_assert(std::is_nothrow_destructible_v<T>);
    static_assert(InlineValue<T> ? std::is_nothrow_default_constructible_v<T>
                                 : std::is_nothrow_move_constructible_v<T> && std::is_nothrow_move_assignable_v<T>);
    alignas(T) std::array<std::byte, Size * sizeof(T)> storage_;
    std::size_t initialized_;

    [[nodiscard]] T* slot(std::size_t index) noexcept
    {
        return reinterpret_cast<T*>(storage_.data() + index * sizeof(T));
    }

    template <Integer Index>
    [[nodiscard]] std::expected<std::size_t, DiagnosticCode> checkedIndex(Index index) const noexcept
    {
        const auto position = arraySize(index);
        if (!position || *position >= Size)
        {
            return std::unexpected(DiagnosticCode::BoundsViolation);
        }
        if (*position >= initialized_)
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        return *position;
    }

    void reset() noexcept
    {
        if constexpr (std::is_trivially_destructible_v<T>)
        {
            // Reuse ends these element lifetimes without observable cleanup.
            // Avoid walking a large scalar prefix solely to decrement its count.
            initialized_ = 0;
        }
        else
        {
            while (initialized_ != 0)
            {
                std::destroy_at(std::launder(slot(--initialized_)));
            }
        }
    }
};

template <typename T, std::size_t Size>
[[nodiscard]] std::expected<void, DiagnosticCode> appendArrayElement(FixedArray<T, Size>& target,
                                                                     const T& input) noexcept
{
    return target.appendCopy(input);
}

// The source get performs the one required managed snapshot. Move that result
// into final dynamic storage instead of passing it to a second cloning helper.
template <typename Elements, typename Array>
[[nodiscard]] std::expected<void, DiagnosticCode> copyArrayElements(Elements& elements, const Array& source) noexcept
{
    return containAllocation(
        [&]() -> std::expected<void, DiagnosticCode>
        {
            for (std::size_t index = 0; index < source.size(); ++index)
            {
                auto value = source.get(index);
                if (!value)
                {
                    return std::unexpected(value.error());
                }
                elements.emplace_back(std::move(*value));
            }
            return {};
        });
}

}
