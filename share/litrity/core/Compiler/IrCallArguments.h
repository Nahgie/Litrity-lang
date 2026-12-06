#pragma once

#include "Compiler/TypedIR.h"

namespace litrity
{
[[nodiscard]] constexpr bool hasCallArguments(IrOpcode opcode) noexcept
{
    switch (opcode)
    {
    case IrOpcode::Call:
    case IrOpcode::NativeCall:
    case IrOpcode::HostCall:
    case IrOpcode::MakeStruct:
    case IrOpcode::MakeArray:
    case IrOpcode::MakeMap:
    case IrOpcode::MakeContainer:
    case IrOpcode::ContainerCall:
    case IrOpcode::ConcatStrings:
    case IrOpcode::LibraryCall:
    case IrOpcode::FloatApproxEqual:
    case IrOpcode::CreateOperation:
    case IrOpcode::SpawnOperation:
    case IrOpcode::GeneratorCreate:
        return true;
    default:
        return false;
    }
}
}
