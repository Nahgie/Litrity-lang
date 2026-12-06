#pragma once

#include "Compiler/TypedIR.h"
#include "Runtime/IntegerWrapping.h"

#include <optional>

namespace litrity::cpp_detail
{

// coefficient * input + offset in the Release i32 ring.
struct AffineI32
{
    std::uint32_t coefficient = 0;
    std::uint32_t offset = 0;

    [[nodiscard]] static constexpr std::optional<AffineI32> binary(IrOpcode opcode, AffineI32 left, AffineI32 right)
    {
        switch (opcode)
        {
        case IrOpcode::AddI32Checked:
            return AffineI32{runtime::wrappingAdd(left.coefficient, right.coefficient),
                             runtime::wrappingAdd(left.offset, right.offset)};
        case IrOpcode::SubtractI32Checked:
            return AffineI32{runtime::wrappingSubtract(left.coefficient, right.coefficient),
                             runtime::wrappingSubtract(left.offset, right.offset)};
        case IrOpcode::MultiplyI32Checked:
            if (left.coefficient == 0 || right.coefficient == 0)
            {
                return AffineI32{runtime::wrappingAdd(runtime::wrappingMultiply(left.coefficient, right.offset),
                                                      runtime::wrappingMultiply(right.coefficient, left.offset)),
                                 runtime::wrappingMultiply(left.offset, right.offset)};
            }
            break;
        case IrOpcode::LessI32:
        case IrOpcode::RemainderI32Checked:
            if (left.coefficient == 0 && right.coefficient == 0)
            {
                const auto a = static_cast<std::int32_t>(left.offset);
                const auto b = static_cast<std::int32_t>(right.offset);
                if (opcode == IrOpcode::LessI32)
                {
                    return AffineI32{0, static_cast<std::uint32_t>(a < b)};
                }
                if (b != 0)
                {
                    return AffineI32{0, static_cast<std::uint32_t>(static_cast<std::int64_t>(a) % b)};
                }
            }
            break;
        default:
            break;
        }
        return {};
    }
};
}
