#pragma once

#include "Cpp/BranchedFieldTilePlan.h"
#include "Cpp/ScalarAppendPlan.h"
#include "Cpp/ScalarReferenceLoopPlan.h"

namespace litrity::cpp_detail
{

// A private array is built, traversed by independent rows, then folded in row order.
// Match all three regions before dropping the owner and its reference lifetimes.
class FixedRowTraversalPlan
{
    using Op = IrOpcode;
    using Registers = std::bitset<BranchedFieldTilePlan::kRegisters>;
    const TypedProgram& program_;
    const IrFunction& function_;

public:
    FixedRowTraversalPlan(const TypedProgram& program, const IrFunction& function)
        : program_(program)
        , function_(function)
    {
    }

    std::uint32_t extent = 0;
    IrRegister index = kInvalidIrRegister;
    IrInstructionId mapBegin = kInvalidIrInstructionId;
    IrInstructionId make = kInvalidIrInstructionId;
    IrRegister accumulator = kInvalidIrRegister;
    IrInstructionId initial = kInvalidIrInstructionId;
    IrInstructionId foldBegin = kInvalidIrInstructionId;
    IrInstructionId foldEnd = kInvalidIrInstructionId;

    [[nodiscard]] bool select(const ScalarAppendPlan& appends,
                              const ScalarReferenceLoopPlan::Loop& rows,
                              const ScalarReferenceLoopPlan::Continuation& repeat,
                              const std::bitset<BranchedFieldTilePlan::kFields>& fields,
                              const std::stop_token& stop)
    {
        IrBlockId afterBuild = kInvalidIrBlockId;
        if (!selectBuild(appends, repeat.owner, fields, stop, afterBuild))
        {
            return false;
        }
        // The first pass enters the same condition and root setup that the
        // continuation proof checked for every subsequent pass.
        const auto start = match(afterBuild, std::array{Op::LoadI32, Op::Move, Op::Jump});
        const auto counter = program_.instruction(repeat.instructions[0]).first;
        if (!start[0] || start[0]->immediate != 0 || start[1]->first != start[0]->result ||
            start[1]->result != counter || program_.block(start[2]->target).firstInstruction != repeat.instructions[4])
        {
            return false;
        }
        IrRegister foldIndex = kInvalidIrRegister;
        return selectFold(repeat, fields, foldIndex) &&
               independentRegisters({index, counter, rows.index, foldIndex, accumulator}, stop);
    }

private:
    [[nodiscard]] bool selectBuild(const ScalarAppendPlan& appends,
                                   IrRegister owner,
                                   const std::bitset<BranchedFieldTilePlan::kFields>& fields,
                                   const std::stop_token& stop,
                                   IrBlockId& exit)
    {
        const auto entry = match(function_.entryBlock,
                                 std::array{Op::MakeArray,
                                            Op::Move,
                                            Op::EndValueLifetime,
                                            Op::LoadI32,
                                            Op::ArrayReserve,
                                            Op::LoadI32,
                                            Op::Move,
                                            Op::Jump});
        if (!entry[0] || entry[0]->argumentCount != 0 || entry[1]->first != entry[0]->result ||
            entry[2]->first != entry[0]->result || entry[1]->result != owner || entry[4]->first != owner ||
            entry[4]->second != entry[3]->result || !i32(entry[3]->result) || entry[3]->immediate <= 0 ||
            entry[3]->immediate > std::numeric_limits<std::int32_t>::max() || !i32(entry[5]->result) ||
            entry[5]->immediate != 0 || entry[6]->first != entry[5]->result)
        {
            return false;
        }
        extent = static_cast<std::uint32_t>(entry[3]->immediate);
        index = entry[6]->result;
        const auto head = match(entry[7]->target, std::array{Op::LoadI32, Op::LessI32, Op::JumpIfFalse, Op::Jump});
        if (!head[0] || head[0]->immediate != extent || head[1]->first != index || head[1]->second != head[0]->result ||
            head[2]->first != head[1]->result)
        {
            return false;
        }

        Registers defined;
        for (std::uint32_t p = 0; p < function_.parameterCount; ++p)
        {
            const auto reg = program_.parameterRegister(function_.parameterOffset + p);
            if (!i32(reg))
            {
                return false;
            }
            defined.set(local(reg));
        }
        defined.set(local(index));
        Registers positiveLiterals;
        mapBegin = program_.block(head[3]->target).firstInstruction;
        auto id = mapBegin;
        for (; id != kInvalidIrInstructionId && !appends.region(id); id = program_.instruction(id).next)
        {
            const auto& op = program_.instruction(id);
            const bool remainder =
                op.opcode == Op::RemainderI32Checked && i32(op.second) && positiveLiterals[local(op.second)];
            if (stop.stop_requested() || (!remainder && !ReadOnlyAggregateLoopPlan::pureInteger(program_, op)) ||
                !i32(op.result) || !inputsDefined(op, defined))
            {
                return false;
            }
            positiveLiterals.set(local(op.result),
                                 op.opcode == Op::LoadI32 && op.immediate > 0 &&
                                     op.immediate <= std::numeric_limits<std::int32_t>::max());
            defined.set(local(op.result));
        }
        if (id == kInvalidIrInstructionId)
        {
            return false;
        }
        make = id;
        const auto& construction = *appends.region(make);
        const auto& structure = program_.instruction(make);
        if (construction.array != owner || structure.argumentCount != fields.count())
        {
            return false;
        }
        for (std::uint32_t f = 0; f < structure.argumentCount; ++f)
        {
            const auto argument = program_.callArgument(structure.argumentOffset + f);
            if (!fields[f] || !i32(argument) || !defined[local(argument)])
            {
                return false;
            }
        }
        const auto jump = program_.instruction(construction.instructions.back()).next;
        if (jump == kInvalidIrInstructionId || jump != program_.block(head[3]->target).lastInstruction ||
            program_.instruction(jump).opcode != Op::Jump)
        {
            return false;
        }
        const auto latch = match(program_.instruction(jump).target,
                                 std::array{Op::Move, Op::LoadI32, Op::AddI32Checked, Op::Move, Op::Jump});
        if (!latch[0] || latch[0]->first != index || latch[1]->immediate != 1 || latch[2]->first != index ||
            latch[2]->second != latch[1]->result || latch[3]->first != latch[2]->result || latch[3]->result != index ||
            latch[4]->target != entry[7]->target)
        {
            return false;
        }

        exit = head[2]->target;
        return true;
    }

    [[nodiscard]] bool selectFold(const ScalarReferenceLoopPlan::Continuation& repeat,
                                  const std::bitset<BranchedFieldTilePlan::kFields>& fields,
                                  IrRegister& foldIndex)
    {
        const auto setup = match(
            repeat.exit,
            std::array{Op::LoadI32, Op::Move, Op::Move, Op::LoadI32, Op::LoadI32, Op::Move, Op::ArrayLength, Op::Jump});
        if (!setup[0] || !i32(setup[0]->result) || setup[1]->first != setup[0]->result ||
            setup[2]->first != repeat.owner || setup[3]->unsignedImmediate != 0 || setup[4]->unsignedImmediate != 1 ||
            setup[5]->first != setup[3]->result || setup[6]->first != setup[2]->result)
        {
            return false;
        }
        accumulator = setup[1]->result;
        initial = program_.block(repeat.exit).firstInstruction;
        auto fold = ScalarReferenceLoopPlan::inductionHeader(program_, setup[7]->target);
        if (fold.body == kInvalidIrBlockId || fold.index != setup[5]->result || fold.limit != setup[6]->result)
        {
            return false;
        }
        const auto& foldBody = program_.block(fold.body);
        if (foldBody.firstInstruction == kInvalidIrInstructionId)
        {
            return false;
        }
        const auto& load = program_.instruction(foldBody.firstInstruction);
        const auto& back = program_.instruction(foldBody.lastInstruction);
        if (load.opcode != Op::LoadArrayElement || load.first != setup[2]->result || load.second != fold.index ||
            back.opcode != Op::Jump ||
            !ScalarReferenceLoopPlan::inductionLatch(program_, setup[7]->target, back.target, fold) ||
            fold.step != setup[4]->result)
        {
            return false;
        }
        const auto end = match(fold.exit, std::array{Op::EndValueLifetime, Op::EndValueLifetime, Op::Return});
        if (!end[0] || end[0]->first != setup[2]->result || end[1]->first != repeat.owner ||
            end[2]->first != accumulator)
        {
            return false;
        }
        Registers defined;
        defined.set(local(accumulator));
        bool updatesAccumulator = false;
        foldBegin = load.next;
        for (auto id = foldBegin; id != kInvalidIrInstructionId; id = program_.instruction(id).next)
        {
            const auto& op = program_.instruction(id);
            if (op.opcode == Op::EndValueLifetime && op.first == load.result && op.next == foldBody.lastInstruction)
            {
                foldEnd = id;
                break;
            }
            if (!i32(op.result) ||
                (op.opcode == Op::LoadStructField
                     ? op.first != load.result || op.fieldIndex >= fields.size() || !fields[op.fieldIndex]
                     : !ReadOnlyAggregateLoopPlan::pureInteger(program_, op) || !inputsDefined(op, defined)))
            {
                return false;
            }
            defined.set(local(op.result));
            updatesAccumulator |= op.result == accumulator;
        }
        foldIndex = fold.index;
        return foldEnd != kInvalidIrInstructionId && updatesAccumulator;
    }

    [[nodiscard]] bool independentRegisters(std::array<IrRegister, 5> carried, const std::stop_token& stop) const
    {
        // Verified IR registers need not be SSA. Require unique definitions except for
        // the four induction variables and the reduction. Each of these has exactly
        // one initial definition and one update, and parameters cannot be overwritten.
        std::ranges::sort(carried);
        if (std::ranges::adjacent_find(carried) != carried.end())
        {
            return false;
        }
        Registers seen, twice;
        for (std::uint32_t p = 0; p < function_.parameterCount; ++p)
        {
            const auto reg = program_.parameterRegister(function_.parameterOffset + p);
            if (std::ranges::binary_search(carried, reg))
            {
                return false;
            }
            seen.set(local(reg));
        }
        for (std::uint32_t b = 0; b < function_.blockCount; ++b)
        {
            for (auto id = program_.block(function_.firstBlock + b).firstInstruction; id != kInvalidIrInstructionId;
                 id = program_.instruction(id).next)
            {
                const auto reg = program_.instruction(id).result;
                if (stop.stop_requested())
                {
                    return false;
                }
                if (reg == kInvalidIrRegister)
                {
                    continue;
                }
                const auto slot = local(reg);
                if (seen[slot])
                {
                    if (twice[slot] || !std::ranges::binary_search(carried, reg))
                    {
                        return false;
                    }
                    twice.set(slot);
                }
                seen.set(slot);
            }
        }
        return twice.count() == carried.size();
    }

    [[nodiscard]] std::size_t local(IrRegister reg) const
    {
        return reg - function_.firstRegister;
    }

    [[nodiscard]] bool i32(IrRegister reg) const
    {
        return reg != kInvalidIrRegister && program_.registerType(reg) == ValueType::I32 &&
               program_.registerEnumType(reg) == kInvalidIrEnumId;
    }

    [[nodiscard]] bool inputsDefined(const IrInstruction& op, const Registers& defined) const
    {
        for (auto reg : {op.first, op.second})
        {
            if (reg != kInvalidIrRegister && (!i32(reg) || !defined[local(reg)]))
            {
                return false;
            }
        }
        return true;
    }

    template <std::size_t N>
    [[nodiscard]] std::array<const IrInstruction*, N> match(IrBlockId block, const std::array<Op, N>& codes) const
    {
        std::array<const IrInstruction*, N> result{};
        auto id = program_.block(block).firstInstruction;
        for (std::size_t i = 0; i < N; ++i)
        {
            if (id == kInvalidIrInstructionId || program_.instruction(id).opcode != codes[i])
            {
                return {};
            }
            result[i] = &program_.instruction(id);
            id = result[i]->next;
        }
        return id == kInvalidIrInstructionId ? result : std::array<const IrInstruction*, N>{};
    }
};

}
