#pragma once

#include "Compiler/IrCallArguments.h"
#include "Compiler/TypedIR.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <stop_token>

namespace litrity::cpp_detail
{

// Specialize closed integral loops over arrays and immutable string bytes.
// The string path also proves the two temporary views are private to the loop.
class ReadOnlyScalarLoopPlan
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
        IrRegister index = kInvalidIrRegister;
        IrRegister limit = kInvalidIrRegister;
        IrRegister step = kInvalidIrRegister;
        IrRegister condition = kInvalidIrRegister;
        IrInstructionId load = kInvalidIrInstructionId;
        IrInstructionId reduction = kInvalidIrInstructionId;
        IrInstructionId stringLength = kInvalidIrInstructionId;
        IrInstructionId byteSnapshot = kInvalidIrInstructionId;
        IrInstructionId byteCleanup = kInvalidIrInstructionId;
        IrInstructionId byteElement = kInvalidIrInstructionId;
        IrBlockId arrayHeader = kInvalidIrBlockId;
    };

    [[nodiscard]] bool
    prepare(const TypedProgram& program, IrFunctionId functionId, const std::stop_token& stop, bool enabled)
    {
        count_ = 0;
        const auto& function = program.function(functionId);
        if (!enabled || program.integerOverflowMode() != IntegerOverflowMode::Wrapping ||
            function.blockCount > kMaximumBlocks || function.registerCount > kMaximumInstructions)
        {
            return !stop.stop_requested();
        }
        bool hasSequence = false;
        for (std::uint32_t index = 0; index < function.registerCount; ++index)
        {
            const auto type = program.registerType(function.firstRegister + index);
            if (type == ValueType::Reference)
            {
                return !stop.stop_requested();
            }
            hasSequence |=
                type == ValueType::DynamicArray || type == ValueType::FixedArray || type == ValueType::StringBytesView;
        }
        if (!hasSequence)
        {
            return !stop.stop_requested();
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
            const auto loop = select(program, function, function.firstBlock + offset);
            if (loop.load != kInvalidIrInstructionId)
            {
                loops_[count_++] = loop;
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

    [[nodiscard]] const Loop* byteArray(IrBlockId header) const noexcept
    {
        for (std::size_t i = 0; i < count_; ++i)
        {
            if (loops_[i].arrayHeader == header)
            {
                return &loops_[i];
            }
        }
        return nullptr;
    }

    [[nodiscard]] const Loop* byteEntry(IrInstructionId id) const noexcept
    {
        for (std::size_t i = 0; i < count_; ++i)
        {
            const auto& loop = loops_[i];
            if ((loop.byteElement == kInvalidIrInstructionId ? loop.byteSnapshot : loop.byteElement) == id)
            {
                return &loops_[i];
            }
        }
        return nullptr;
    }

    [[nodiscard]] const Loop* byteCleanup(IrBlockId block) const noexcept
    {
        for (std::size_t i = 0; i < count_; ++i)
        {
            if (loops_[i].byteCleanup != kInvalidIrInstructionId && loops_[i].exit == block)
            {
                return &loops_[i];
            }
        }
        return nullptr;
    }

    [[nodiscard]] bool hasByteSnapshot() const noexcept
    {
        for (std::size_t i = 0; i < count_; ++i)
        {
            if (loops_[i].byteSnapshot != kInvalidIrInstructionId)
            {
                return true;
            }
        }
        return false;
    }

private:
    [[nodiscard]] static bool integer(const TypedProgram& program, IrRegister value) noexcept
    {
        return value != kInvalidIrRegister && isIntegerType(program.registerType(value)) &&
               program.registerEnumType(value) == kInvalidIrEnumId;
    }

    [[nodiscard]] static bool index(const TypedProgram& program, IrRegister value) noexcept
    {
        return integer(program, value) && program.registerType(value) == ValueType::U64;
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
    instructions(const TypedProgram& program, IrBlockId block, std::array<IrInstructionId, Size>& output) noexcept
    {
        std::size_t count = 0;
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

    // Match the scalar liveouts as well as both managed Ends. The emitter also
    // requires StringProjectionPlan's whole-function private-temporary proof.
    [[nodiscard]] static bool stringLengthReduction(const TypedProgram& program, std::span<const IrInstructionId> body)
    {
        if (body.size() != 9)
        {
            return false;
        }
        const auto& load = program.instruction(body[0]);
        const auto& view = program.instruction(body[1]);
        const auto& length = program.instruction(body[2]);
        const auto& narrow = program.instruction(body[3]);
        const auto& add = program.instruction(body[4]);
        const auto& move = program.instruction(body[5]);
        const auto& endView = program.instruction(body[6]);
        const auto& endValue = program.instruction(body[7]);
        if (view.opcode != IrOpcode::MakeStringBytesView || view.first != load.result ||
            length.opcode != IrOpcode::StringViewLength || length.first != view.result ||
            narrow.opcode != IrOpcode::ConvertIntegerChecked || narrow.first != length.result ||
            add.opcode != IrOpcode::AddI32Checked || move.opcode != IrOpcode::Move || move.first != add.result ||
            endView.opcode != IrOpcode::EndValueLifetime || endView.first != view.result ||
            endValue.opcode != IrOpcode::EndValueLifetime || endValue.first != load.result ||
            !index(program, length.result) || !integer(program, narrow.result) || !integer(program, add.result) ||
            !integer(program, move.result) || program.registerType(add.result) != program.registerType(narrow.result) ||
            program.registerType(move.result) != program.registerType(narrow.result) ||
            !((add.first == move.result && add.second == narrow.result) ||
              (add.second == move.result && add.first == narrow.result)))
        {
            return false;
        }
        const std::array liveouts{length.result, narrow.result, add.result, move.result};
        for (std::size_t i = 0; i < liveouts.size(); ++i)
        {
            if (std::find(liveouts.begin(), liveouts.begin() + i, liveouts[i]) != liveouts.begin() + i)
            {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] static Loop select(const TypedProgram& program, const IrFunction& function, IrBlockId header)
    {
        const auto inFunction = [&](IrBlockId block)
        {
            return block >= function.firstBlock && block - function.firstBlock < function.blockCount &&
                   program.block(block).reachable;
        };
        std::array<IrInstructionId, 3> head{};
        if (!inFunction(header) || instructions(program, header, head) != head.size())
        {
            return {};
        }
        const auto& compare = program.instruction(head[0]);
        const auto& branch = program.instruction(head[1]);
        const auto& jump = program.instruction(head[2]);
        if (compare.opcode != IrOpcode::LessI32 || !index(program, compare.first) || !index(program, compare.second) ||
            branch.opcode != IrOpcode::JumpIfFalse || branch.first != compare.result || jump.opcode != IrOpcode::Jump ||
            !inFunction(branch.target) || !inFunction(jump.target) || branch.target == jump.target ||
            branch.target == header || jump.target == header)
        {
            return {};
        }
        Loop loop{.header = header,
                  .body = jump.target,
                  .exit = branch.target,
                  .index = compare.first,
                  .limit = compare.second,
                  .condition = compare.result};
        std::array<IrInstructionId, kMaximumBody> body{};
        const auto bodyCount = instructions(program, loop.body, body);
        if (bodyCount < 2 || program.instruction(body[bodyCount - 1]).opcode != IrOpcode::Jump)
        {
            return {};
        }
        const auto& load = program.instruction(body[0]);
        const bool stringElements = load.opcode == IrOpcode::LoadArrayElement &&
                                    program.registerType(load.result) == ValueType::String &&
                                    program.registerType(load.first) == ValueType::DynamicArray &&
                                    stringLengthReduction(program, std::span(body).first(bodyCount));
        if ((load.opcode != IrOpcode::LoadArrayElement && load.opcode != IrOpcode::StringViewIndex) ||
            (!stringElements && !integer(program, load.result)) || load.second != loop.index)
        {
            return {};
        }
        const auto sourceType = program.registerType(load.first);
        const bool bytes = load.opcode == IrOpcode::StringViewIndex;
        const auto elementType = program.registerType(load.result);
        if (bytes)
        {
            if (sourceType != ValueType::StringBytesView || elementType != ValueType::U8)
            {
                return {};
            }
        }
        else if (sourceType == ValueType::DynamicArray || sourceType == ValueType::FixedArray)
        {
            const auto& element = program.arrayType(program.registerArrayType(load.first)).element;
            if (element.type != elementType || element.enumType != kInvalidIrEnumId)
            {
                return {};
            }
        }
        else
        {
            return {};
        }
        loop.load = body[0];
        loop.latch = program.instruction(body[bodyCount - 1]).target;
        std::array<IrInstructionId, 3> latch{};
        if (!inFunction(loop.latch) || loop.latch == loop.header || loop.latch == loop.body ||
            loop.latch == loop.exit || instructions(program, loop.latch, latch) != latch.size())
        {
            return {};
        }
        const auto& add = program.instruction(latch[0]);
        const auto& move = program.instruction(latch[1]);
        const auto& back = program.instruction(latch[2]);
        if (add.opcode != IrOpcode::AddI32Checked || add.first != loop.index || !index(program, add.second) ||
            !index(program, add.result) || move.opcode != IrOpcode::Move || move.first != add.result ||
            move.result != loop.index || back.opcode != IrOpcode::Jump || back.target != loop.header)
        {
            return {};
        }
        loop.step = add.second;
        const std::array controls{loop.index, loop.limit, loop.step, loop.condition, add.result};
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
        for (std::size_t position = 0; position + 1 < bodyCount; ++position)
        {
            const auto& value = program.instruction(body[position]);
            // Every byte fits each admitted destination. A narrowing conversion
            // keeps its normal checked operation and source diagnostic.
            const bool widenByte =
                bytes && value.opcode == IrOpcode::ConvertIntegerChecked && integer(program, value.first) &&
                program.registerType(value.first) == ValueType::U8 && integer(program, value.result) &&
                program.registerType(value.result) != ValueType::I8;
            if (position != 0 && !stringElements && !widenByte && !pure(program, value))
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
        // External entry into a body/latch cannot inherit a prior header proof.
        if (function.entryBlock == loop.body || function.entryBlock == loop.latch)
        {
            return {};
        }
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            const std::uint32_t block = function.firstBlock + offset;
            for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                const auto& value = program.instruction(id);
                if ((value.opcode == IrOpcode::Jump || value.opcode == IrOpcode::JumpIfFalse) &&
                    ((value.target == loop.body && block != loop.header) ||
                     (value.target == loop.latch && block != loop.body)))
                {
                    return {};
                }
            }
        }
        // Only the exact load/add/assignment recurrence has one carried scalar.
        // Distinct registers preserve the last element and both sum liveouts;
        // the independent unit-step latch can then be published once at exit.
        if (stringElements)
        {
            loop.stringLength = body[2];
            loop.reduction = body[4];
        }
        else if (!bytes && bodyCount == 4)
        {
            const auto& reduction = program.instruction(body[1]);
            const auto& assign = program.instruction(body[2]);
            const auto sum = assign.result;
            const bool operands = (reduction.first == sum && reduction.second == load.result) ||
                                  (reduction.second == sum && reduction.first == load.result);
            bool distinct = sum != load.result && sum != reduction.result && load.result != reduction.result;
            for (const auto control : controls)
            {
                distinct &= sum != control && load.result != control && reduction.result != control;
            }
            if (reduction.opcode == IrOpcode::AddI32Checked && assign.opcode == IrOpcode::Move &&
                assign.first == reduction.result && integer(program, sum) && operands && distinct &&
                program.registerType(sum) == elementType && program.registerType(reduction.result) == elementType)
            {
                loop.reduction = body[1];
            }
        }
        if (bytes)
        {
            loop.byteSnapshot = selectByteSnapshot(program, function, loop);
            if (loop.byteSnapshot == kInvalidIrInstructionId)
            {
                return {};
            }
            loop.byteCleanup = program.instruction(program.block(loop.exit).firstInstruction).next;
            loop.byteElement = selectByteElement(program, function, loop);
            if (loop.byteElement != kInvalidIrInstructionId)
            {
                loop.arrayHeader = selectByteArray(program, function, loop);
            }
        }
        return loop;
    }

    // A foreach over the owning array can share one bounds and domain check
    // across multiple fields. Keep its induction registers separate from every
    // inner write. On a rejected field the ordinary body resumes at this index.
    [[nodiscard]] static IrBlockId
    selectByteArray(const TypedProgram& program, const IrFunction& function, const Loop& loop) noexcept
    {
        const auto inFunction = [&](IrBlockId id)
        {
            return id >= function.firstBlock && id - function.firstBlock < function.blockCount &&
                   program.block(id).reachable;
        };
        const auto tail = program.instruction(loop.byteCleanup).next;
        if (tail == kInvalidIrInstructionId || program.instruction(tail).opcode != IrOpcode::Jump ||
            program.instruction(tail).next != kInvalidIrInstructionId)
        {
            return kInvalidIrBlockId;
        }
        const auto latch = program.instruction(tail).target;
        std::array<IrInstructionId, 3> ops{};
        if (!inFunction(latch) || instructions(program, latch, ops) != ops.size())
        {
            return kInvalidIrBlockId;
        }
        const auto& add = program.instruction(ops[0]);
        const auto& move = program.instruction(ops[1]);
        const auto& back = program.instruction(ops[2]);
        const auto& element = program.instruction(loop.byteElement);
        if (add.opcode != IrOpcode::AddI32Checked || add.first != element.second || !index(program, add.first) ||
            !index(program, add.second) || !index(program, add.result) || move.opcode != IrOpcode::Move ||
            move.result != add.first || move.first != add.result || back.opcode != IrOpcode::Jump ||
            !inFunction(back.target) || instructions(program, back.target, ops) != ops.size())
        {
            return kInvalidIrBlockId;
        }
        const auto& compare = program.instruction(ops[0]);
        const auto& branch = program.instruction(ops[1]);
        const auto& body = program.instruction(ops[2]);
        if (compare.opcode != IrOpcode::LessI32 || compare.first != add.first || !index(program, compare.second) ||
            branch.opcode != IrOpcode::JumpIfFalse || branch.first != compare.result || !inFunction(branch.target) ||
            body.opcode != IrOpcode::Jump || !inFunction(body.target) ||
            program.block(body.target).firstInstruction != loop.byteElement)
        {
            return kInvalidIrBlockId;
        }
        const std::array blocks{
            back.target, latch, body.target, branch.target, loop.header, loop.body, loop.latch, loop.exit};
        const std::array controls{add.first, add.second, add.result, compare.second, compare.result};
        const auto distinct = [](const auto& values)
        {
            for (std::size_t i = 0; i < values.size(); ++i)
            {
                if (std::find(values.begin() + i + 1, values.end(), values[i]) != values.end())
                {
                    return false;
                }
            }
            return true;
        };
        if (!distinct(blocks) || !distinct(controls))
        {
            return kInvalidIrBlockId;
        }
        for (const auto block : {body.target, loop.header, loop.body, loop.latch, loop.exit})
        {
            for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                if (std::ranges::find(controls, program.instruction(id).result) != controls.end())
                {
                    return kInvalidIrBlockId;
                }
            }
        }
        return back.target;
    }

    // Extend the byte borrow across its originating array read only when that
    // string slot is private and always ends before any effect or next iteration.
    [[nodiscard]] static IrInstructionId
    selectByteElement(const TypedProgram& program, const IrFunction& function, Loop& loop) noexcept
    {
        const auto owner = program.instruction(loop.byteSnapshot).first;
        for (std::uint32_t i = 0; i < function.parameterCount; ++i)
        {
            if (program.parameterRegister(function.parameterOffset + i) == owner)
            {
                return kInvalidIrInstructionId;
            }
        }
        auto end = program.instruction(loop.byteCleanup).next;
        while (end != kInvalidIrInstructionId && pure(program, program.instruction(end)))
        {
            end = program.instruction(end).next;
        }
        if (end == kInvalidIrInstructionId || program.instruction(end).opcode != IrOpcode::EndValueLifetime ||
            program.instruction(end).first != owner)
        {
            return kInvalidIrInstructionId;
        }
        auto element = kInvalidIrInstructionId;
        for (std::uint32_t b = 0; b < function.blockCount; ++b)
        {
            const auto& block = program.block(function.firstBlock + b);
            for (auto id = block.firstInstruction; id != kInvalidIrInstructionId; id = program.instruction(id).next)
            {
                const auto& op = program.instruction(id);
                if (hasCallArguments(op.opcode))
                {
                    for (std::uint32_t a = 0; a < op.argumentCount; ++a)
                    {
                        if (program.callArgument(op.argumentOffset + a) == owner)
                        {
                            return kInvalidIrInstructionId;
                        }
                    }
                }
                if (id == end || id == loop.byteSnapshot ||
                    (op.result != owner && op.first != owner && op.second != owner && op.third != owner))
                {
                    continue;
                }
                if (op.opcode != IrOpcode::LoadArrayElement || op.result != owner ||
                    program.registerType(op.first) != ValueType::DynamicArray || element != kInvalidIrInstructionId)
                {
                    return kInvalidIrInstructionId;
                }
                element = id;
            }
        }
        if (element == kInvalidIrInstructionId)
        {
            return element;
        }
        auto next = program.instruction(element).next;
        while (next != kInvalidIrInstructionId && pure(program, program.instruction(next)))
        {
            next = program.instruction(next).next;
        }
        if (next != loop.byteSnapshot)
        {
            return kInvalidIrInstructionId;
        }
        loop.byteCleanup = end;
        return element;
    }

    // A foreach byte loop owns two transient views. Require its exact setup
    // and immediate cleanup, and reject any other observation of either slot.
    [[nodiscard]] static IrInstructionId
    selectByteSnapshot(const TypedProgram& program, const IrFunction& function, const Loop& loop) noexcept
    {
        const auto view = program.instruction(loop.load).first;
        const auto end = program.block(loop.exit).firstInstruction;
        if (end == kInvalidIrInstructionId || program.instruction(end).opcode != IrOpcode::EndValueLifetime ||
            program.instruction(end).first != view || program.instruction(end).next == kInvalidIrInstructionId)
        {
            return kInvalidIrInstructionId;
        }
        const auto tempEnd = program.instruction(end).next;
        const auto& cleanup = program.instruction(tempEnd);
        const auto temp = cleanup.first;
        if (cleanup.opcode != IrOpcode::EndValueLifetime || temp == view ||
            program.registerType(temp) != ValueType::StringBytesView)
        {
            return kInvalidIrInstructionId;
        }
        const auto privateSlot = [&](IrRegister r)
        {
            return r == temp || r == view;
        };
        for (std::uint32_t i = 0; i < function.parameterCount; ++i)
        {
            if (privateSlot(program.parameterRegister(function.parameterOffset + i)))
            {
                return kInvalidIrInstructionId;
            }
        }
        IrInstructionId make = kInvalidIrInstructionId;
        IrInstructionId move = kInvalidIrInstructionId;
        IrInstructionId length = kInvalidIrInstructionId;
        for (std::uint32_t b = 0; b < function.blockCount; ++b)
        {
            const auto& block = program.block(function.firstBlock + b);
            for (auto id = block.firstInstruction; id != kInvalidIrInstructionId; id = program.instruction(id).next)
            {
                const auto& op = program.instruction(id);
                if (hasCallArguments(op.opcode))
                {
                    for (std::uint32_t a = 0; a < op.argumentCount; ++a)
                    {
                        if (privateSlot(program.callArgument(op.argumentOffset + a)))
                        {
                            return kInvalidIrInstructionId;
                        }
                    }
                }
                if (!privateSlot(op.result) && !privateSlot(op.first) && !privateSlot(op.second) &&
                    !privateSlot(op.third))
                {
                    continue;
                }
                if (op.opcode == IrOpcode::MakeStringBytesView && op.result == temp &&
                    make == kInvalidIrInstructionId && program.registerType(op.first) == ValueType::String)
                {
                    make = id;
                }
                else if (op.opcode == IrOpcode::Move && op.first == temp && op.result == view &&
                         move == kInvalidIrInstructionId)
                {
                    move = id;
                }
                else if (op.opcode == IrOpcode::StringViewLength && op.first == view && op.result == loop.limit &&
                         length == kInvalidIrInstructionId)
                {
                    length = id;
                }
                else if (id != loop.load && id != end && id != tempEnd)
                {
                    return kInvalidIrInstructionId;
                }
            }
        }
        if (make == kInvalidIrInstructionId || move == kInvalidIrInstructionId || length == kInvalidIrInstructionId ||
            program.instruction(make).next != move)
        {
            return kInvalidIrInstructionId;
        }
        auto current = program.instruction(move).next;
        std::array<IrInstructionId, 3> setup{};
        std::size_t count = 0;
        for (const auto opcode : {IrOpcode::LoadI32, IrOpcode::LoadI32, IrOpcode::Move})
        {
            if (current == kInvalidIrInstructionId || program.instruction(current).opcode != opcode ||
                !index(program, program.instruction(current).result))
            {
                return kInvalidIrInstructionId;
            }
            setup[count++] = current;
            current = program.instruction(current).next;
        }
        const auto& start = program.instruction(setup[0]);
        const auto& stride = program.instruction(setup[1]);
        const auto& assign = program.instruction(setup[2]);
        if (start.result == stride.result || stride.result != loop.step || stride.unsignedImmediate != 1 ||
            assign.first != start.result || assign.result != loop.index)
        {
            return kInvalidIrInstructionId;
        }
        const auto jump = program.instruction(length).next;
        return current == length && jump != kInvalidIrInstructionId &&
                       program.instruction(jump).opcode == IrOpcode::Jump &&
                       program.instruction(jump).target == loop.header
                   ? make
                   : kInvalidIrInstructionId;
    }

    std::array<Loop, 8> loops_{};
    std::size_t count_ = 0;
};

}
