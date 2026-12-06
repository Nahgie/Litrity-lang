#pragma once

#include "Cpp/MemoryDomain.h"
#include "Diagnostics/DiagnosticRegistry.h"
#include "Runtime/C99Numeric.h"
#include "Runtime/FixedMath.h"

#include <expected>
#include <type_traits>

namespace litrity::cpp_runtime
{
namespace c99_numeric_detail
{
template <typename Memory, typename Target, typename T>
[[nodiscard]] std::expected<void, DiagnosticCode> publish(Memory&& memory, const Target& target, T value) noexcept
{
    if constexpr (std::is_pointer_v<Target>)
    {
        if (target == nullptr)
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        *target = value;
        return {};
    }
    else
    {
        return target.store(memory, value);
    }
}
} // namespace c99_numeric_detail

[[nodiscard]] inline std::expected<double, DiagnosticCode>
betaWithSlot(runtime::BetaEvaluation& beta, double x, double y)
{
    return beta(x, y).transform_error(
        [](runtime::MathError)
        {
            return DiagnosticCode::RuntimeInvalidArgument;
        });
}

template <typename R> [[nodiscard]] R fixedMathRead(std::uint64_t word) noexcept
{
    if constexpr (std::is_floating_point_v<R>)
    {
        return static_cast<R>(std::bit_cast<double>(word));
    }
    else
    {
        return static_cast<R>(word);
    }
}

template <runtime::LibraryOperation Op, typename T, typename Memory, typename Target>
[[nodiscard]] auto fixedMath(const std::array<std::uint64_t, 3>& words, Memory&& memory, const Target& target)
{
    constexpr auto signature = runtime::kLibrarySignatures[static_cast<std::uint32_t>(Op)];
    using R = std::conditional_t<
        signature.result == runtime::LibraryResult::Bool,
        bool,
        std::conditional_t<signature.result == runtime::LibraryResult::U32,
                           std::uint32_t,
                           std::conditional_t<signature.result == runtime::LibraryResult::U64, std::uint64_t, T>>>;
    using Result = std::expected<R, DiagnosticCode>;
    const auto value = runtime::evaluateFixedMath<T>(Op, words);
    if (!value)
    {
        return Result{std::unexpected(DiagnosticCode::RuntimeInvalidArgument)};
    }
    constexpr auto last = runtime::fixedMathArgument(Op, signature.argumentCount - 1);
    if constexpr (runtime::fixedMathOutput(last))
    {
        using Out = std::conditional_t<
            last == runtime::FixedMathType::FloatOutput,
            T,
            std::conditional_t<
                last == runtime::FixedMathType::BoolOutput,
                bool,
                std::conditional_t<last == runtime::FixedMathType::U32Output, std::uint32_t, std::uint64_t>>>;
        if (value->publish)
        {
            const auto stored = c99_numeric_detail::publish(memory, target, fixedMathRead<Out>(value->output));
            if (!stored)
            {
                return Result{std::unexpected(stored.error())};
            }
        }
    }
    return Result{fixedMathRead<R>(value->value)};
}

template <runtime::mathDetails::Float T>
[[nodiscard]] std::expected<T, DiagnosticCode> c99Scale(T value, std::int64_t exponent) noexcept
{
    return runtime::scaleBinary(value, exponent);
}

template <runtime::mathDetails::Float T>
[[nodiscard]] std::expected<std::int32_t, DiagnosticCode> c99Ilogb(T value) noexcept
{
    const auto result = runtime::integerExponent(value);
    return result
               ? std::expected<std::int32_t, DiagnosticCode>{*result}
               : std::expected<std::int32_t, DiagnosticCode>{std::unexpected(DiagnosticCode::RuntimeInvalidArgument)};
}

template <typename Memory, runtime::mathDetails::Float T, typename Target>
[[nodiscard]] std::expected<bool, DiagnosticCode> c99TryIlogb(Memory&& memory, T value, const Target& target) noexcept
{
    const auto result = runtime::integerExponent(value);
    if (!result)
    {
        return false;
    }
    const auto stored = c99_numeric_detail::publish(memory, target, *result);
    return stored ? std::expected<bool, DiagnosticCode>{true}
                  : std::expected<bool, DiagnosticCode>{std::unexpected(stored.error())};
}

template <typename Memory, runtime::mathDetails::Float T, typename Target>
[[nodiscard]] std::expected<T, DiagnosticCode> c99Frexp(Memory&& memory, T value, const Target& target) noexcept
{
    std::int32_t exponent = 0;
    const auto fraction = runtime::splitExponent(value, exponent);
    const auto stored = c99_numeric_detail::publish(memory, target, exponent);
    return stored ? std::expected<T, DiagnosticCode>{fraction}
                  : std::expected<T, DiagnosticCode>{std::unexpected(stored.error())};
}

template <typename Memory, runtime::mathDetails::Float T, typename Target>
[[nodiscard]] std::expected<T, DiagnosticCode> c99Modf(Memory&& memory, T value, const Target& target) noexcept
{
    T integral{};
    const auto fraction = runtime::splitFraction(value, integral);
    const auto stored = c99_numeric_detail::publish(memory, target, integral);
    return stored ? std::expected<T, DiagnosticCode>{fraction}
                  : std::expected<T, DiagnosticCode>{std::unexpected(stored.error())};
}

template <typename Memory, runtime::mathDetails::Float T, typename Target>
[[nodiscard]] std::expected<T, DiagnosticCode>
c99Remquo(Memory&& memory, T first, T second, const Target& target) noexcept
{
    std::int32_t quotient = 0;
    const auto remainder = runtime::quotientRemainder(first, second, quotient);
    if (!remainder)
    {
        return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
    }
    const auto stored = c99_numeric_detail::publish(memory, target, quotient);
    return stored ? std::expected<T, DiagnosticCode>{*remainder}
                  : std::expected<T, DiagnosticCode>{std::unexpected(stored.error())};
}
} // namespace litrity::cpp_runtime
