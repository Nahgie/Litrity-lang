#pragma once

#include "Diagnostics/DiagnosticRegistry.h"

#include <array>
#include <concepts>
#include <cstdint>
#include <expected>
#include <limits>
#include <type_traits>

namespace litrity::runtime
{

// Internal primitives for generated Release arithmetic. Mode selection belongs
// to the caller; VM and generated Debug arithmetic retain checked operations.
template <typename T>
concept WrappingInteger =
    std::same_as<std::remove_cv_t<T>, std::int8_t> || std::same_as<std::remove_cv_t<T>, std::uint8_t> ||
    std::same_as<std::remove_cv_t<T>, std::int16_t> || std::same_as<std::remove_cv_t<T>, std::uint16_t> ||
    std::same_as<std::remove_cv_t<T>, std::int32_t> || std::same_as<std::remove_cv_t<T>, std::uint32_t> ||
    std::same_as<std::remove_cv_t<T>, std::int64_t> || std::same_as<std::remove_cv_t<T>, std::uint64_t>;

// C++23 integral conversion is defined modulo 2^N, including signed targets.
// This is an internal truncation primitive, not the public checked conversion.
template <WrappingInteger To, WrappingInteger From> [[nodiscard]] constexpr To wrappingIntegerCast(From value) noexcept
{
    return static_cast<To>(value);
}

// uintmax_t represents every unsigned int value, so any integral promotion
// remains unsigned even when int is wider than 64 bits. Its width M is at
// least the result width N; modulo 2^M followed by modulo 2^N is modulo 2^N.
template <WrappingInteger T> [[nodiscard]] constexpr T wrappingAdd(T lhs, T rhs) noexcept
{
    return static_cast<T>(static_cast<std::uintmax_t>(lhs) + static_cast<std::uintmax_t>(rhs));
}

template <WrappingInteger T> [[nodiscard]] constexpr T wrappingSubtract(T lhs, T rhs) noexcept
{
    return static_cast<T>(static_cast<std::uintmax_t>(lhs) - static_cast<std::uintmax_t>(rhs));
}

template <WrappingInteger T> [[nodiscard]] constexpr T wrappingMultiply(T lhs, T rhs) noexcept
{
    return static_cast<T>(static_cast<std::uintmax_t>(lhs) * static_cast<std::uintmax_t>(rhs));
}

template <WrappingInteger T> [[nodiscard]] constexpr T wrappingNegate(T value) noexcept
{
    return static_cast<T>(std::uintmax_t{0} - static_cast<std::uintmax_t>(value));
}

template <WrappingInteger T> [[nodiscard]] constexpr T wrappingAbs(T value) noexcept
{
    if constexpr (std::is_signed_v<T>)
    {
        return value < 0 ? wrappingNegate(value) : value;
    }
    else
    {
        return value;
    }
}

template <WrappingInteger T>
[[nodiscard]] constexpr std::expected<T, DiagnosticCode> wrappingDivide(T lhs, T rhs) noexcept
{
    if (rhs == 0)
    {
        return std::unexpected(DiagnosticCode::DivisionByZero);
    }
    if constexpr (std::is_signed_v<T>)
    {
        if (lhs == std::numeric_limits<T>::min() && rhs == -1)
        {
            return lhs;
        }
    }
    return static_cast<T>(lhs / rhs);
}

template <WrappingInteger T>
[[nodiscard]] constexpr std::expected<T, DiagnosticCode> wrappingRemainder(T lhs, T rhs) noexcept
{
    if (rhs == 0)
    {
        return std::unexpected(DiagnosticCode::DivisionByZero);
    }
    if constexpr (std::is_signed_v<T>)
    {
        if (lhs == std::numeric_limits<T>::min() && rhs == -1)
        {
            return T{0};
        }
    }
    return static_cast<T>(lhs % rhs);
}

// Sum (first + i) % Divisor with signed remainders and wrapping i32 dividends.
// A u32 count crosses the signed wrap boundary at most once.
template <std::uint32_t Divisor, std::uint32_t FixedCount = 0>
[[nodiscard]] constexpr std::int64_t consecutiveRemainderSum(std::int32_t first, std::uint32_t count) noexcept
{
    static_assert(Divisor > 0 && Divisor <= std::numeric_limits<std::int32_t>::max());
    constexpr auto d = std::int64_t{Divisor};
    constexpr auto cycle = d * (d - 1) / 2;
    constexpr auto phaseSum = [](std::int64_t phase, std::uint32_t length) noexcept
    {
        const auto tail = static_cast<std::int64_t>(length % Divisor);
        const auto extra = phase + tail <= d ? phase * tail : (d - phase) * (d - tail);
        return (length / Divisor) * cycle + tail * (tail - 1) / 2 + extra;
    };
    // Bound both the table footprint and the width of every complete sum.
    if constexpr (FixedCount > 0 && Divisor <= 128 && FixedCount <= std::numeric_limits<std::uint16_t>::max() / Divisor)
    {
        if (count == FixedCount &&
            static_cast<std::uint32_t>(first) <=
                static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()) - (FixedCount - 1))
        {
            static constexpr auto sums = [phaseSum]
            {
                std::array<std::uint16_t, Divisor> result{};
                for (std::uint32_t phase = 0; phase < Divisor; ++phase)
                {
                    result[phase] = static_cast<std::uint16_t>(phaseSum(phase, FixedCount));
                }
                return result;
            }();
            return sums[static_cast<std::uint32_t>(first) % Divisor];
        }
    }
    const auto end = std::int64_t{first} + count;
    if (first >= 0 && end <= std::int64_t{std::numeric_limits<std::int32_t>::max()} + 1)
    {
        const auto phase = static_cast<std::int64_t>(static_cast<std::uint32_t>(first) % Divisor);
        return phaseSum(phase, count);
    }
    // F(x + 1) - F(x) = x % Divisor. Reflect negative dividends, including
    // the first one. Over a complete i32 turn all opposite pairs cancel.
    const auto prefix = [](std::int32_t x) noexcept -> std::int64_t
    {
        const auto length = static_cast<std::uint32_t>(x < 0 ? 1 - std::int64_t{x} : x);
        const auto tail = static_cast<std::int64_t>(length % Divisor);
        return (length / Divisor) * cycle + tail * (tail - 1) / 2;
    };
    constexpr auto turn = std::numeric_limits<std::int32_t>::min() % static_cast<std::int32_t>(Divisor);
    return prefix(static_cast<std::int32_t>(end)) - prefix(first) +
           (end > std::numeric_limits<std::int32_t>::max() ? turn : 0);
}

template <WrappingInteger T, WrappingInteger Count>
[[nodiscard]] constexpr std::expected<T, DiagnosticCode> wrappingShiftLeft(T value, Count count) noexcept
{
    constexpr auto kWidth = std::numeric_limits<std::make_unsigned_t<T>>::digits;
    // Count has at least 8 bits, while the value width is at most 64. Every
    // negative count becomes at least 128, so one unsigned comparison rejects
    // both negative and excessive counts without truncating valid counts.
    if (static_cast<std::make_unsigned_t<Count>>(count) >= kWidth)
    {
        return std::unexpected(DiagnosticCode::InvalidShiftCount);
    }
    return static_cast<T>(static_cast<std::uintmax_t>(value) << static_cast<std::uint32_t>(count));
}

} // namespace litrity::runtime
