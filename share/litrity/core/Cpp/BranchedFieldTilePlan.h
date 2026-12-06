#pragma once

#include "Cpp/StaticReferencePlan.h"

#include <algorithm>
#include <bitset>
#include <span>

namespace litrity::cpp_detail
{

// Additional independence proof for an already validated branched element
// region. A lane reads only its own integer fields and block-local temporaries.
// No scalar write or reference lifetime in that region can be observed outside.
class BranchedFieldTilePlan
{
public:
    static constexpr std::size_t kFields = 8;
    static constexpr std::size_t kRegisters = 512;
    std::bitset<kFields> fields;
    std::bitset<kFields> dirty;
    std::bitset<kRegisters> temporaries;

    [[nodiscard]] static BranchedFieldTilePlan select(const TypedProgram& program,
                                                      IrFunctionId functionId,
                                                      std::span<const IrBlockId> blocks,
                                                      IrInstructionId start,
                                                      const StaticReferencePlan& references,
                                                      const std::stop_token& stop)
    {
        const auto& function = program.function(functionId);
        const auto local = [&](IrRegister reg)
        {
            return reg - function.firstRegister;
        };
        if (function.registerCount > kRegisters || function.blockCount > 256 ||
            references.uniqueDefinition(program.instruction(start).result) != start)
        {
            return {};
        }

        BranchedFieldTilePlan result;
        for (const auto block : blocks)
        {
            std::bitset<kRegisters> defined;
            std::uint32_t field = 0;
            for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                if (id == start)
                {
                    continue;
                }
                const auto& op = program.instruction(id);
                for (auto reg : {op.result, op.first, op.second, op.third})
                {
                    if (reg != kInvalidIrRegister && local(reg) >= function.registerCount)
                    {
                        return {};
                    }
                }
                if (op.opcode == IrOpcode::ReferenceStructField)
                {
                    if (references.uniqueDefinition(op.result) != id || op.fieldIndex >= kFields)
                    {
                        return {};
                    }
                    field = op.fieldIndex;
                    continue;
                }
                if (op.opcode == IrOpcode::EndValueLifetime || op.opcode == IrOpcode::Jump)
                {
                    continue;
                }
                if (op.opcode == IrOpcode::LoadReference || op.opcode == IrOpcode::LoadReferenceFieldPath ||
                    op.opcode == IrOpcode::StoreReference)
                {
                    const auto index = op.opcode == IrOpcode::LoadReferenceFieldPath
                                           ? program.fieldPathStep(op.argumentOffset).fieldIndex
                                           : field;
                    if (index >= kFields)
                    {
                        return {};
                    }
                    result.fields.set(index);
                    if (op.opcode == IrOpcode::StoreReference)
                    {
                        if (!defined[local(op.second)])
                        {
                            return {};
                        }
                        result.dirty.set(index);
                        continue;
                    }
                }
                else
                {
                    for (auto input : {op.first, op.second})
                    {
                        if (input != kInvalidIrRegister && !defined[local(input)])
                        {
                            return {};
                        }
                    }
                }
                if (op.result != kInvalidIrRegister)
                {
                    defined.set(local(op.result));
                    result.temporaries.set(local(op.result));
                }
            }
        }
        if (result.dirty.none())
        {
            return {};
        }

        const auto escapes = [&](IrRegister reg)
        {
            return local(reg) < function.registerCount && result.temporaries[local(reg)];
        };
        for (std::uint32_t i = 0; i < function.parameterCount; ++i)
        {
            if (escapes(program.parameterRegister(function.parameterOffset + i)))
            {
                return {};
            }
        }
        std::size_t budget = 4096;
        for (std::uint32_t i = 0; i < function.blockCount; ++i)
        {
            const auto block = function.firstBlock + i;
            if (!program.block(block).reachable || std::ranges::find(blocks, block) != blocks.end())
            {
                continue;
            }
            for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                const auto& op = program.instruction(id);
                if (budget == 0 || stop.stop_requested() || escapes(op.result) || escapes(op.first) ||
                    escapes(op.second) || escapes(op.third))
                {
                    return {};
                }
                --budget;
                if (op.argumentCount == 0 || op.opcode == IrOpcode::LoadReferenceFieldPath)
                {
                    continue;
                }
                // Constructors and ordinary calls carry a verified register list.
                // Unknown indirect operand tables retain the ordinary loop.
                if ((op.opcode != IrOpcode::MakeStruct && op.opcode != IrOpcode::MakeArray &&
                     op.opcode != IrOpcode::Call) ||
                    op.argumentCount > budget)
                {
                    return {};
                }
                budget -= op.argumentCount;
                for (std::uint32_t arg = 0; arg < op.argumentCount; ++arg)
                {
                    if (escapes(program.callArgument(op.argumentOffset + arg)))
                    {
                        return {};
                    }
                }
            }
        }
        return result;
    }
};

}
