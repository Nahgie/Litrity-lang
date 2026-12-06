#pragma once

#include "Compiler/TypedIR.h"
#include "Cpp/AffineI32.h"
#include "Cpp/IntegerStringAppendPlan.h"
#include "Cpp/LocalScalarMapPlan.h"

#include <algorithm>
#include <cstdint>
#include <array>
#include <optional>
#include <span>
#include <stop_token>

namespace litrity::cpp_detail
{

// One scalar append or local map write per closed, strict-less, unit-step loop.
// Admission proves the remaining extent. The original checked CFG remains.
class ScalarAppendLoopPlan
{
public:
    static constexpr std::size_t kMaximumBlocks = 128;
    static constexpr std::size_t kMaximumInstructions = 1024;
    static constexpr std::size_t kMaximumBody = 64;

    struct Loop
    {
        IrBlockId header = kInvalidIrBlockId;
        IrBlockId body = kInvalidIrBlockId;
        IrBlockId latch = kInvalidIrBlockId;
        IrBlockId exit = kInvalidIrBlockId;
        IrRegister counter = kInvalidIrRegister;
        IrRegister bound = kInvalidIrRegister;
        IrRegister condition = kInvalidIrRegister;
        IrInstructionId push = kInvalidIrInstructionId;
        IrInstructionId integerString = kInvalidIrInstructionId;
        IrInstructionId mapWrite = kInvalidIrInstructionId;
        IrRegister mapOwner = kInvalidIrRegister;
        IrRegister terminalSum = kInvalidIrRegister;
        std::uint32_t localMapCapacity = 0;
        bool independentValues = false;
    };

    [[nodiscard]] bool prepare(const TypedProgram& program,
                               IrFunctionId functionId,
                               const std::stop_token& stop,
                               bool enabled,
                               const LocalScalarMapPlan* maps = nullptr,
                               const IntegerStringAppendPlan* strings = nullptr) noexcept
    {
        count_ = 0;
        stringCount_ = 0;
        const auto& function = program.function(functionId);
        if (!enabled || program.integerOverflowMode() != IntegerOverflowMode::Wrapping ||
            function.blockCount > kMaximumBlocks || function.registerCount > kMaximumInstructions)
        {
            return !stop.stop_requested();
        }
        bool hasArray = false;
        bool hasReferences = false;
        bool hasMap = false;
        for (std::uint32_t offset = 0; offset < function.registerCount; ++offset)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            const auto reg = function.firstRegister + offset;
            const auto type = program.registerType(reg);
            hasReferences |= type == ValueType::Reference;
            hasMap |= maps != nullptr && maps->owns(reg);
            hasArray |= type == ValueType::DynamicArray;
        }
        if (!hasMap && (!hasArray || hasReferences))
        {
            return true;
        }
        std::size_t visited = 0;
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            for (auto id = program.block(function.firstBlock + offset).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& value = program.instruction(id);
                if (++visited > kMaximumInstructions || value.argumentCount > kMaximumInstructions - visited)
                {
                    return true;
                }
                visited += value.argumentCount;
            }
        }
        for (std::uint32_t offset = 0; offset < function.blockCount && count_ < loops_.size(); ++offset)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            const auto* eligibleStrings = !hasReferences && stringCount_ < stringLoops_.size() ? strings : nullptr;
            const auto selected =
                select(program, function, function.firstBlock + offset, hasMap ? maps : nullptr, eligibleStrings);
            if (selected.integerString != kInvalidIrInstructionId)
            {
                // A decimal loop never displaces an existing scalar or map loop.
                stringLoops_[stringCount_++] = selected;
                continue;
            }
            if ((selected.push != kInvalidIrInstructionId && !hasReferences) ||
                selected.mapWrite != kInvalidIrInstructionId || selected.terminalSum != kInvalidIrRegister)
            {
                loops_[count_++] = selected;
            }
        }
        return !stop.stop_requested();
    }

    [[nodiscard]] const Loop* body(IrBlockId block) const noexcept
    {
        for (std::size_t index = 0; index < count_; ++index)
        {
            if (loops_[index].body == block && loops_[index].push != kInvalidIrInstructionId)
            {
                return &loops_[index];
            }
        }
        return nullptr;
    }

    [[nodiscard]] const Loop* integerStringBody(IrBlockId block) const noexcept
    {
        for (const auto& loop : std::span(stringLoops_.data(), stringCount_))
        {
            if (loop.body == block)
            {
                return &loop;
            }
        }
        return nullptr;
    }

    [[nodiscard]] const Loop* mapBody(IrBlockId block) const noexcept
    {
        for (std::size_t index = 0; index < count_; ++index)
        {
            if (loops_[index].body == block && loops_[index].mapOwner != kInvalidIrRegister)
            {
                return &loops_[index];
            }
        }
        return nullptr;
    }

    [[nodiscard]] bool batchesMapWrite(IrInstructionId instruction) const noexcept
    {
        for (std::size_t index = 0; index < count_; ++index)
        {
            if (loops_[index].mapWrite == instruction)
            {
                return true;
            }
        }
        return false;
    }

    // A completed build can feed the immediately following terminal sum
    // directly when its entire setup consists of literal scalar assignments.
    [[nodiscard]] const Loop* followingMapSum(const TypedProgram& program, const Loop& build) const noexcept
    {
        if (build.localMapCapacity == 0 || localMapCapacity(build.mapOwner) == 0)
        {
            return nullptr;
        }
        std::array<IrInstructionId, 5> setup{};
        if (instructions(program, build.exit, setup) != setup.size())
        {
            return nullptr;
        }
        const auto& initial = program.instruction(setup[0]);
        const auto& sum = program.instruction(setup[1]);
        const auto& zero = program.instruction(setup[2]);
        const auto& index = program.instruction(setup[3]);
        const auto& jump = program.instruction(setup[4]);
        if (initial.opcode != IrOpcode::LoadI32 || sum.opcode != IrOpcode::Move || sum.first != initial.result ||
            zero.opcode != IrOpcode::LoadI32 || index.opcode != IrOpcode::Move || index.first != zero.result ||
            (isSignedIntegerType(program.registerType(zero.result)) ? zero.immediate != 0
                                                                    : zero.unsignedImmediate != 0) ||
            zero.result == sum.result || jump.opcode != IrOpcode::Jump)
        {
            return nullptr;
        }
        for (const auto& read : std::span(loops_.data(), count_))
        {
            if (read.terminalSum != sum.result || read.counter != index.result || read.header != jump.target ||
                read.mapOwner != build.mapOwner)
            {
                continue;
            }
            const auto& limit = program.instruction(program.block(read.header).firstInstruction);
            if (limit.opcode == IrOpcode::LoadI32 &&
                (isSignedIntegerType(program.registerType(limit.result))
                     ? limit.immediate == static_cast<std::int64_t>(build.localMapCapacity)
                     : limit.unsignedImmediate == build.localMapCapacity))
            {
                return &read;
            }
        }
        return nullptr;
    }

    [[nodiscard]] std::uint32_t localMapCapacity(IrRegister owner) const noexcept
    {
        // Bound the additional frame storage to one selected owner per function.
        for (std::size_t index = 0; index < count_; ++index)
        {
            if (loops_[index].localMapCapacity != 0)
            {
                return loops_[index].mapOwner == owner ? loops_[index].localMapCapacity : 0;
            }
        }
        return 0;
    }

    // Sum a complete private map with values formed from its i32 key and the
    // input. The existing loop proofs cover ownership, both induction steps,
    // all successful reads and the final return. Also prove the entire entry
    // and the sole value expression before certifying a total invocation.
    [[nodiscard]] std::optional<AffineI32> affineMapSum(const TypedProgram& program, const IrFunction& function) const
    {
        const auto builds = std::span(loops_.data(), count_);
        const auto build = std::ranges::find_if(builds, [](const Loop& loop) { return loop.localMapCapacity != 0; });
        if (build == builds.end() || function.parameterCount != 1 || function.returnType != ValueType::I32 ||
            function.returnEnumType != kInvalidIrEnumId || followingMapSum(program, *build) == nullptr)
        {
            return {};
        }
        const auto input = program.parameterRegister(function.parameterOffset);
        if (program.registerType(input) != ValueType::I32 || program.registerEnumType(input) != kInvalidIrEnumId ||
            program.registerType(build->counter) != ValueType::I32)
        {
            return {};
        }
        std::array<IrInstructionId, 6> entry{};
        std::array<IrInstructionId, 5> body{};
        if (instructions(program, function.entryBlock, entry) != entry.size() ||
            instructions(program, build->body, body) != body.size())
        {
            return {};
        }
        const auto& zero = program.instruction(entry[3]);
        const auto& counter = program.instruction(entry[4]);
        const auto& jump = program.instruction(entry[5]);
        // The owner plan proves its sole definition is the middle instruction
        // of an empty construction, move and temporary lifetime end.
        if (program.instruction(entry[1]).result != build->mapOwner || zero.opcode != IrOpcode::LoadI32 ||
            zero.immediate != 0 || counter.opcode != IrOpcode::Move ||
            counter.first != zero.result || counter.result != build->counter || jump.opcode != IrOpcode::Jump ||
            jump.target != build->header || body[2] != build->mapWrite)
        {
            return {};
        }
        const auto& value = program.instruction(body[0]);
        const auto& write = program.instruction(build->mapWrite);
        if ((value.opcode != IrOpcode::AddI32Checked && value.opcode != IrOpcode::SubtractI32Checked) ||
            (value.first != input && value.first != build->counter) ||
            (value.second != input && value.second != build->counter) ||
            program.callArgument(write.argumentOffset + 1) != value.result)
        {
            return {};
        }
        // Parameters can be reassigned. In particular, the latch may save the
        // old counter in a register that would otherwise look invariant.
        for (const auto block : {function.entryBlock, build->header, build->body, build->latch})
        {
            for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                if (program.instruction(id).result == input)
                {
                    return {};
                }
            }
        }
        const auto n = build->localMapCapacity;
        const auto total = [&](IrRegister reg)
        {
            return reg == input ? AffineI32{n, 0} : AffineI32{0, n * (n - 1) / 2};
        };
        const auto terms = AffineI32::binary(value.opcode, total(value.first), total(value.second));
        const auto& initial = program.instruction(program.block(build->exit).firstInstruction);
        return AffineI32::binary(IrOpcode::AddI32Checked, *terms, {0, static_cast<std::uint32_t>(initial.immediate)});
    }

private:
    [[nodiscard]] static bool integer(const TypedProgram& program, IrRegister reg) noexcept
    {
        return reg != kInvalidIrRegister && isIntegerType(program.registerType(reg)) &&
               program.registerEnumType(reg) == kInvalidIrEnumId;
    }

    [[nodiscard]] static bool pure(const TypedProgram& program, const IrInstruction& value) noexcept
    {
        std::uint32_t operands = 0;
        switch (value.opcode)
        {
        case IrOpcode::LoadI32:
            break;
        case IrOpcode::Move:
        case IrOpcode::NegateI32Checked:
        case IrOpcode::BitwiseNotI32:
            operands = 1;
            break;
        case IrOpcode::AddI32Checked:
        case IrOpcode::SubtractI32Checked:
        case IrOpcode::MultiplyI32Checked:
        case IrOpcode::BitwiseAndI32:
        case IrOpcode::BitwiseOrI32:
        case IrOpcode::BitwiseXorI32:
            operands = 2;
            break;
        default:
            return false;
        }
        return integer(program, value.result) && (operands < 1 || integer(program, value.first)) &&
               (operands < 2 || integer(program, value.second));
    }

    template <std::size_t Size>
    [[nodiscard]] static std::size_t
    instructions(const TypedProgram& program, IrBlockId block, std::array<IrInstructionId, Size>& values) noexcept
    {
        std::size_t count = 0;
        for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
             id = program.instruction(id).next)
        {
            if (count == values.size())
            {
                return 0;
            }
            values[count++] = id;
        }
        return count;
    }

    [[nodiscard]] static Loop select(const TypedProgram& program,
                                     const IrFunction& function,
                                     IrBlockId header,
                                     const LocalScalarMapPlan* maps,
                                     const IntegerStringAppendPlan* strings) noexcept
    {
        const auto inFunction = [&](IrBlockId block)
        {
            return block >= function.firstBlock && block - function.firstBlock < function.blockCount &&
                   program.block(block).reachable;
        };
        std::array<IrInstructionId, 4> head{};
        if (!inFunction(header))
        {
            return {};
        }
        const auto headCount = instructions(program, header, head);
        if (headCount != 3 && headCount != 4)
        {
            return {};
        }
        const auto& compare = program.instruction(head[headCount - 3]);
        const auto& branch = program.instruction(head[headCount - 2]);
        const auto& jump = program.instruction(head[headCount - 1]);
        if (compare.opcode != IrOpcode::LessI32 || !integer(program, compare.first) ||
            !integer(program, compare.second) || compare.first == compare.second ||
            program.registerType(compare.first) != program.registerType(compare.second) ||
            branch.opcode != IrOpcode::JumpIfFalse || branch.first != compare.result || jump.opcode != IrOpcode::Jump ||
            !inFunction(branch.target) || !inFunction(jump.target) || branch.target == header ||
            jump.target == header || branch.target == jump.target)
        {
            return {};
        }
        if (headCount == 4 && (program.instruction(head[0]).opcode != IrOpcode::LoadI32 ||
                               program.instruction(head[0]).result != compare.second))
        {
            return {};
        }
        Loop result{.header = header,
                    .body = jump.target,
                    .exit = branch.target,
                    .counter = compare.first,
                    .bound = compare.second,
                    .condition = compare.result};
        std::array<IrInstructionId, kMaximumBody> body{};
        const auto bodyCount = instructions(program, result.body, body);
        if (bodyCount < 2 || program.instruction(body[bodyCount - 1]).opcode != IrOpcode::Jump)
        {
            return {};
        }
        result.latch = program.instruction(body[bodyCount - 1]).target;
        if (!inFunction(result.latch) || result.latch == header || result.latch == result.body ||
            result.latch == result.exit)
        {
            return {};
        }
        std::array<IrInstructionId, 5> latch{};
        const auto latchCount = instructions(program, result.latch, latch);
        if (latchCount != 4 && latchCount != 5)
        {
            return {};
        }
        const auto& step = program.instruction(latch[latchCount - 4]);
        const auto& add = program.instruction(latch[latchCount - 3]);
        const auto& move = program.instruction(latch[latchCount - 2]);
        const auto& back = program.instruction(latch[latchCount - 1]);
        const auto type = program.registerType(result.counter);
        const auto one = isSignedIntegerType(type) ? step.immediate == 1 : step.unsignedImmediate == 1;
        if (step.opcode != IrOpcode::LoadI32 || !one || !integer(program, step.result) ||
            program.registerType(step.result) != type || add.opcode != IrOpcode::AddI32Checked ||
            add.first != result.counter || add.second != step.result || !integer(program, add.result) ||
            program.registerType(add.result) != type || move.opcode != IrOpcode::Move || move.first != add.result ||
            move.result != result.counter || back.opcode != IrOpcode::Jump || back.target != header)
        {
            return {};
        }
        const std::array controls{result.counter, result.bound, result.condition, step.result, add.result};
        for (std::size_t left = 0; left < controls.size(); ++left)
        {
            for (std::size_t right = left + 1; right < controls.size(); ++right)
            {
                if (controls[left] == controls[right])
                {
                    return {};
                }
            }
        }
        if (latchCount == 5)
        {
            const auto& old = program.instruction(latch[0]);
            if (old.opcode != IrOpcode::Move || old.first != result.counter || !integer(program, old.result))
            {
                return {};
            }
            for (const auto control : controls)
            {
                if (old.result == control)
                {
                    return {};
                }
            }
        }
        if (maps != nullptr && bodyCount == 4 && function.entryBlock != result.body)
        {
            const auto& read = program.instruction(body[0]);
            const auto& sum = program.instruction(body[1]);
            const auto& store = program.instruction(body[2]);
            std::array<IrInstructionId, 2> exit{};
            if (read.opcode == IrOpcode::ContainerCall && maps->owns(read.first) &&
                read.unsignedImmediate == static_cast<std::uint64_t>(ContainerOperation::Read) &&
                read.argumentCount == 1 && program.callArgument(read.argumentOffset) == result.counter &&
                sum.opcode == IrOpcode::AddI32Checked && sum.second == read.result && integer(program, sum.first) &&
                program.registerType(read.result) == program.registerType(sum.first) &&
                store.opcode == IrOpcode::Move && store.first == sum.result && store.result == sum.first &&
                instructions(program, result.exit, exit) == 2 &&
                program.instruction(exit[0]).opcode == IrOpcode::EndValueLifetime &&
                program.instruction(exit[0]).first == read.first &&
                program.instruction(exit[1]).opcode == IrOpcode::Return &&
                program.instruction(exit[1]).first == sum.first)
            {
                // Only the accumulator survives this terminal loop. Its input, read
                // result and temporary must be independent of the induction registers.
                const std::array data{read.result, sum.result, sum.first};
                if (read.result == sum.first ||
                    std::ranges::any_of(data,
                                        [&](IrRegister reg)
                                        {
                                            return std::ranges::find(controls, reg) != controls.end() ||
                                                   (latchCount == 5 && program.instruction(latch[0]).result == reg);
                                        }))
                {
                    return {};
                }
                // A transfer directly into the body can bypass the header's bound.
                for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
                {
                    const auto block = function.firstBlock + offset;
                    for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
                         id = program.instruction(id).next)
                    {
                        const auto& op = program.instruction(id);
                        if (block != header && (op.opcode == IrOpcode::Jump || op.opcode == IrOpcode::JumpIfFalse) &&
                            op.target == result.body)
                        {
                            return {};
                        }
                    }
                }
                result.mapOwner = read.first;
                result.terminalSum = sum.first;
                return result;
            }
        }
        for (std::size_t index = 0; index + 1 < bodyCount; ++index)
        {
            const auto& value = program.instruction(body[index]);
            if (value.opcode == IrOpcode::ArrayPush)
            {
                if (result.push != kInvalidIrInstructionId || result.mapWrite != kInvalidIrInstructionId ||
                    program.registerType(value.first) != ValueType::DynamicArray || !integer(program, value.second))
                {
                    return {};
                }
                const auto& array = program.arrayType(program.registerArrayType(value.first));
                if (!array.dynamic || array.element.type != program.registerType(value.second) ||
                    array.element.enumType != kInvalidIrEnumId)
                {
                    return {};
                }
                result.push = body[index];
            }
            else if (strings != nullptr && value.opcode == IrOpcode::ScalarToString)
            {
                const auto* region = strings->region(body[index]);
                if (region == nullptr || region->literal != kInvalidIrRegister || index + 3 >= bodyCount ||
                    region->instructions[1] != body[index + 1] || region->instructions[2] != body[index + 2] ||
                    result.push != kInvalidIrInstructionId || result.mapWrite != kInvalidIrInstructionId)
                {
                    return {};
                }
                result.integerString = body[index];
                result.push = body[index + 1];
                index += 2;
            }
            else if (maps != nullptr && value.opcode == IrOpcode::MakeReference)
            {
                // The owner proof admits exactly this locator, its sole write
                // and its lifetime end. The induction register must be the key.
                const auto owner = maps->writeOwner(value.result);
                if (owner == kInvalidIrRegister || index + 3 >= bodyCount || result.push != kInvalidIrInstructionId ||
                    result.mapWrite != kInvalidIrInstructionId)
                {
                    return {};
                }
                const auto& write = program.instruction(body[index + 1]);
                const auto& end = program.instruction(body[index + 2]);
                if (write.opcode != IrOpcode::ContainerCall || write.first != value.result ||
                    write.argumentCount != 2 || program.callArgument(write.argumentOffset) != result.counter ||
                    end.opcode != IrOpcode::EndValueLifetime || end.first != value.result)
                {
                    return {};
                }
                result.mapWrite = body[index + 1];
                result.mapOwner = owner;
                index += 2;
            }
            else if (!pure(program, value))
            {
                return {};
            }
            for (const auto control : controls)
            {
                if (value.result == control)
                {
                    return {};
                }
            }
        }
        if ((result.push == kInvalidIrInstructionId && result.mapWrite == kInvalidIrInstructionId) ||
            function.entryBlock == result.body || function.entryBlock == result.latch)
        {
            return {};
        }
        // A dense frame owner is written by this loop alone. Only the entry and
        // the unit-step latch may enter its header, so a completed build cannot recur.
        bool singleBuild =
            result.mapWrite != kInvalidIrInstructionId && headCount == 4 && header != function.entryBlock;
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            const std::uint32_t block = function.firstBlock + offset;
            for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                const auto& value = program.instruction(id);
                const auto jump = value.opcode == IrOpcode::Jump || value.opcode == IrOpcode::JumpIfFalse;
                if (singleBuild &&
                    ((jump && (value.target == function.entryBlock ||
                               (value.target == header && block != function.entryBlock && block != result.latch))) ||
                     (value.opcode == IrOpcode::ContainerCall && id != result.mapWrite &&
                      maps->writeOwner(value.first) == result.mapOwner)))
                {
                    singleBuild = false;
                }
                if (jump && ((value.target == result.body && block != result.header) ||
                             (value.target == result.latch && block != result.body)))
                {
                    return {};
                }
            }
        }
        if (singleBuild)
        {
            const auto& limit = program.instruction(head[0]);
            const auto capacity =
                isSignedIntegerType(type) ? static_cast<std::uint64_t>(limit.immediate) : limit.unsignedImmediate;
            if (capacity > 0 && capacity <= 64)
            {
                result.localMapCapacity = static_cast<std::uint32_t>(capacity);
            }
        }
        result.independentValues = result.push != kInvalidIrInstructionId &&
                                   result.integerString == kInvalidIrInstructionId && independent(program, result);
        return result;
    }

    // A forward mapping range may evaluate a value more than once. Its scalar
    // body therefore uses only this iteration's definitions and invariants;
    // no previous body/latch value may enter the mapping.
    [[nodiscard]] static bool independent(const TypedProgram& program, const Loop& loop) noexcept
    {
        std::array<IrRegister, kMaximumBody> written{};
        std::size_t count = 0;
        for (auto id = program.block(loop.body).firstInstruction; id != program.block(loop.body).lastInstruction;
             id = program.instruction(id).next)
        {
            if (id != loop.push)
            {
                written[count++] = program.instruction(id).result;
            }
        }
        std::array<IrRegister, kMaximumBody> defined{};
        std::size_t definitions = 0;
        const auto available = [&](IrRegister value)
        {
            if (value == kInvalidIrRegister || value == loop.counter || value == loop.bound)
            {
                return true;
            }
            for (auto id = program.block(loop.latch).firstInstruction; id != program.block(loop.latch).lastInstruction;
                 id = program.instruction(id).next)
            {
                if (program.instruction(id).result == value)
                {
                    return false;
                }
            }
            for (std::size_t index = 0; index < definitions; ++index)
            {
                if (defined[index] == value)
                {
                    return true;
                }
            }
            for (std::size_t index = 0; index < count; ++index)
            {
                if (written[index] == value)
                {
                    return false;
                }
            }
            return true;
        };
        for (auto id = program.block(loop.body).firstInstruction; id != program.block(loop.body).lastInstruction;
             id = program.instruction(id).next)
        {
            const auto& value = program.instruction(id);
            if (id == loop.push)
            {
                if (!available(value.second))
                {
                    return false;
                }
            }
            else
            {
                if (!available(value.first) || !available(value.second))
                {
                    return false;
                }
                defined[definitions++] = value.result;
            }
        }
        return true;
    }

    std::array<Loop, 2> stringLoops_{};
    std::size_t stringCount_ = 0;
    std::array<Loop, 8> loops_{};
    std::size_t count_ = 0;
};

}
