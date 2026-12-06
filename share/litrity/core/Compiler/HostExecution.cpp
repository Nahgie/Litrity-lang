#include "Compiler/HostExecution.h"
#include "Compiler/TypedIR.h"
#include "Bytecode/Bytecode.h"

namespace litrity
{
bool isBlockingHostFunction(const TypedProgram& program, std::uint32_t id) noexcept
{
    if (id >= program.functionCount())
    {
        return false;
    }
    const auto& function = program.function(id);
    if (function.kind != FunctionKind::Async || function.blockCount != 1 ||
        function.firstBlock >= program.blockCount() || function.entryBlock != function.firstBlock)
    {
        return false;
    }
    const auto& block = program.block(function.firstBlock);
    if (block.firstInstruction >= program.instructionCount())
    {
        return false;
    }
    const auto& call = program.instruction(block.firstInstruction);
    if (call.opcode != IrOpcode::HostCall || call.callee >= program.hostBindings().size() ||
        program.hostBindings()[call.callee].executor != interop::HostExecutor::Blocking ||
        call.next >= program.instructionCount() || block.lastInstruction != call.next)
    {
        return false;
    }
    const auto& result = program.instruction(call.next);
    return result.opcode == IrOpcode::Return && result.first == call.result && result.next == kInvalidIrInstructionId;
}

bool isBlockingHostFunction(const BytecodeProgram& program, std::uint32_t id) noexcept
{
    if (id >= program.functions.size())
    {
        return false;
    }
    const auto& function = program.functions[id];
    if (!function.concurrency || function.concurrency->kind != FunctionKind::Async ||
        function.instructions.size() != 2 || function.entryOffset != 0)
    {
        return false;
    }
    const auto& call = function.instructions[0];
    const auto& result = function.instructions[1];
    return call.opcode == BytecodeOpcode::HostCall && call.callee < program.hostBindings.size() &&
           program.hostBindings[call.callee].executor == interop::HostExecutor::Blocking &&
           result.opcode == BytecodeOpcode::Return && result.first == call.result;
}
}
