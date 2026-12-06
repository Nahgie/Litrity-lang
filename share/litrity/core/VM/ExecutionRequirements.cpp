#include "VM/ExecutionRequirements.h"

#include <algorithm>

namespace litrity::detail
{
namespace
{
bool schedules(BytecodeOpcode opcode) noexcept
{
    switch (opcode)
    {
    case BytecodeOpcode::CreateOperation:
    case BytecodeOpcode::SpawnOperation:
    case BytecodeOpcode::AwaitOperation:
    case BytecodeOpcode::AwaitAll:
    case BytecodeOpcode::YieldTask:
    case BytecodeOpcode::OperationScopeEnd:
        return true;
    default:
        return false;
    }
}

bool calls(BytecodeOpcode opcode) noexcept
{
    return opcode == BytecodeOpcode::Call || opcode == BytecodeOpcode::GeneratorCreate;
}

bool schedulesDirectly(const BytecodeFunction& function) noexcept
{
    return function.concurrency && std::ranges::any_of(function.instructions,
                                                       [](const BytecodeInstruction& instruction)
                                                       {
                                                           return schedules(instruction.opcode);
                                                       });
}
}

runtime::ResourceVector<std::uint8_t> schedulingRequirements(const BytecodeProgram& program,
                                                             std::pmr::memory_resource* resource)
{
    runtime::ResourceVector<std::uint8_t> result{runtime::ResourceAllocator<std::uint8_t>(resource)};
    const auto firstScheduling = std::ranges::find_if(program.functions, schedulesDirectly);
    if (firstScheduling == program.functions.end())
    {
        return result;
    }

    const auto firstSchedulingIndex = static_cast<std::size_t>(firstScheduling - program.functions.begin());
    const auto functionCount = program.functions.size();
    result.resize(functionCount);
    runtime::ResourceVector<IrFunctionId> pending{runtime::ResourceAllocator<IrFunctionId>(resource)};
    runtime::ResourceVector<std::size_t> ends{runtime::ResourceAllocator<std::size_t>(resource)};
    ends.resize(functionCount + 1);

    // Seed the worklist and count incoming calls. The initial search already
    // classified functions through the first scheduling function.
    for (std::size_t index = 0; index < functionCount; ++index)
    {
        const auto& function = program.functions[index];
        if (index == firstSchedulingIndex || (index > firstSchedulingIndex && schedulesDirectly(function)))
        {
            result[index] = 1;
            pending.push_back(static_cast<IrFunctionId>(index));
        }

        for (const auto& instruction : function.instructions)
        {
            if (calls(instruction.opcode))
            {
                ++ends[instruction.callee + 1];
            }
        }
    }

    // Turn incoming counts into offsets and pack the reverse edges by callee.
    for (std::size_t index = 1; index < ends.size(); ++index)
    {
        ends[index] += ends[index - 1];
    }

    runtime::ResourceVector<IrFunctionId> callers{runtime::ResourceAllocator<IrFunctionId>(resource)};
    callers.resize(ends.back());
    for (std::size_t index = 0; index < functionCount; ++index)
    {
        for (const auto& instruction : program.functions[index].instructions)
        {
            if (calls(instruction.opcode))
            {
                callers[ends[instruction.callee]++] = static_cast<IrFunctionId>(index);
            }
        }
    }

    // After filling, each cursor is the end of its callee's slice.
    while (!pending.empty())
    {
        const auto callee = pending.back();
        pending.pop_back();

        for (std::size_t index = callee == 0 ? 0 : ends[callee - 1]; index < ends[callee]; ++index)
        {
            const auto caller = callers[index];
            if (result[caller])
            {
                continue;
            }

            result[caller] = 1;
            pending.push_back(caller);
        }
    }

    return result;
}
}
