#pragma once

#include "Runtime/BitFunctions.h"
#include "Runtime/LibraryOperation.h"
#include "Runtime/MathEvaluation.h"
#include "Runtime/StandardMath.h"

#include <tuple>
#include <type_traits>

namespace litrity::runtime
{
template <mathDetails::Float T> [[nodiscard]] constexpr bool floatingIsSubnormal(T value) noexcept
{
    using Binary = detail::BinaryArithmetic<T>;
    const auto magnitude = std::bit_cast<typename Binary::Bits>(value) & ~Binary::kSign;
    return magnitude != 0 && magnitude < Binary::kHidden;
}

template <LibraryOperation Operation, mathDetails::Float T> [[nodiscard]] T angleConversionValue(T value) noexcept
{
    static_assert(Operation == LibraryOperation::MathDegrees || Operation == LibraryOperation::MathRadians);
    // Each exact ratio (180/pi or pi/180) is rounded directly to the input
    // width. Do not divide by an already rounded pi or widen a binary32 factor.
    constexpr T kFactor = []
    {
        if constexpr (std::is_same_v<T, float>)
        {
            constexpr std::uint32_t kBits = Operation == LibraryOperation::MathDegrees ? 0x42652ee1U : 0x3c8efa35U;
            return std::bit_cast<float>(kBits);
        }
        else
        {
            constexpr std::uint64_t kBits =
                Operation == LibraryOperation::MathDegrees ? 0x404ca5dc1a63c1f8ULL : 0x3f91df46a2529d39ULL;
            return std::bit_cast<double>(kBits);
        }
    }();
    T result{};
    calculateFloating<FloatingOperation::Multiply>(value, kFactor, result);
    return result;
}

[[nodiscard]] constexpr MathFunction libraryMathFunction(LibraryOperation operation) noexcept
{
    switch (operation)
    {
    case LibraryOperation::MathClamp:
        return MathFunction::Clamp;
    case LibraryOperation::MathGcd:
        return MathFunction::Gcd;
    case LibraryOperation::MathLcm:
        return MathFunction::Lcm;
    case LibraryOperation::MathMidpoint:
        return MathFunction::Midpoint;
    case LibraryOperation::MathSqrt:
        return MathFunction::Sqrt;
    case LibraryOperation::MathCopySign:
        return MathFunction::CopySign;
    case LibraryOperation::MathNextAfter:
        return MathFunction::NextAfter;
    case LibraryOperation::MathFmod:
        return MathFunction::Fmod;
    case LibraryOperation::MathRemainder:
        return MathFunction::Remainder;
    case LibraryOperation::MathFma:
        return MathFunction::Fma;
    case LibraryOperation::MathLerp:
        return MathFunction::Lerp;
    case LibraryOperation::MathHypot2:
    case LibraryOperation::MathHypot3:
        return MathFunction::Hypot;
    case LibraryOperation::MathCbrt:
        return MathFunction::Cbrt;
    case LibraryOperation::MathExp:
        return MathFunction::Exp;
    case LibraryOperation::MathExp2:
        return MathFunction::Exp2;
    case LibraryOperation::MathExpm1:
        return MathFunction::Expm1;
    case LibraryOperation::MathLog:
        return MathFunction::Log;
    case LibraryOperation::MathLog2:
        return MathFunction::Log2;
    case LibraryOperation::MathLog10:
        return MathFunction::Log10;
    case LibraryOperation::MathLog1p:
        return MathFunction::Log1p;
    case LibraryOperation::MathPow:
        return MathFunction::Pow;
    case LibraryOperation::MathSin:
        return MathFunction::Sin;
    case LibraryOperation::MathCos:
        return MathFunction::Cos;
    case LibraryOperation::MathTan:
        return MathFunction::Tan;
    case LibraryOperation::MathAsin:
        return MathFunction::Asin;
    case LibraryOperation::MathAcos:
        return MathFunction::Acos;
    case LibraryOperation::MathAtan:
        return MathFunction::Atan;
    case LibraryOperation::MathAtan2:
        return MathFunction::Atan2;
    case LibraryOperation::MathSinh:
        return MathFunction::Sinh;
    case LibraryOperation::MathCosh:
        return MathFunction::Cosh;
    case LibraryOperation::MathTanh:
        return MathFunction::Tanh;
    case LibraryOperation::MathAsinh:
        return MathFunction::Asinh;
    case LibraryOperation::MathAcosh:
        return MathFunction::Acosh;
    case LibraryOperation::MathAtanh:
        return MathFunction::Atanh;
    case LibraryOperation::MathErf:
        return MathFunction::Erf;
    case LibraryOperation::MathErfc:
        return MathFunction::Erfc;
    case LibraryOperation::MathTgamma:
        return MathFunction::Tgamma;
    case LibraryOperation::MathLgamma:
        return MathFunction::Lgamma;
    case LibraryOperation::MathLogb:
        return MathFunction::Logb;
    case LibraryOperation::MathFdim:
        return MathFunction::Fdim;
    case LibraryOperation::MathFmin:
        return MathFunction::Fmin;
    case LibraryOperation::MathFmax:
        return MathFunction::Fmax;
    case LibraryOperation::MathTryAcosh:
        return MathFunction::Acosh;
    case LibraryOperation::MathTryAtanh:
        return MathFunction::Atanh;
    case LibraryOperation::MathTryTgamma:
        return MathFunction::Tgamma;
    case LibraryOperation::MathTryLgamma:
        return MathFunction::Lgamma;
    case LibraryOperation::MathTryLogb:
        return MathFunction::Logb;
    case LibraryOperation::MathTryAbs:
        return MathFunction::Abs;
    case LibraryOperation::MathTryGcd:
        return MathFunction::Gcd;
    case LibraryOperation::MathTryLcm:
        return MathFunction::Lcm;
    case LibraryOperation::MathTrySqrt:
        return MathFunction::Sqrt;
    case LibraryOperation::MathTryLog:
        return MathFunction::Log;
    case LibraryOperation::MathTryLog2:
        return MathFunction::Log2;
    case LibraryOperation::MathTryLog10:
        return MathFunction::Log10;
    case LibraryOperation::MathTryLog1p:
        return MathFunction::Log1p;
    case LibraryOperation::MathTryAsin:
        return MathFunction::Asin;
    case LibraryOperation::MathTryAcos:
        return MathFunction::Acos;
    case LibraryOperation::MathTryPow:
        return MathFunction::Pow;
    default:
        return static_cast<MathFunction>(255);
    }
}

[[nodiscard]] constexpr BitFunction libraryBitFunction(LibraryOperation operation) noexcept
{
    return static_cast<BitFunction>(static_cast<std::uint32_t>(operation) -
                                    static_cast<std::uint32_t>(LibraryOperation::BitPopcount));
}

template <LibraryOperation Operation, typename T>
using LibraryResultType = std::conditional_t<
    kLibrarySignatures[static_cast<std::uint32_t>(Operation)].result == LibraryResult::Bool,
    bool,
    std::conditional_t<kLibrarySignatures[static_cast<std::uint32_t>(Operation)].result == LibraryResult::U32,
                       std::uint32_t,
                       T>>;

[[nodiscard]] constexpr bool scalarLibraryReturnsValue(LibraryOperation operation) noexcept
{
    const auto index = static_cast<std::uint32_t>(operation);
    if (index >= kLibrarySignatures.size())
    {
        return false;
    }
    const auto& signature = kLibrarySignatures[index];
    return signature.arguments == LibraryArguments::Floating && signature.result == LibraryResult::Same &&
           (operation == LibraryOperation::MathDegrees || operation == LibraryOperation::MathRadians ||
            totalFloatingMath(libraryMathFunction(operation)));
}

// Only total floating operations expose this value-only result channel.
template <LibraryOperation Operation, mathDetails::Float T, typename... Arguments>
    requires(scalarLibraryReturnsValue(Operation))
[[nodiscard]] T scalarLibraryValue(T first, Arguments... arguments) noexcept
{
    constexpr auto kSignature = kLibrarySignatures[static_cast<std::uint32_t>(Operation)];
    static_assert(sizeof...(Arguments) + 1 == kSignature.argumentCount);
    if constexpr (Operation == LibraryOperation::MathDegrees || Operation == LibraryOperation::MathRadians)
    {
        return angleConversionValue<Operation>(first);
    }
    else
    {
        const std::array<T, 3> values{first, arguments...};
        return standardMath::value<libraryMathFunction(Operation)>(values[0], values[1], values[2]);
    }
}

// Generated code selects the operation statically; only its kernel is instantiated.
template <LibraryOperation Operation, bool Wrapping, typename T, typename... Arguments>
[[nodiscard]] std::expected<LibraryResultType<Operation, T>, MathError>
scalarLibraryCall(T first, Arguments... arguments) noexcept(Operation != LibraryOperation::MathPow)
{
    constexpr auto kSignature = kLibrarySignatures[static_cast<std::uint32_t>(Operation)];
    static_assert(sizeof...(Arguments) + 1 == kSignature.argumentCount);
    using Result = LibraryResultType<Operation, T>;
    if constexpr (Operation == LibraryOperation::MathSignBit)
    {
        return floatingSignBit(first);
    }
    else if constexpr (Operation == LibraryOperation::MathIsNormal)
    {
        return floatingIsNormal(first);
    }
    else if constexpr (Operation == LibraryOperation::MathIsSubnormal)
    {
        return floatingIsSubnormal(first);
    }
    else if constexpr (Operation == LibraryOperation::MathDegrees || Operation == LibraryOperation::MathRadians)
    {
        return angleConversionValue<Operation>(first);
    }
    else if constexpr (kSignature.scope == "bits")
    {
        std::uint32_t count = 0;
        if constexpr (sizeof...(Arguments) == 1)
        {
            count = std::get<0>(std::tuple{arguments...});
        }
        const auto value = bitFunction(libraryBitFunction(Operation), first, count);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        return static_cast<Result>(*value);
    }
    else
    {
        const std::array<T, 3> values{first, arguments...};
        return standardMath::call<libraryMathFunction(Operation)>(values[0], values[1], values[2], Wrapping);
    }
}

template <LibraryOperation Operation, bool Wrapping, typename T, typename... Arguments>
[[nodiscard]] std::expected<LibraryResultType<Operation, T>, MathError>
scalarLibraryCallWithContext(MathEvaluationContext evaluation, T first, Arguments... arguments)
{
    if constexpr (Operation == LibraryOperation::MathPow && std::is_floating_point_v<T>)
    {
        constexpr auto kSignature = kLibrarySignatures[static_cast<std::uint32_t>(Operation)];
        static_assert(sizeof...(Arguments) + 1 == kSignature.argumentCount);
        const std::array<T, 3> values{first, arguments...};
        return standardMath::call(
            libraryMathFunction(Operation), values[0], values[1], values[2], Wrapping, evaluation);
    }
    else
    {
        return scalarLibraryCall<Operation, Wrapping>(first, arguments...);
    }
}
} // namespace litrity::runtime
