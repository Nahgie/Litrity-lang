#pragma once

#include "Cpp/ArrayValue.h"

#include <array>
#include <concepts>
#include <memory>
#include <type_traits>

namespace litrity::cpp_runtime
{

// Large inline values use checked destination operations. They never travel in
// a by-value expected or temporary, including when nested inside another value.
template <typename T>
concept InlineValue = requires(T& target, const T& source) {
    { target.copyFrom(source) } noexcept -> std::same_as<std::expected<void, DiagnosticCode>>;
    { target.moveFrom(target) } noexcept -> std::same_as<std::expected<void, DiagnosticCode>>;
};

template <typename T>
[[nodiscard]] std::expected<void, DiagnosticCode> constructValueCopy(T* storage, const T& source) noexcept
{
    if constexpr (InlineValue<T>)
    {
        static_assert(std::is_nothrow_default_constructible_v<T> && std::is_nothrow_destructible_v<T>);
        auto* value = ::new (static_cast<void*>(storage)) T;
        const auto copied = value->copyFrom(source);
        if (!copied)
        {
            std::destroy_at(value);
        }
        return copied;
    }
    else if constexpr (!requires { source.clone(); })
    {
        static_assert(std::is_nothrow_copy_constructible_v<T>);
        std::construct_at(storage, source);
        return {};
    }
    else
    {
        static_assert(std::is_nothrow_move_constructible_v<T>);
        auto value = cloneElement(source);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        std::construct_at(storage, std::move(*value));
        return {};
    }
}

template <typename T>
[[nodiscard]] std::expected<void, DiagnosticCode> constructValueMove(T* storage, T& source) noexcept
{
    if constexpr (InlineValue<T>)
    {
        static_assert(std::is_nothrow_default_constructible_v<T> && std::is_nothrow_destructible_v<T>);
        auto* value = ::new (static_cast<void*>(storage)) T;
        const auto moved = value->moveFrom(source);
        if (!moved)
        {
            std::destroy_at(value);
        }
        return moved;
    }
    else
    {
        static_assert(std::is_nothrow_move_constructible_v<T>);
        std::construct_at(storage, std::move(source));
        return {};
    }
}

template <typename T> [[nodiscard]] std::expected<void, DiagnosticCode> assignValue(T& target, const T& source) noexcept
{
    if constexpr (InlineValue<T>)
    {
        return target.copyFrom(source);
    }
    else
    {
        static_assert(std::is_nothrow_move_assignable_v<T>);
        auto value = cloneElement(source);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        target = std::move(*value);
        return {};
    }
}

// Transfer a distinct, fully prepared owner into its final destination. Inline
// values retain their existing checked prefix/moved-from invariants.
template <typename T> [[nodiscard]] std::expected<void, DiagnosticCode> moveValue(T& target, T& source) noexcept
{
    if constexpr (InlineValue<T>)
    {
        return target.moveFrom(source);
    }
    else
    {
        static_assert(std::is_nothrow_move_assignable_v<T>);
        target = std::move(source);
        return {};
    }
}

// A generated struct owns the initialized-prefix count for all its slots. The
// slot itself has no flag or destructor dispatch. Its owner calls get/destroy
// only for a constructed member and advances the prefix only after success.
template <typename T> class RawValueSlot
{
public:
    RawValueSlot() noexcept
    {
    }

    RawValueSlot(const RawValueSlot&) = delete;
    RawValueSlot& operator=(const RawValueSlot&) = delete;
    RawValueSlot(RawValueSlot&&) = delete;
    RawValueSlot& operator=(RawValueSlot&&) = delete;

    [[nodiscard]] std::expected<void, DiagnosticCode> copyConstruct(const T& source) noexcept
    {
        return constructValueCopy(pointer(), source);
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> moveConstruct(T& source) noexcept
    {
        return constructValueMove(pointer(), source);
    }

    // The enclosing prefix owner adopts this lifetime immediately. A checked
    // producer may then fill it in place; failed partial values remain owned.
    [[nodiscard]] T& constructDefault() noexcept
    {
        static_assert(std::is_nothrow_default_constructible_v<T>);
        return *::new (static_cast<void*>(pointer())) T;
    }

    [[nodiscard]] T& get() noexcept
    {
        if constexpr (kArithmeticStorage)
        {
            return storage_.value;
        }
        else
        {
            return *std::launder(pointer());
        }
    }

    [[nodiscard]] const T& get() const noexcept
    {
        if constexpr (kArithmeticStorage)
        {
            return storage_.value;
        }
        else
        {
            return *std::launder(reinterpret_cast<const T*>(storage_.data()));
        }
    }

    void destroy() noexcept
    {
        static_assert(std::is_nothrow_destructible_v<T>);
        if constexpr (kArithmeticStorage)
        {
            std::destroy_at(std::addressof(storage_.value));
        }
        else
        {
            std::destroy_at(std::launder(pointer()));
        }
    }

private:
    static constexpr bool kArithmeticStorage = std::is_arithmetic_v<T> && std::same_as<T, std::remove_cv_t<T>>;

    // The union initially has no active member. The existing placement
    // construction starts value's lifetime; the owner prefix gates every
    // access and explicit destruction. Its scalar destructor stays trivial.
    union ArithmeticStorage
    {
        T value;

        ArithmeticStorage() noexcept
        {
        }
    };

    // Managed, nested and cv-qualified types retain their byte-storage path.
    alignas(T) std::conditional_t<kArithmeticStorage, ArithmeticStorage, std::array<std::byte, sizeof(T)>> storage_;

    [[nodiscard]] T* pointer() noexcept
    {
        if constexpr (kArithmeticStorage)
        {
            return std::addressof(storage_.value);
        }
        else
        {
            return reinterpret_cast<T*>(storage_.data());
        }
    }
};

template <std::size_t Index, typename Owner> [[nodiscard]] auto readField(const Owner& owner) noexcept
{
    using Value = std::remove_cv_t<std::remove_pointer_t<typename decltype(owner.template field<Index>())::value_type>>;
    static_assert(!InlineValue<Value>);
    const auto source = owner.template field<Index>();
    if (!source)
    {
        return std::expected<Value, DiagnosticCode>(std::unexpected(source.error()));
    }
    return cloneElement(**source);
}

template <std::size_t Index, typename Owner, typename Value>
[[nodiscard]] std::expected<void, DiagnosticCode> copyFieldTo(const Owner& owner, Value& destination) noexcept
{
    const auto source = owner.template field<Index>();
    static_assert(std::same_as<Value, std::remove_cvref_t<decltype(**source)>>);
    if (!source)
    {
        return std::unexpected(source.error());
    }
    return assignValue(destination, **source);
}

template <std::size_t Index, typename Owner, typename Value>
[[nodiscard]] std::expected<void, DiagnosticCode> writeField(Owner& owner, const Value& input) noexcept
{
    const auto destination = owner.template field<Index>();
    static_assert(std::same_as<Value, std::remove_reference_t<decltype(**destination)>>);
    if (!destination)
    {
        return std::unexpected(destination.error());
    }
    return assignValue(**destination, input);
}

}
