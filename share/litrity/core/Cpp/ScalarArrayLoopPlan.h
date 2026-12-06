#pragma once

#include <cstdint>

#include "Compiler/TypedIR.h"
#include "Cpp/FixedReadOnlyParameterPlan.h"

#include <algorithm>
#include <array>
#include <span>
#include <stop_token>

namespace litrity::cpp_detail
{

// A bounded loop version, not a global alias or range assumption. Failed
// selection keeps every original label and failure-capable array operation.
class ScalarArrayLoopPlan
{
public:
    static constexpr std::size_t kMaximumBlocks = 128;
    static constexpr std::size_t kMaximumInstructions = 1024;
    static constexpr std::size_t kMaximumBody = 32;

    struct Loop
    {
        IrBlockId header = kInvalidIrBlockId;
        IrBlockId body = kInvalidIrBlockId;
        IrBlockId latch = kInvalidIrBlockId;
        IrBlockId exit = kInvalidIrBlockId;
        IrRegister owner = kInvalidIrRegister;
        IrRegister copy = kInvalidIrRegister;
        IrRegister counter = kInvalidIrRegister;
        IrRegister bound = kInvalidIrRegister;
        IrRegister condition = kInvalidIrRegister;
        IrRegister index = kInvalidIrRegister;
        IrRegister indexConstant = kInvalidIrRegister;
        IrRegister offset = kInvalidIrRegister;
        std::uint64_t indexExtent = 0;
        IrInstructionId load = kInvalidIrInstructionId;
        IrInstructionId store = kInvalidIrInstructionId;
        IrInstructionId projectedRead = kInvalidIrInstructionId;
        IrInstructionId indexReduction = kInvalidIrInstructionId;
    };

    struct EmptyExit
    {
        IrBlockId entry = kInvalidIrBlockId;
        IrRegister bound = kInvalidIrRegister;
        IrInstructionId result = kInvalidIrInstructionId;
    };

    [[nodiscard]] const EmptyExit& emptyExit() const noexcept
    {
        return emptyExit_;
    }

    [[nodiscard]] bool prepare(const TypedProgram& program, IrFunctionId id, const std::stop_token& stop, bool enabled)
    {
        count_ = 0;
        emptyExit_ = {};
        const auto& function = program.function(id);
        if (!enabled || program.integerOverflowMode() != IntegerOverflowMode::Wrapping ||
            function.blockCount > kMaximumBlocks || function.registerCount > kMaximumInstructions)
        {
            return !stop.stop_requested();
        }
        // Existing descriptors could retain an owner or modify scalar loop
        // controls without defining their registers. This slice admits none.
        bool hasArray = false;
        for (std::uint32_t index = 0; index < function.registerCount; ++index)
        {
            const auto type = program.registerType(function.firstRegister + index);
            if (type == ValueType::Reference)
            {
                return !stop.stop_requested();
            }
            hasArray |= type == ValueType::DynamicArray || type == ValueType::FixedArray;
        }
        if (!hasArray)
        {
            return !stop.stop_requested();
        }
        std::size_t visited = 0;
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            const auto& block = program.block(function.firstBlock + offset);
            for (auto instruction = block.firstInstruction; instruction != kInvalidIrInstructionId;
                 instruction = program.instruction(instruction).next)
            {
                const auto& value = program.instruction(instruction);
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
            const auto loop = select(program, function, function.firstBlock + offset, stop);
            if (loop.body != kInvalidIrBlockId)
            {
                loops_[count_++] = loop;
                if (loop.projectedRead != kInvalidIrInstructionId)
                {
                    const auto result = emptyReduction(program, function, loop);
                    if (result != kInvalidIrInstructionId)
                    {
                        emptyExit_ = {function.entryBlock, loop.bound, result};
                    }
                }
            }
        }
        return !stop.stop_requested();
    }

    [[nodiscard]] const Loop* body(IrBlockId block) const noexcept
    {
        for (std::size_t index = 0; index < count_; ++index)
        {
            if (loops_[index].body == block)
            {
                return &loops_[index];
            }
        }
        return nullptr;
    }

    [[nodiscard]] bool selected() const noexcept
    {
        return count_ != 0;
    }

private:
    [[nodiscard]] static bool integer(const TypedProgram& program, IrRegister value) noexcept
    {
        return value != kInvalidIrRegister && isIntegerType(program.registerType(value)) &&
               program.registerEnumType(value) == kInvalidIrEnumId;
    }

    [[nodiscard]] static bool pure(IrOpcode opcode) noexcept
    {
        return opcode == IrOpcode::LoadI32 || opcode == IrOpcode::Move || opcode == IrOpcode::AddI32Checked ||
               opcode == IrOpcode::SubtractI32Checked || opcode == IrOpcode::MultiplyI32Checked ||
               opcode == IrOpcode::NegateI32Checked || opcode == IrOpcode::BitwiseXorI32;
    }

    template <std::size_t Size>
    [[nodiscard]] static std::size_t
    instructions(const TypedProgram& program, IrBlockId block, std::array<IrInstructionId, Size>& output) noexcept
    {
        std::size_t count = 0;
        if (!program.block(block).reachable)
        {
            return 0;
        }
        for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
             id = program.instruction(id).next)
        {
            if (count == output.size())
            {
                return 0;
            }
            output[count++] = id;
        }
        return count;
    }

    // Recognize a closed, ordered prefix: (counter + invariant) % positive, or
    // (counter + invariant) & mask, then an optional local copy and a fixed load.
    // No intervening assignment can replace the sum, constant or selected index.
    struct AffineIndex
    {
        IrRegister offset = kInvalidIrRegister;
        IrInstructionId reduction = kInvalidIrInstructionId;
        IrInstructionId indexDefinition = kInvalidIrInstructionId;
    };

    [[nodiscard]] static AffineIndex
    affineIndex(const TypedProgram& program, const Loop& loop, std::span<const IrInstructionId> body)
    {
        if (body.size() < 4 || program.registerType(loop.counter) != ValueType::I32)
        {
            return {};
        }
        const auto& add = program.instruction(body[0]);
        const auto& literal = program.instruction(body[1]);
        const auto& reduction = program.instruction(body[2]);
        if (add.opcode != IrOpcode::AddI32Checked || (add.first != loop.counter && add.second != loop.counter) ||
            literal.opcode != IrOpcode::LoadI32 || literal.result == add.result ||
            (reduction.opcode != IrOpcode::RemainderI32Checked && reduction.opcode != IrOpcode::BitwiseAndI32) ||
            reduction.first != add.result || reduction.second != literal.result || literal.immediate < 0 ||
            (reduction.opcode == IrOpcode::RemainderI32Checked && literal.immediate == 0))
        {
            return {};
        }
        const auto& next = program.instruction(body[3]);
        const bool copy = next.opcode == IrOpcode::Move && next.first == reduction.result;
        if (copy && body.size() < 5)
        {
            return {};
        }
        const auto& load = program.instruction(body[copy ? 4 : 3]);
        if (load.opcode != IrOpcode::LoadArrayElement || program.registerType(load.first) != ValueType::FixedArray ||
            load.second != (copy ? next.result : reduction.result))
        {
            return {};
        }
        return {add.first == loop.counter ? add.second : add.first, body[2], body[copy ? 3 : 2]};
    }

    [[nodiscard]] static bool
    ownerUses(const TypedProgram& program, const IrFunction& function, const Loop& loop, const std::stop_token& stop)
    {
        if (function.entryBlock == loop.body || function.entryBlock == loop.latch)
        {
            return false;
        }
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            const std::uint32_t block = function.firstBlock + offset;
            for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& value = program.instruction(id);
                if ((value.opcode == IrOpcode::Jump || value.opcode == IrOpcode::JumpIfFalse) &&
                    ((value.target == loop.body && block != loop.header) ||
                     (value.target == loop.latch && block != loop.body)))
                {
                    return false;
                }
                if (value.second == loop.owner || value.third == loop.owner)
                {
                    return false;
                }
                if (value.first == loop.owner || value.result == loop.owner)
                {
                    switch (value.opcode)
                    {
                    case IrOpcode::MakeArray:
                    case IrOpcode::Move:
                    case IrOpcode::LoadArrayElement:
                    case IrOpcode::StoreArrayElement:
                    case IrOpcode::ArrayLength:
                    case IrOpcode::ArrayCapacity:
                    case IrOpcode::ArrayPush:
                    case IrOpcode::ArrayPop:
                    case IrOpcode::ArrayRemove:
                    case IrOpcode::ArrayReserve:
                    case IrOpcode::ArrayResize:
                    case IrOpcode::ArrayClear:
                    case IrOpcode::EndValueLifetime:
                        break;
                    default:
                        return false;
                    }
                }
                switch (value.opcode)
                {
                case IrOpcode::Call:
                    for (std::uint32_t argument = 0; argument < value.argumentCount; ++argument)
                    {
                        if (program.callArgument(value.argumentOffset + argument) != loop.owner)
                        {
                            continue;
                        }
                        FixedReadOnlyParameterPlan leaf;
                        if (program.registerType(loop.owner) != ValueType::FixedArray ||
                            !leaf.prepare(program, value.callee, stop, true) || !leaf.selected() ||
                            leaf.parameterIndex() != argument)
                        {
                            return false;
                        }
                        // The loop body contains no calls. This separate call
                        // only observes the fixed owner and cannot retain its
                        // address or invalidate any guarded iteration.
                    }
                    break;
                case IrOpcode::NativeCall:
                case IrOpcode::HostCall:
                case IrOpcode::ConcatStrings:
                case IrOpcode::LibraryCall:
                case IrOpcode::FloatApproxEqual:
                case IrOpcode::MakeStruct:
                case IrOpcode::MakeArray:
                case IrOpcode::MakeMap:
                case IrOpcode::MakeContainer:
                case IrOpcode::ContainerCall:
                case IrOpcode::GeneratorCreate:
                case IrOpcode::CreateOperation:
                case IrOpcode::SpawnOperation:
                    for (std::uint32_t argument = 0; argument < value.argumentCount; ++argument)
                    {
                        if (program.callArgument(value.argumentOffset + argument) == loop.owner)
                        {
                            return false;
                        }
                    }
                    break;
                default:
                    break;
                }
            }
        }
        return true;
    }

    [[nodiscard]] static Loop
    select(const TypedProgram& program, const IrFunction& function, IrBlockId header, const std::stop_token& stop)
    {
        std::array<IrInstructionId, 4> head{};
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
            jump.target == header || branch.target == header || jump.target == branch.target)
        {
            return {};
        }
        if (headCount == 4 && (program.instruction(head[0]).opcode != IrOpcode::LoadI32 ||
                               program.instruction(head[0]).result != compare.second))
        {
            return {};
        }
        Loop loop{.header = header,
                  .body = jump.target,
                  .exit = branch.target,
                  .counter = compare.first,
                  .bound = compare.second,
                  .condition = compare.result};
        std::array<IrInstructionId, kMaximumBody> body{};
        const auto bodyCount = instructions(program, loop.body, body);
        if (bodyCount < 4 || program.instruction(body[bodyCount - 1]).opcode != IrOpcode::Jump)
        {
            return {};
        }
        loop.latch = program.instruction(body[bodyCount - 1]).target;
        if (loop.latch == header || loop.latch == loop.body || loop.latch == loop.exit)
        {
            return {};
        }
        std::array<IrInstructionId, 5> latch{};
        const auto latchCount = instructions(program, loop.latch, latch);
        if (latchCount != 4 && latchCount != 5)
        {
            return {};
        }
        const auto& step = program.instruction(latch[latchCount - 4]);
        const auto& add = program.instruction(latch[latchCount - 3]);
        const auto& move = program.instruction(latch[latchCount - 2]);
        const auto& back = program.instruction(latch[latchCount - 1]);
        const auto type = program.registerType(loop.counter);
        const auto one = isSignedIntegerType(type) ? step.immediate == 1 : step.unsignedImmediate == 1;
        if (step.opcode != IrOpcode::LoadI32 || !one || !integer(program, step.result) ||
            program.registerType(step.result) != type || add.opcode != IrOpcode::AddI32Checked ||
            add.first != loop.counter || add.second != step.result || !integer(program, add.result) ||
            program.registerType(add.result) != type || move.opcode != IrOpcode::Move || move.first != add.result ||
            move.result != loop.counter || back.opcode != IrOpcode::Jump || back.target != header)
        {
            return {};
        }
        const std::array controls{loop.counter, loop.bound, loop.condition, step.result, add.result};
        for (std::size_t index = 0; index < controls.size(); ++index)
        {
            for (std::size_t other = index + 1; other < controls.size(); ++other)
            {
                if (controls[index] == controls[other])
                {
                    return {};
                }
            }
        }
        const auto affine = affineIndex(program, loop, std::span(body).first(bodyCount));
        loop.offset = affine.offset;
        if (loop.offset != kInvalidIrRegister && std::ranges::find(controls, loop.offset) != controls.end())
        {
            return {};
        }
        if (latchCount == 5)
        {
            const auto& old = program.instruction(latch[0]);
            if (old.opcode != IrOpcode::Move || old.first != loop.counter || !integer(program, old.result) ||
                old.result == loop.offset)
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
        const auto& first = program.instruction(body[0]);
        if (first.opcode == IrOpcode::Move && program.registerType(first.result) == ValueType::FixedArray)
        {
            const auto& end = program.instruction(body[bodyCount - 2]);
            if (first.first == first.result || program.registerType(first.first) != ValueType::FixedArray ||
                program.registerArrayType(first.first) != program.registerArrayType(first.result) ||
                end.opcode != IrOpcode::EndValueLifetime || end.first != first.result)
            {
                return {};
            }
            loop.owner = first.first;
            loop.copy = first.result;
        }
        for (std::size_t index = 0; index + 1 < bodyCount; ++index)
        {
            const auto id = body[index];
            const auto& value = program.instruction(id);
            if (loop.copy != kInvalidIrRegister && (index == 0 || index == bodyCount - 2))
            {
                continue;
            }
            if (value.opcode == IrOpcode::LoadArrayElement)
            {
                const auto ownerType = program.registerType(value.first);
                if (!integer(program, value.result) ||
                    (ownerType != ValueType::DynamicArray && ownerType != ValueType::FixedArray))
                {
                    return {};
                }
                if (loop.copy != kInvalidIrRegister && value.first != loop.copy && value.first != loop.owner)
                {
                    return {};
                }
                if (loop.load != kInvalidIrInstructionId &&
                    (loop.copy == kInvalidIrRegister || value.second != loop.index))
                {
                    return {};
                }
                if (loop.load == kInvalidIrInstructionId)
                {
                    loop.load = id;
                    loop.index = value.second;
                    if (loop.copy == kInvalidIrRegister)
                    {
                        loop.owner = value.first;
                    }
                }
                const auto& element = program.arrayType(program.registerArrayType(loop.owner)).element;
                if (!isIntegerType(element.type) || element.enumType != kInvalidIrEnumId ||
                    element.type != program.registerType(value.result))
                {
                    return {};
                }
            }
            else if (value.opcode == IrOpcode::Call)
            {
                // A single read of the same copied cell can consume its scalar replacement.
                // The emitter guards the leaf's logical admission before entering the fast loop.
                if (loop.copy == kInvalidIrRegister || loop.store == kInvalidIrInstructionId ||
                    loop.projectedRead != kInvalidIrInstructionId || value.argumentCount != 2 ||
                    program.callArgument(value.argumentOffset) != loop.copy ||
                    program.callArgument(value.argumentOffset + 1) != loop.index || !integer(program, value.result))
                {
                    return {};
                }
                const auto& leaf = program.function(value.callee);
                if (leaf.kind != FunctionKind::Ordinary || leaf.isInitializer || leaf.parameterCount != 2 ||
                    leaf.blockCount != 1 || leaf.registerCount != 3)
                {
                    return {};
                }
                const auto array = program.parameterRegister(leaf.parameterOffset);
                const auto slot = program.parameterRegister(leaf.parameterOffset + 1);
                const auto& entry = program.block(leaf.entryBlock);
                std::array<IrInstructionId, 3> ops{};
                if (instructions(program, leaf.entryBlock, ops) != 3)
                {
                    return {};
                }

                const auto& read = program.instruction(entry.firstInstruction);
                const auto& end = program.instruction(ops[1]);
                const auto& ret = program.instruction(ops[2]);
                if (read.opcode != IrOpcode::LoadArrayElement || read.first != array || read.second != slot ||
                    end.opcode != IrOpcode::EndValueLifetime || end.first != array || ret.opcode != IrOpcode::Return ||
                    ret.first != read.result)
                {
                    return {};
                }

                loop.projectedRead = id;
            }
            else if (value.opcode == IrOpcode::StoreArrayElement)
            {
                if (loop.load == kInvalidIrInstructionId || loop.store != kInvalidIrInstructionId ||
                    value.first != (loop.copy == kInvalidIrRegister ? loop.owner : loop.copy) ||
                    value.second != loop.index || !integer(program, value.result))
                {
                    return {};
                }
                loop.store = id;
                continue; // Store's result operand is an input, not a definition.
            }
            else if (id == affine.reduction ||
                     (value.opcode == IrOpcode::RemainderI32Checked && loop.load == kInvalidIrInstructionId))
            {
                if (loop.indexReduction != kInvalidIrInstructionId || index == 0 ||
                    (id != affine.reduction && value.first != loop.counter) || !integer(program, value.result) ||
                    program.registerType(value.result) != type || program.registerType(value.second) != type)
                {
                    return {};
                }
                const auto& divisor = program.instruction(body[index - 1]);
                if (divisor.opcode != IrOpcode::LoadI32 || divisor.result != value.second ||
                    (isSignedIntegerType(type) && divisor.immediate < 0))
                {
                    return {};
                }
                loop.indexExtent = isSignedIntegerType(type) ? static_cast<std::uint64_t>(divisor.immediate)
                                                             : divisor.unsignedImmediate;
                if (value.opcode == IrOpcode::BitwiseAndI32)
                {
                    ++loop.indexExtent; // Nonnegative i32 mask: result is at most the mask.
                }
                if (loop.indexExtent == 0)
                {
                    return {};
                }
                loop.indexReduction = id;
                loop.indexConstant = value.second;
            }
            // A payload remainder after the load uses the ordinary emitter,
            // including its failure and location, before the unchecked store.
            else if ((!pure(value.opcode) &&
                      !(loop.offset != kInvalidIrRegister && value.opcode == IrOpcode::RemainderI32Checked)) ||
                     !integer(program, value.result) ||
                     (value.first != kInvalidIrRegister && !integer(program, value.first)) ||
                     (value.second != kInvalidIrRegister && !integer(program, value.second)) ||
                     value.third != kInvalidIrRegister)
            {
                return {};
            }
            if (value.result == loop.offset)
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
        if (loop.load == kInvalidIrInstructionId || loop.store == kInvalidIrInstructionId)
        {
            return {};
        }
        auto definition =
            affine.indexDefinition != kInvalidIrInstructionId ? affine.indexDefinition : loop.indexReduction;
        if (loop.copy != kInvalidIrRegister && definition != kInvalidIrInstructionId)
        {
            const auto& reduction = program.instruction(definition);
            const auto& next = program.instruction(reduction.next);
            if (next.opcode == IrOpcode::Move && next.first == reduction.result && next.result == loop.index)
            {
                definition = reduction.next;
            }
        }
        if (definition == kInvalidIrInstructionId ? loop.index != loop.counter
                                                  : loop.index != program.instruction(definition).result)
        {
            return {};
        }
        if (program.registerType(loop.owner) == ValueType::FixedArray &&
            loop.indexReduction == kInvalidIrInstructionId && headCount == 4)
        {
            const auto length = program.arrayType(program.registerArrayType(loop.owner)).length;
            const auto& bound = program.instruction(head[0]);
            const bool nonnegative = !isSignedIntegerType(type) || bound.immediate >= 0;
            const auto limit =
                isSignedIntegerType(type) ? static_cast<std::uint64_t>(bound.immediate) : bound.unsignedImmediate;
            // Small fixed loops with a constant upper bound expose unrolling to
            // the C++ optimizer. Versioning them can obstruct scalar replacement
            // and whole-expression folding. Keep that simpler original CFG;
            // variable bounds and repeated modulo updates still use the guard.
            constexpr std::uint64_t kMaximumUnrolledExtent = 32;
            if (nonnegative && length <= kMaximumUnrolledExtent && limit <= length)
            {
                return {};
            }
        }
        // Non-SSA scratch writes must not invalidate the range proof between
        // remainder, read and write. The divisor and remainder each define once.
        for (std::size_t index = 0; index + 1 < bodyCount; ++index)
        {
            const auto& value = program.instruction(body[index]);
            if (value.opcode == IrOpcode::StoreArrayElement)
            {
                continue;
            }
            if ((value.result == loop.index && body[index] != definition) ||
                (loop.indexConstant != kInvalidIrRegister && value.result == loop.indexConstant &&
                 body[index + 1] != loop.indexReduction))
            {
                return {};
            }
        }
        return ownerUses(program, function, loop, stop) ? loop : Loop{};
    }

    // Recognize the zero-trip path of a literal-initialized integer reduction. Frame
    // admission and storage construction still precede the generated entry block.
    [[nodiscard]] static IrInstructionId
    emptyReduction(const TypedProgram& program, const IrFunction& function, const Loop& loop)
    {
        std::array<IrInstructionId, kMaximumBody> entry{};
        std::array<IrInstructionId, 3> header{};
        std::array<IrInstructionId, 2> exit{};
        const auto count = instructions(program, function.entryBlock, entry);
        if (count < 8 || program.integerOverflowMode() != IntegerOverflowMode::Wrapping ||
            instructions(program, loop.header, header) != header.size() ||
            instructions(program, loop.exit, exit) != exit.size())
        {
            return kInvalidIrInstructionId;
        }
        bool parameterBound = false;
        for (std::uint32_t i = 0; i < function.parameterCount; ++i)
        {
            parameterBound |= program.parameterRegister(function.parameterOffset + i) == loop.bound;
        }
        for (std::size_t i = 0; i < count; ++i)
        {
            const auto& op = program.instruction(entry[i]);
            if (!parameterBound || op.result == loop.bound)
            {
                return kInvalidIrInstructionId;
            }
            if (i < count - 8 &&
                (!integer(program, op.result) || (op.opcode != IrOpcode::LoadI32 && op.opcode != IrOpcode::Move &&
                 op.opcode != IrOpcode::AddI32Checked && op.opcode != IrOpcode::SubtractI32Checked &&
                 op.opcode != IrOpcode::MultiplyI32Checked)))
            {
                return kInvalidIrInstructionId;
            }
        }
        const auto& make = program.instruction(entry[count - 8]);
        const auto& owner = program.instruction(entry[count - 7]);
        const auto& end = program.instruction(entry[count - 6]);
        const auto& initial = program.instruction(entry[count - 5]);
        const auto& sum = program.instruction(entry[count - 4]);
        const auto& start = program.instruction(entry[count - 3]);
        const auto& counter = program.instruction(entry[count - 2]);
        const auto& jump = program.instruction(entry[count - 1]);
        const auto& cleanup = program.instruction(exit[0]);
        const auto& ret = program.instruction(exit[1]);
        if (make.opcode != IrOpcode::MakeArray || program.registerType(make.result) != ValueType::FixedArray ||
            make.argumentCount != program.arrayType(make.arrayType).length ||
            owner.opcode != IrOpcode::Move || owner.first != make.result || owner.result != loop.owner ||
            end.opcode != IrOpcode::EndValueLifetime || end.first != make.result ||
            initial.opcode != IrOpcode::LoadI32 || sum.opcode != IrOpcode::Move || sum.first != initial.result ||
            start.opcode != IrOpcode::LoadI32 || start.immediate != 0 || start.unsignedImmediate != 0 ||
            counter.opcode != IrOpcode::Move || counter.first != start.result || counter.result != loop.counter ||
            jump.opcode != IrOpcode::Jump || jump.target != loop.header ||
            cleanup.opcode != IrOpcode::EndValueLifetime || cleanup.first != loop.owner ||
            ret.opcode != IrOpcode::Return || ret.first != sum.result ||
            sum.result == start.result || sum.result == loop.counter || sum.result == loop.condition)
        {
            return kInvalidIrInstructionId;
        }
        return entry[count - 5];
    }

    EmptyExit emptyExit_{};
    std::array<Loop, 8> loops_{};
    std::size_t count_ = 0;
};
}
