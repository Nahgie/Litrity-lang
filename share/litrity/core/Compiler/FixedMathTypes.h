#pragma once
#include "Compiler/TypedIR.h"
#include "Runtime/FixedMathSignature.h"

namespace litrity::detail
{
[[nodiscard]] constexpr ValueType fixedMathType(runtime::FixedMathType kind, ValueType width) noexcept
{
    using enum runtime::FixedMathType;
    switch (kind)
    {
    case Floating:
    case FloatOutput:
        return width;
    case Direction:
        return ValueType::F64;
    case U32:
    case U32Output:
        return ValueType::U32;
    case U64:
    case U64Output:
        return ValueType::U64;
    case BoolOutput:
        return ValueType::Bool;
    default:
        return ValueType::Invalid;
    }
}

[[nodiscard]] constexpr ValueType fixedMathResultType(runtime::LibraryResult kind, ValueType width) noexcept
{
    switch (kind)
    {
    case runtime::LibraryResult::Same:
        return width;
    case runtime::LibraryResult::Bool:
        return ValueType::Bool;
    case runtime::LibraryResult::U32:
        return ValueType::U32;
    case runtime::LibraryResult::U64:
        return ValueType::U64;
    default:
        return ValueType::Invalid;
    }
}
} // namespace litrity::detail
