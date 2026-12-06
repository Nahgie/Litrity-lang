#pragma once

#include "Cpp/ScalarRuntime.h"
#include "Runtime/FloatingArithmetic.h"
#include "Runtime/FloatingEnvironment.h"
#include "Runtime/IntegerConversion.h"
#include "Runtime/NumericApprox.h"
#include "Runtime/NumericCore.h"

#include <cmath>

namespace litrity::cpp_runtime
{

template <typename T>
concept Floating = std::same_as<T, float> || std::same_as<T, double>;

// Only the outer entry changes the environment. The internal callable is
// statically noexcept; explicit language failures return before restoring the
// host's rounding and sticky flags. No scope or allocation is added per operator.
template <typename Callable> [[nodiscard]] auto withFloatingEnvironment(Callable&& callable) noexcept
{
    const auto invoke = [&](const runtime::FloatingEnvironment& host) noexcept
    {
        if constexpr (std::is_invocable_v<Callable&, const runtime::FloatingEnvironment&>)
        {
            static_assert(std::is_nothrow_invocable_v<Callable&, const runtime::FloatingEnvironment&>);
            return callable(host);
        }
        else
        {
            static_cast<void>(host);
            static_assert(noexcept(callable()));
            return callable();
        }
    };
    using Result = decltype(invoke(std::declval<const runtime::FloatingEnvironment&>()));
    const auto failure = []() noexcept -> Result
    {
        return std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, 0});
    };
    runtime::FloatingEnvironment host;
    if (host.captureAndInstallCanonical() != runtime::FloatingEnvironment::EntryStatus::Active)
    {
        return failure();
    }
    const auto result = invoke(host);
    if (!host.restore())
    {
        return failure();
    }
    return result;
}

template <runtime::FloatingOperation Operation, Floating T> [[nodiscard]] T floatingArithmetic(T left, T right) noexcept
{
    if constexpr (FLT_EVAL_METHOD == 0 || (FLT_EVAL_METHOD == 1 && std::same_as<T, double>))
    {
        // The evaluation format already has the declared range and precision.
        // Domain/overflow classification still occurs before native arithmetic.
        T result;
        runtime::calculateFloating<Operation>(left, right, result);
        return result;
    }
    else
    {
        // Preserve the explicit width barrier on excess-precision targets.
        volatile T rounded;
        runtime::calculateFloating<Operation>(left, right, rounded);
        return static_cast<T>(rounded);
    }
}

// Emitted only after a whole-loop range proof and its parameter guards. The
// ordinary path retains classification for every rejected input or format.
template <bool ProvenFinite, runtime::FloatingOperation Operation, Floating T>
    requires(Operation == runtime::FloatingOperation::Add || Operation == runtime::FloatingOperation::Subtract ||
             Operation == runtime::FloatingOperation::Multiply)
[[nodiscard]] T finiteFloatingArithmetic(T left, T right) noexcept
{
    if constexpr (ProvenFinite && (FLT_EVAL_METHOD == 0 || (FLT_EVAL_METHOD == 1 && std::same_as<T, double>)))
    {
        if constexpr (Operation == runtime::FloatingOperation::Add)
        {
            return left + right;
        }
        else if constexpr (Operation == runtime::FloatingOperation::Subtract)
        {
            return left - right;
        }
        else
        {
            return left * right;
        }
    }
    else
    {
        return floatingArithmetic<Operation>(left, right);
    }
}

template <Floating From, Integer To> [[nodiscard]] bool truncateInteger(From value, From& rounded, To& output) noexcept
{
    constexpr int kIntegerDigits = std::numeric_limits<To>::digits;
    constexpr auto kUpper = static_cast<From>(runtime::integerUpperExclusive(kIntegerDigits));
    // Values between min-1 and min truncate to min. When min-1 cannot be
    // represented, the next float below min already lies outside that interval.
    constexpr bool kClosedLower = std::is_signed_v<To> && std::numeric_limits<From>::digits <= kIntegerDigits;
    constexpr auto kLower = std::is_unsigned_v<To> ? From{-1} : (kClosedLower ? -kUpper : -kUpper - From{1});
    if (!(value < kUpper && (kClosedLower ? value >= kLower : value > kLower)))
    {
        rounded = std::trunc(value);
        return false;
    }
    if constexpr (std::is_unsigned_v<To> && FLT_EVAL_METHOD != 0)
    {
        rounded = std::trunc(value);
        output = static_cast<To>(runtime::finiteIntegralToUnsigned(rounded));
    }
    else
    {
        const auto integer = static_cast<To>(value);
        // Removing fractional bits leaves an exactly representable float.
        // Restore the sign even when a negative fraction converted to zero.
        rounded = std::copysign(static_cast<From>(integer), value);
        output = integer;
    }
    return true;
}

template <typename To, typename From>
    requires((Floating<To> && (Integer<From> || Floating<From>)) || (Integer<To> && Floating<From>))
[[nodiscard]] std::expected<To, DiagnosticCode> numericConvert(From value) noexcept
{
    if constexpr (Floating<To> && Integer<From>)
    {
        return runtime::integerToFloating<To>(value);
    }
    else if constexpr (std::same_as<From, float> && std::same_as<To, double>)
    {
        // Safe widening preserves the whole binary32 domain, including the
        // special values required by mixed-width math.min/max and comparisons.
        return static_cast<double>(value);
    }
    else if constexpr (Floating<To>)
    {
        const To converted = [&]() noexcept
        {
            if constexpr (std::same_as<To, float> && std::same_as<From, double>)
            {
                return runtime::narrowFloating(value);
            }
            else
            {
                return static_cast<To>(value);
            }
        }();
        return converted;
    }
    else
    {
        To converted;
        if (!runtime::tryConvertIntegerExact(value, converted))
        {
            return std::unexpected(DiagnosticCode::InvalidConversion);
        }
        return converted;
    }
}

template <Floating T>
[[nodiscard]] std::expected<bool, DiagnosticCode>
approximate(T left, T right, T absoluteTolerance, T relativeTolerance) noexcept
{
    const auto result = runtime::approximateEquality(left, right, absoluteTolerance, relativeTolerance);
    if (result < 0)
    {
        return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
    }
    return result != 0;
}

template <Floating To, Integer From> [[nodiscard]] bool tryExact(From value, To& output) noexcept
{
    const auto raw = static_cast<std::uint64_t>(value);
    bool negative = false;
    if constexpr (std::is_signed_v<From>)
    {
        negative = value < 0;
    }
    const std::uint64_t magnitude = negative ? std::uint64_t{0} - raw : raw;
    if (magnitude != 0 && std::bit_width(magnitude) - std::countr_zero(magnitude) > std::numeric_limits<To>::digits)
    {
        return false;
    }
    output = runtime::integerToFloating<To>(value);
    return true;
}

} // namespace litrity::cpp_runtime
