#pragma once

#include "Compiler/TypedIR.h"
#include "Runtime/ScalarLibrary.h"

namespace litrity
{
// Compiler and VM scalar transport uses sign-extended integers and widened F32.
template <typename T> [[nodiscard]] std::uint64_t libraryScalarBits(T value) noexcept
{
    if constexpr (std::is_floating_point_v<T>)
    {
        return std::bit_cast<std::uint64_t>(static_cast<double>(value));
    }
    else if constexpr (std::is_signed_v<T>)
    {
        return std::bit_cast<std::uint64_t>(static_cast<std::int64_t>(value));
    }
    else
    {
        return static_cast<std::uint64_t>(value);
    }
}

template <typename T> [[nodiscard]] T libraryScalarValue(std::uint64_t bits) noexcept
{
    if constexpr (std::is_floating_point_v<T>)
    {
        return static_cast<T>(std::bit_cast<double>(bits));
    }
    else if constexpr (std::is_signed_v<T>)
    {
        return static_cast<T>(std::bit_cast<std::int64_t>(bits));
    }
    else
    {
        return static_cast<T>(bits);
    }
}

[[nodiscard]] inline std::expected<std::uint64_t, runtime::MathError>
evaluateScalarLibrary(runtime::LibraryOperation operation,
                      ValueType type,
                      const std::array<std::uint64_t, 3>& arguments,
                      bool wrapping,
                      runtime::MathEvaluationContext evaluation = {})
{
    const auto* signature = runtime::librarySignature(static_cast<std::uint32_t>(operation));
    if (signature == nullptr)
    {
        return std::unexpected(runtime::MathError::InvalidOperation);
    }
    const auto evaluate = [&]<typename T>() -> std::expected<std::uint64_t, runtime::MathError>
    {
        const T first = libraryScalarValue<T>(arguments[0]);
        if (signature->scope == "bits")
        {
            if constexpr (std::is_unsigned_v<T>)
            {
                return runtime::bitFunction(
                    runtime::libraryBitFunction(operation), first, static_cast<std::uint32_t>(arguments[1]));
            }
            else
            {
                return std::unexpected(runtime::MathError::InvalidOperation);
            }
        }
        if (operation == runtime::LibraryOperation::MathSignBit ||
            operation == runtime::LibraryOperation::MathIsNormal ||
            operation == runtime::LibraryOperation::MathIsSubnormal)
        {
            if constexpr (std::is_floating_point_v<T>)
            {
                const bool value = operation == runtime::LibraryOperation::MathSignBit ? runtime::floatingSignBit(first)
                                   : operation == runtime::LibraryOperation::MathIsNormal
                                       ? runtime::floatingIsNormal(first)
                                       : runtime::floatingIsSubnormal(first);
                return value ? std::uint64_t{1} : std::uint64_t{0};
            }
            else
            {
                return std::unexpected(runtime::MathError::InvalidOperation);
            }
        }
        if (operation == runtime::LibraryOperation::MathDegrees || operation == runtime::LibraryOperation::MathRadians)
        {
            if constexpr (std::is_floating_point_v<T>)
            {
                return libraryScalarBits(
                    operation == runtime::LibraryOperation::MathDegrees
                        ? runtime::angleConversionValue<runtime::LibraryOperation::MathDegrees>(first)
                        : runtime::angleConversionValue<runtime::LibraryOperation::MathRadians>(first));
            }
            else
            {
                return std::unexpected(runtime::MathError::InvalidOperation);
            }
        }
        const auto value = runtime::standardMath::call(runtime::libraryMathFunction(operation),
                                                       first,
                                                       libraryScalarValue<T>(arguments[1]),
                                                       libraryScalarValue<T>(arguments[2]),
                                                       wrapping,
                                                       evaluation);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        return libraryScalarBits(*value);
    };
    switch (type)
    {
    case ValueType::I8:
        return evaluate.operator()<std::int8_t>();
    case ValueType::I16:
        return evaluate.operator()<std::int16_t>();
    case ValueType::I32:
        return evaluate.operator()<std::int32_t>();
    case ValueType::I64:
        return evaluate.operator()<std::int64_t>();
    case ValueType::U8:
        return evaluate.operator()<std::uint8_t>();
    case ValueType::U16:
        return evaluate.operator()<std::uint16_t>();
    case ValueType::U32:
        return evaluate.operator()<std::uint32_t>();
    case ValueType::U64:
        return evaluate.operator()<std::uint64_t>();
    case ValueType::F32:
        return evaluate.operator()<float>();
    case ValueType::F64:
        return evaluate.operator()<double>();
    default:
        return std::unexpected(runtime::MathError::InvalidOperation);
    }
}
} // namespace litrity
