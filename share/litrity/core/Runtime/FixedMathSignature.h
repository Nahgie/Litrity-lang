#pragma once
#include "Runtime/LibraryOperation.h"

namespace litrity::runtime
{
enum class FixedMathType : std::uint8_t
{
    Floating,
    Direction,
    U32,
    U64,
    FloatOutput,
    BoolOutput,
    U32Output,
    U64Output
};

[[nodiscard]] constexpr bool fixedMathOperation(LibraryOperation op) noexcept
{
    return op >= LibraryOperation::MathNextToward && op <= LibraryOperation::MathTrySphNeumann;
}

[[nodiscard]] constexpr bool specialMathTry(LibraryOperation op) noexcept
{
    return op >= LibraryOperation::MathTryAssocLaguerre && op <= LibraryOperation::MathTrySphNeumann;
}

[[nodiscard]] constexpr LibraryOperation specialMathBase(LibraryOperation op) noexcept
{
    if (specialMathTry(op))
    {
        return static_cast<LibraryOperation>(static_cast<std::uint32_t>(op) -
                                             static_cast<std::uint32_t>(LibraryOperation::MathTryAssocLaguerre) +
                                             static_cast<std::uint32_t>(LibraryOperation::MathAssocLaguerre));
    }
    return op;
}

[[nodiscard]] constexpr unsigned specialMathOrders(LibraryOperation op) noexcept
{
    switch (specialMathBase(op))
    {
    case LibraryOperation::MathAssocLaguerre:
    case LibraryOperation::MathAssocLegendre:
    case LibraryOperation::MathSphLegendre:
        return 2;
    case LibraryOperation::MathHermite:
    case LibraryOperation::MathLaguerre:
    case LibraryOperation::MathLegendre:
    case LibraryOperation::MathSphBessel:
    case LibraryOperation::MathSphNeumann:
        return 1;
    default:
        return 0;
    }
}

[[nodiscard]] constexpr FixedMathType fixedMathArgument(LibraryOperation op, unsigned index) noexcept
{
    using enum LibraryOperation;
    using enum FixedMathType;
    switch (op)
    {
    case MathNextToward:
        return index == 0 ? Floating : Direction;
    case MathRoundEvenWithStatus:
    case MathRoundAwayWithStatus:
    case MathRoundDownWithStatus:
    case MathRoundUpWithStatus:
    case MathRoundZeroWithStatus:
        return index == 0 ? Floating : BoolOutput;
    case MathNanBits32:
    case MathTryNanPayload32:
        return index == 0 ? U32 : U32Output;
    case MathNanBits64:
    case MathTryNanPayload64:
        return index == 0 ? U64 : U64Output;
    default:
        if (specialMathTry(op) && index == librarySignature(static_cast<std::uint32_t>(op))->argumentCount - 1)
        {
            return FloatOutput;
        }
        return index < specialMathOrders(op) ? U32 : Floating;
    }
}

[[nodiscard]] constexpr bool fixedMathOutput(FixedMathType kind) noexcept
{
    return kind == FixedMathType::FloatOutput || kind == FixedMathType::BoolOutput ||
           kind == FixedMathType::U32Output || kind == FixedMathType::U64Output;
}
} // namespace litrity::runtime
