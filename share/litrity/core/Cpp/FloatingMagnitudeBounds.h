#pragma once

#include "Compiler/TypedIR.h"
#include "Runtime/FloatingArithmetic.h"

#include <algorithm>
#include <bit>
#include <cstdint>

namespace litrity::cpp_detail
{
// A known value is finite with magnitude at most 2^exponent (or exactly zero).
// A representable power of two also encloses every rounded result in that interval.
struct FloatingMagnitudeBounds
{
    struct Bound
    {
        std::int32_t exponent = 0;
        bool known = false;
        bool zero = false;
    };

    [[nodiscard]] static Bound integerBound(ValueType type) noexcept
    {
        if (type == ValueType::Bool)
        {
            return {0, true, false};
        }
        return isIntegerType(type)
                   ? Bound{static_cast<std::int32_t>(integerBitWidth(type) - (isSignedIntegerType(type) ? 1U : 0U)),
                           true,
                           false}
                   : Bound{};
    }

    [[nodiscard]] static bool finite(Bound value, ValueType type) noexcept
    {
        return value.known && (value.zero || value.exponent <= (type == ValueType::F32 ? 127 : 1023));
    }

    [[nodiscard]] static Bound rounded(Bound value, ValueType type) noexcept
    {
        if (!finite(value, type))
        {
            return {};
        }
        if (!value.zero)
        {
            value.exponent = std::max(value.exponent, type == ValueType::F32 ? -149 : -1074);
        }
        return value;
    }

    template <typename T> [[nodiscard]] static Bound floatingConstant(T input) noexcept
    {
        using Arithmetic = runtime::detail::BinaryArithmetic<T>;
        const auto bits = std::bit_cast<typename Arithmetic::Bits>(input) & ~Arithmetic::kSign;
        if (bits == 0)
        {
            return {0, true, true};
        }
        if (bits >= Arithmetic::kInfinity)
        {
            return {};
        }
        const auto exponent = static_cast<std::int32_t>(bits >> Arithmetic::kFractionBits);
        if (exponent == 0)
        {
            return {static_cast<std::int32_t>(std::bit_width(bits - 1)) + 1 - Arithmetic::kBias -
                        static_cast<std::int32_t>(Arithmetic::kFractionBits),
                    true,
                    false};
        }
        return {exponent - Arithmetic::kBias + ((bits & Arithmetic::kFractionMask) != 0 ? 1 : 0), true, false};
    }

    [[nodiscard]] static Bound sum(Bound first, Bound second) noexcept
    {
        if (!first.known || !second.known)
        {
            return {};
        }
        if (first.zero)
        {
            return second;
        }
        if (second.zero)
        {
            return first;
        }
        return {std::max(first.exponent, second.exponent) + 1, true, false};
    }

    [[nodiscard]] static Bound product(Bound first, Bound second) noexcept
    {
        if (!first.known || !second.known)
        {
            return {};
        }
        if (first.zero || second.zero)
        {
            return {0, true, true};
        }
        return {first.exponent + second.exponent, true, false};
    }

    [[nodiscard]] static Bound evaluateFloating(const IrInstruction& value, ValueType type, Bound a, Bound b) noexcept
    {
        Bound result;
        switch (value.opcode)
        {
        case IrOpcode::LoadFloat:
            return type == ValueType::F32 ? floatingConstant(runtime::narrowFloating(value.floatImmediate))
                                          : floatingConstant(value.floatImmediate);
        case IrOpcode::Move:
        case IrOpcode::NegateFloat:
        case IrOpcode::ConvertNumericChecked:
            result = a;
            break;
        case IrOpcode::AddFloat:
        case IrOpcode::SubtractFloat:
            result = sum(a, b);
            break;
        case IrOpcode::MultiplyFloat:
            result = product(a, b);
            break;
        default:
            return {};
        }
        return rounded(result, type);
    }
};

}
