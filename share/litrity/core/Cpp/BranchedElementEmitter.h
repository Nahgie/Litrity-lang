#pragma once

#include "Compiler/TypedIR.h"
#include "Cpp/FixedRowIntegerRange.h"
#include "Cpp/ScalarReferenceLoopPlan.h"

#include <algorithm>
#include <array>
#include <limits>

namespace litrity::cpp_detail
{

// A single live element may span several basic blocks in a foreach body.
// Verify every outgoing edge and every operation up to its lifetime end.
// Only a proved induction loop may carry an admitted span across its backedge.
template <typename Writer> class BranchedElementEmitter
{
public:
    explicit BranchedElementEmitter(Writer& writer)
        : w_(writer)
        , program_(writer.program_)
    {
    }

    [[nodiscard]] bool emitFixedResult()
    {
        const auto& fn = program_.function(w_.function_);
        if (fn.returnType != ValueType::I32 || fn.registerCount > BranchedFieldTilePlan::kRegisters ||
            fn.blockCount > 128 || !w_.hasPathReferences_ || w_.hasMappedReferences_ ||
            program_.block(fn.entryBlock).firstInstruction == kInvalidIrInstructionId ||
            program_.instruction(program_.block(fn.entryBlock).firstInstruction).opcode != IrOpcode::MakeArray)
        {
            return false;
        }
        for (std::uint32_t b = 0; b < fn.blockCount; ++b)
        {
            const auto first = fn.firstBlock + b;
            const auto id = program_.block(first).firstInstruction;
            if (id == kInvalidIrInstructionId || program_.instruction(id).opcode != IrOpcode::ReferenceArrayElement)
            {
                continue;
            }
            const auto& element = program_.instruction(id);
            const auto owner = selectOwner(first, element);
            if (owner == kInvalidIrRegister)
            {
                return false;
            }
            const auto repeat = repeatPlan(element.first, owner);
            const auto passes = fixedPasses(repeat);
            if (passes == 0)
            {
                return false;
            }
            const auto tile = BranchedFieldTilePlan::select(
                program_, w_.function_, {blocks_.data(), count_}, start_, w_.staticReferences_, w_.stop_);
            FixedRowTraversalPlan plan(program_, fn);
            if (tile.dirty.none() || !plan.select(w_.scalarAppends_, loop_, repeat, tile.fields, w_.stop_))
            {
                return false;
            }
            const bool narrow =
                FixedRowIntegerRange(program_, fn, continuation_, w_.stop_).fitsI16(plan, first, passes);
            emitFixedTiles(plan, tile, passes, narrow);
            return true;
        }
        return false;
    }

    void emit(IrBlockId first)
    {
        const auto start = program_.block(first).firstInstruction;
        const auto& element = program_.instruction(start);
        const auto owner = selectOwner(first, element);
        if (owner == kInvalidIrRegister || count_ < 2)
        {
            return;
        }
        const auto savedId = w_.instruction_;
        const auto savedRange = w_.range_;
        const auto& target = program_.referenceType(program_.registerReferenceType(element.result));
        const auto repeat = repeatPlan(element.first, owner);
        w_.append("    if constexpr (!Metered && kReferenceDepth >= 2U)\n    {\n        auto* owner = static_cast<");
        w_.registerType(owner);
        w_.append("*>(");
        w_.reg(element.first);
        w_.append(".view().root);\n");
        if (loop_.body != kInvalidIrBlockId)
        {
            w_.append("        std::span<");
            w_.type(ValueType::Struct, kInvalidIrArrayId, target.target.structType);
            w_.append("> rows;\n        if (owner && ");
            w_.reg(loop_.index);
            w_.append(" == 0U && ");
            w_.reg(loop_.step);
            w_.append(" == 1U)\n        {\n            rows = owner->guardedMutableElements(state.memory, ");
            w_.reg(loop_.limit);
            w_.append(");\n        }\n");
            if (repeat.header != kInvalidIrBlockId)
            {
                const auto tile = BranchedFieldTilePlan::select(
                    program_, w_.function_, {blocks_.data(), count_}, start_, w_.staticReferences_, w_.stop_);
                if (tile.dirty.any())
                {
                    emitTiles(tile, repeat, target.target.structType);
                }
            }
            w_.append("        if (auto* row = !rows.empty() ? rows.data() :\n                ");
        }
        else
        {
            w_.append("        if (auto* row = ");
        }
        w_.append("owner ? owner->guardedMutableElement(state.memory, ");
        w_.reg(element.second);
        w_.append(") : nullptr)\n        {\n");
        for (std::size_t index = 0; index < count_; ++index)
        {
            if (index != 0 || loop_.body != kInvalidIrBlockId)
            {
                label(blocks_[index]);
                w_.append(":\n");
            }
            emitBlock(blocks_[index]);
        }
        if (loop_.body != kInvalidIrBlockId)
        {
            advance(repeat);
        }
        w_.append("        }\n    }\n");
        w_.instruction_ = savedId;
        w_.range_ = savedRange;
    }

private:
    Writer& w_;
    const TypedProgram& program_;
    IrInstructionId start_ = kInvalidIrInstructionId;
    IrRegister row_ = kInvalidIrRegister;
    std::array<IrBlockId, 24> blocks_{};
    std::array<bool, 24> finished_{};
    std::size_t count_ = 0;
    std::size_t instructions_ = 0;
    IrBlockId continuation_ = kInvalidIrBlockId;
    bool mixedExits_ = false;
    bool packedBody_ = false;
    ScalarReferenceLoopPlan::Loop loop_;

    [[nodiscard]] IrRegister selectOwner(IrBlockId first, const IrInstruction& element)
    {
        if (program_.registerType(element.first) != ValueType::Reference)
        {
            return kInvalidIrRegister;
        }
        const auto owner = w_.staticReferences_.path(program_, element.first);
        const auto& target = program_.referenceType(program_.registerReferenceType(element.result));
        if (owner.root == kInvalidIrRegister || owner.size != 0 ||
            (w_.localInlineBody_ && w_.localInlineArrays_.capacity(program_, owner.root) != 0) ||
            program_.registerType(owner.root) != ValueType::DynamicArray || target.readOnly ||
            target.target.type != ValueType::Struct ||
            program_.structType(target.target.structType).hostObject.kind != interop::HostObjectKind::None ||
            program_.structType(target.target.structType).libraryKind != runtime::LibraryStructKind::None)
        {
            return kInvalidIrRegister;
        }
        start_ = program_.block(first).firstInstruction;
        row_ = element.result;
        if (!visit(first))
        {
            return kInvalidIrRegister;
        }
        loop_ = selectLoop(first, element.second);
        return owner.root;
    }

    [[nodiscard]] ScalarReferenceLoopPlan::Loop selectLoop(IrBlockId first, IrRegister index) const noexcept
    {
        if (mixedExits_ || continuation_ == kInvalidIrBlockId)
        {
            return {};
        }
        const auto back = program_.block(continuation_).lastInstruction;
        if (back == kInvalidIrInstructionId || program_.instruction(back).opcode != IrOpcode::Jump)
        {
            return {};
        }
        const auto header = program_.instruction(back).target;
        auto loop = ScalarReferenceLoopPlan::inductionHeader(program_, header);
        if (loop.body != first || loop.index != index ||
            !ScalarReferenceLoopPlan::inductionLatch(program_, header, continuation_, loop))
        {
            return {};
        }
        for (std::size_t i = 0; i < count_; ++i)
        {
            for (auto id = program_.block(blocks_[i]).firstInstruction; id != kInvalidIrInstructionId;
                 id = program_.instruction(id).next)
            {
                const auto result = program_.instruction(id).result;
                if (result == index || result == loop.limit || result == loop.step || result == loop.condition)
                {
                    return {};
                }
            }
        }
        return loop;
    }

    [[nodiscard]] bool integer(IrRegister reg) const noexcept
    {
        return reg != kInvalidIrRegister && isIntegerType(program_.registerType(reg)) &&
               program_.registerEnumType(reg) == kInvalidIrEnumId;
    }

    [[nodiscard]] bool scalar(const IrInstruction& op) const noexcept
    {
        switch (op.opcode)
        {
        case IrOpcode::LoadI32:
            return integer(op.result);
        case IrOpcode::Move:
        case IrOpcode::NegateI32Checked:
            return integer(op.result) && integer(op.first);
        case IrOpcode::AddI32Checked:
        case IrOpcode::SubtractI32Checked:
        case IrOpcode::MultiplyI32Checked:
            return integer(op.result) && integer(op.first) && integer(op.second);
        case IrOpcode::EqualI32:
        case IrOpcode::NotEqualI32:
        case IrOpcode::LessI32:
        case IrOpcode::LessEqualI32:
        case IrOpcode::GreaterI32:
        case IrOpcode::GreaterEqualI32:
            return program_.registerType(op.result) == ValueType::Bool && integer(op.first) && integer(op.second);
        default:
            return false;
        }
    }

    [[nodiscard]] bool visit(IrBlockId block)
    {
        const auto end = blocks_.begin() + count_;
        const auto found = std::find(blocks_.begin(), end, block);
        if (found != end)
        {
            return finished_[static_cast<std::size_t>(found - blocks_.begin())];
        }
        if (count_ == blocks_.size())
        {
            return false;
        }
        const auto slot = count_++;
        blocks_[slot] = block;
        const auto& body = program_.block(block);
        if (body.lastInstruction == kInvalidIrInstructionId ||
            program_.instruction(body.lastInstruction).opcode != IrOpcode::Jump)
        {
            return false;
        }
        auto field = kInvalidIrRegister;
        bool ended = false;
        for (auto id = body.firstInstruction; id != kInvalidIrInstructionId; id = program_.instruction(id).next)
        {
            if (++instructions_ > 128)
            {
                return false;
            }
            const auto& op = program_.instruction(id);
            if (id == start_ || scalar(op))
            {
                continue;
            }
            switch (op.opcode)
            {
            case IrOpcode::ReferenceStructField:
            {
                const auto& target = program_.referenceType(program_.registerReferenceType(op.result)).target;
                if (op.first != row_ || op.result == row_ || field != kInvalidIrRegister ||
                    !isIntegerType(target.type) || target.enumType != kInvalidIrEnumId)
                {
                    return false;
                }
                field = op.result;
                break;
            }
            case IrOpcode::LoadReferenceFieldPath:
                if (op.first != row_ || op.argumentCount != 1 || !integer(op.result))
                {
                    return false;
                }
                break;
            case IrOpcode::LoadReference:
            case IrOpcode::StoreReference:
                if (field == kInvalidIrRegister || op.first != field ||
                    !integer(op.opcode == IrOpcode::LoadReference ? op.result : op.second))
                {
                    return false;
                }
                break;
            case IrOpcode::EndValueLifetime:
                if (op.first == row_ && field == kInvalidIrRegister && op.next == body.lastInstruction &&
                    program_.instruction(op.next).opcode == IrOpcode::Jump)
                {
                    ended = true;
                }
                else if (op.first != field || field == kInvalidIrRegister)
                {
                    return false;
                }
                field = kInvalidIrRegister;
                break;
            case IrOpcode::JumpIfFalse:
            case IrOpcode::Jump:
                if (field != kInvalidIrRegister || (!ended && !visit(op.target)))
                {
                    return false;
                }
                if (ended)
                {
                    mixedExits_ |= continuation_ != kInvalidIrBlockId && continuation_ != op.target;
                    continuation_ = op.target;
                }
                break;
            default:
                return false;
            }
        }
        finished_[slot] = true;
        return true;
    }

    void label(IrBlockId block)
    {
        w_.append("row");
        w_.number(start_);
        w_.append("_b");
        w_.number(block);
    }

    void member(std::uint32_t field)
    {
        if (packedBody_)
        {
            w_.append("packed.f");
            w_.number(field);
            return;
        }
        w_.append("row->template provenInitializedField<");
        w_.number(field);
        w_.append("U>()");
    }

    void ordinary(IrInstructionId id, std::uint32_t indentation)
    {
        w_.instruction_ = id;
        const auto from = w_.output_.size();
        w_.emitInstruction(program_.instruction(id));
        w_.indentOutput(from, true, indentation);
    }

    [[nodiscard]] ScalarReferenceLoopPlan::Continuation repeatPlan(IrRegister reference, IrRegister owner) const
    {
        if (loop_.body == kInvalidIrBlockId)
        {
            return {};
        }
        const auto header = program_.instruction(program_.block(loop_.latch).lastInstruction).target;
        return ScalarReferenceLoopPlan::selectContinuation(
            program_, w_.function_, header, loop_, {reference, owner}, w_.stop_);
    }

    void advance(const ScalarReferenceLoopPlan::Continuation& repeat)
    {
        const auto next = program_.instruction(program_.block(loop_.latch).firstInstruction).result;
        label(loop_.latch);
        w_.append(":\n            if (!rows.empty())\n            {\n                ");
        w_.reg(next);
        w_.append(" = ");
        w_.reg(loop_.index);
        w_.append(" + 1U;\n                ");
        w_.reg(loop_.index);
        w_.append(" = ");
        w_.reg(next);
        w_.append(";\n                ");
        w_.reg(loop_.condition);
        w_.append(" = ");
        w_.reg(loop_.index);
        w_.append(" < ");
        w_.reg(loop_.limit);
        w_.append(";\n                if (");
        w_.reg(loop_.condition);
        w_.append(")\n                {\n                    ++row;\n                    goto ");
        label(loop_.body);
        w_.append(";\n                }\n");
        if (repeat.header != kInvalidIrBlockId)
        {
            repeatTraversal(repeat);
        }
        w_.append("                goto ");
        w_.blockLabel(loop_.exit);
        w_.append(";\n            }\n            goto ");
        w_.blockLabel(loop_.latch);
        w_.append(";\n");
    }

    void repeatTraversal(const ScalarReferenceLoopPlan::Continuation& repeat)
    {
        // The root-inactive gap contains only total scalar operations. The
        // next traversal rebinds this very descriptor to the same array and
        // starts at zero with unit stride and its full length. Keep frame
        // order and replay all observable scalar writes at their original edges.
        w_.append("                if (owner == &");
        w_.reg(repeat.owner);
        w_.append(" && rows.size() == owner->size())\n                {\n");
        endTraversal(repeat);
        w_.append("                    if (!");
        w_.reg(repeat.condition);
        w_.append(")\n                    {\n                        goto ");
        w_.blockLabel(repeat.exit);
        w_.append(";\n                    }\n");
        startTraversal(repeat);
        w_.append("                    row = rows.data();\n                    goto ");
        label(loop_.body);
        w_.append(";\n                }\n");
    }

    void endTraversal(const ScalarReferenceLoopPlan::Continuation& repeat)
    {
        ordinary(program_.block(loop_.exit).firstInstruction, 4);
        for (std::size_t i = 0; i < repeat.setup; ++i)
        {
            ordinary(repeat.instructions[i], 4);
        }
    }

    void startTraversal(const ScalarReferenceLoopPlan::Continuation& repeat)
    {
        for (std::size_t i = repeat.setup; i < repeat.count; ++i)
        {
            const auto id = repeat.instructions[i];
            const auto& op = program_.instruction(id);
            if (op.opcode == IrOpcode::ArrayLength)
            {
                w_.append("                    ");
                w_.reg(op.result);
                w_.append(" = static_cast<std::uint64_t>(rows.size());\n");
            }
            else
            {
                ordinary(id, 4);
            }
        }
        w_.append("                    ");
        w_.reg(loop_.condition);
        w_.append(" = true;\n");
    }

    void emitTiles(const BranchedFieldTilePlan& tile,
                   const ScalarReferenceLoopPlan::Continuation& repeat,
                   IrStructId structure)
    {
        const auto passes = fixedPasses(repeat);
        w_.append("        if (rows.size() >= 16U && owner == &");
        w_.reg(repeat.owner);
        w_.append(" && rows.size() == owner->size())\n        {\n");
        emitLaneUpdate(tile, structure);
        if (passes != 0)
        {
            w_.append("            const auto replay = [&](auto steps) noexcept\n            {\n");
            emitFieldColumns(tile);
            w_.append("            };\n            if (");
            w_.reg(program_.instruction(repeat.instructions[0]).first);
            w_.append(" == 0)\n            {\n                constexpr std::uint32_t steps = ");
            w_.number(passes);
            w_.append("U;\n                {\n");
            // Reproduce the final scalar state. Setup can leave observable
            // temporaries, so perform one rebind when there was another pass.
            if (passes > 1)
            {
                finishInnerTraversal();
                endTraversal(repeat);
                startTraversal(repeat);
                w_.append("                    ");
                w_.reg(program_.instruction(repeat.instructions[0]).first);
                w_.append(" = ");
                w_.number(passes - 1);
                w_.append(";\n");
            }
            finishInnerTraversal();
            endTraversal(repeat);
            w_.append("                }\n                replay(std::integral_constant<std::uint32_t, steps>{});\n"
                      "                goto ");
            w_.blockLabel(repeat.exit);
            w_.append(";\n            }\n");
        }
        w_.append("            for (;;)\n            {\n");
        emitStepCount(repeat);
        if (passes != 0)
        {
            w_.append("                replay(steps);\n");
        }
        else
        {
            emitFieldColumns(tile);
        }
        w_.append("                if (!more)\n                {\n                    goto ");
        w_.blockLabel(repeat.exit);
        w_.append(";\n                }\n            }\n        }\n");
    }

    // Only the old counter is loop-carried. All other definitions are
    // distinct, and setup recreates the same full, unit-stride traversal.
    [[nodiscard]] std::uint32_t fixedPasses(const ScalarReferenceLoopPlan::Continuation& repeat) const
    {
        using Op = IrOpcode;
        constexpr std::array shape{Op::Move,
                                   Op::LoadI32,
                                   Op::AddI32Checked,
                                   Op::Move,
                                   Op::LoadI32,
                                   Op::LessI32,
                                   Op::MakeReference,
                                   Op::LoadI32,
                                   Op::LoadI32,
                                   Op::Move,
                                   Op::ArrayLength};
        if (repeat.setup != 6 || repeat.count != shape.size() || w_.options_.publishManagedReferences)
        {
            return 0;
        }
        const auto op = [&](std::size_t index) -> const IrInstruction&
        {
            return program_.instruction(repeat.instructions[index]);
        };
        std::array<IrRegister, shape.size() + 3> destinations{
            repeat.owner, loop_.condition, program_.instruction(program_.block(loop_.latch).firstInstruction).result};
        for (std::size_t i = 0; i < shape.size(); ++i)
        {
            destinations[i + 3] = op(i).result;
            if (op(i).opcode != shape[i])
            {
                return 0;
            }
        }
        std::ranges::sort(destinations);
        const auto counter = op(0).first;
        const auto limit = op(4).immediate;
        if (std::ranges::adjacent_find(destinations) != destinations.end() ||
            program_.registerType(counter) != ValueType::I32 || op(1).immediate != 1 || op(2).first != counter ||
            op(2).second != op(1).result || op(3).first != op(2).result || op(3).result != counter || limit < 1 ||
            limit > std::numeric_limits<std::int32_t>::max() || op(5).first != counter ||
            op(5).second != op(4).result || op(5).result != repeat.condition || op(6).result != repeat.reference ||
            op(7).unsignedImmediate != 0 || op(8).unsignedImmediate != 1 || op(8).result != loop_.step ||
            op(9).first != op(7).result || op(9).result != loop_.index || op(10).result != loop_.limit)
        {
            return 0;
        }
        return static_cast<std::uint32_t>(limit);
    }

    static void fields(const std::bitset<BranchedFieldTilePlan::kFields>& mask, auto emit)
    {
        for (std::uint32_t i = 0; i < mask.size(); ++i)
        {
            if (mask[i])
            {
                emit(i);
            }
        }
    }

    void emitLaneUpdate(const BranchedFieldTilePlan& tile, IrStructId structure, bool narrow = false)
    {
        w_.append("            struct PackedRow\n            {\n");
        fields(tile.fields,
               [&](auto i)
               {
                   w_.append("                ");
                   w_.type(narrow ? ValueType::I16
                                  : program_.structFieldType(program_.structType(structure).fieldOffset + i).type);
                   w_.append(" f");
                   w_.number(i);
                   w_.append(";\n");
               });
        w_.append("            };\n            const auto update = [](PackedRow packed) noexcept\n            {\n");
        const auto& function = program_.function(w_.function_);
        for (std::uint32_t i = 0; i < function.registerCount; ++i)
        {
            if (tile.temporaries[i])
            {
                w_.append("                ");
                const auto reg = function.firstRegister + i;
                if (narrow && program_.registerType(reg) == ValueType::I32)
                {
                    w_.type(ValueType::I16);
                }
                else
                {
                    w_.registerType(reg);
                }
                w_.append(" ");
                w_.registerName(function.firstRegister + i);
                w_.append(";\n");
            }
        }
        // Only the lane's plain scalar temporaries are named in this captureless function.
        const auto savedFrame = w_.frameBody_;
        w_.frameBody_ = false;
        packedBody_ = true;
        const auto from = w_.output_.size();
        for (std::size_t i = 0; i < count_; ++i)
        {
            if (i != 0)
            {
                label(blocks_[i]);
                w_.append(":\n");
            }
            emitBlock(blocks_[i]);
        }
        w_.indentOutput(from, true, 1);
        packedBody_ = false;
        w_.frameBody_ = savedFrame;
        w_.append("            };\n");
    }

    void emitFixedTiles(const FixedRowTraversalPlan& plan,
                        const BranchedFieldTilePlan& tile,
                        std::uint32_t passes,
                        bool narrow)
    {
        const auto& fn = program_.function(w_.function_);
        const auto& make = program_.instruction(plan.make);
        const auto savedId = w_.instruction_;
        const auto savedRange = w_.range_;
        w_.append("inline constexpr bool kFixedRowsFit");
        w_.number(w_.function_);
        w_.append(" = ");
        w_.number(plan.extent);
        w_.append("U <= cpp_runtime::InlineArray<S");
        w_.number(program_.registerStructType(make.result));
        w_.append(">::maximumSize();\n");
        w_.append("[[maybe_unused, nodiscard]] std::int32_t fixedRowResult");
        w_.number(w_.function_);
        w_.append("(");
        for (std::uint32_t p = 0; p < fn.parameterCount; ++p)
        {
            w_.append(p == 0 ? "[[maybe_unused]] std::int32_t " : ",\n    [[maybe_unused]] std::int32_t ");
            w_.registerName(program_.parameterRegister(fn.parameterOffset + p));
        }
        w_.append(") noexcept\n{\n");
        emitLaneUpdate(tile, program_.registerStructType(make.result), narrow);
        w_.append("    std::int32_t ");
        w_.reg(plan.accumulator);
        w_.append(" = ");
        w_.emitIntegerConstant(program_.instruction(plan.initial));
        w_.append(";\n    const auto visitTile = [&]<std::size_t Lanes>(std::size_t base) noexcept\n    {\n");
        fields(tile.fields,
               [&](auto f)
               {
                   w_.append(narrow ? "        std::array<std::int16_t, Lanes> column"
                                    : "        std::array<std::int32_t, Lanes> column");
                   w_.number(f);
                   w_.append(";\n");
               });
        w_.append("        for (std::size_t lane = 0; lane < Lanes; ++lane)\n        {\n"
                  "            [[maybe_unused]] const auto ");
        w_.reg(plan.index);
        w_.append(" = static_cast<std::int32_t>(base + lane);\n");
        for (auto id = plan.mapBegin; id != plan.make; id = program_.instruction(id).next)
        {
            const auto& op = program_.instruction(id);
            fixedTemporary(op.result);
            if (op.opcode == IrOpcode::RemainderI32Checked)
            {
                // The map proof established a positive literal divisor of the same width.
                w_.append("            ");
                w_.reg(op.result);
                w_.append(" = ");
                w_.reg(op.first);
                w_.append(" % ");
                w_.reg(op.second);
                w_.append(";\n");
            }
            else
            {
                ordinary(id, 2);
            }
        }
        fields(tile.fields,
               [&](auto f)
               {
                   w_.append("            column");
                   w_.number(f);
                   w_.append("[lane] = ");
                   if (narrow)
                   {
                       w_.append("static_cast<std::int16_t>(");
                   }
                   w_.reg(program_.callArgument(make.argumentOffset + f));
                   if (narrow)
                   {
                       w_.append(")");
                   }
                   w_.append(";\n");
               });
        w_.append("        }\n        for (std::uint32_t step = 0; step < ");
        w_.number(passes);
        w_.append("U; ++step)\n        {\n            for (std::size_t lane = 0; lane < Lanes; ++lane)\n"
                  "            {\n                const auto next = update(PackedRow{\n                    ");
        fields(tile.fields,
               [&](auto f)
               {
                   if (f != 0)
                   {
                       w_.append(f % 4 == 0 ? ",\n                    " : ", ");
                   }
                   w_.append("column");
                   w_.number(f);
                   w_.append("[lane]");
               });
        w_.append("});\n");
        fields(tile.dirty,
               [&](auto f)
               {
                   w_.append("                column");
                   w_.number(f);
                   w_.append("[lane] = next.f");
                   w_.number(f);
                   w_.append(";\n");
               });
        w_.append("            }\n        }\n        for (std::size_t lane = 0; lane < Lanes; ++lane)\n        {\n");
        for (auto id = plan.foldBegin; id != plan.foldEnd; id = program_.instruction(id).next)
        {
            const auto& op = program_.instruction(id);
            if (op.result != plan.accumulator)
            {
                fixedTemporary(op.result);
            }
            if (op.opcode == IrOpcode::LoadStructField)
            {
                w_.append("            ");
                w_.reg(op.result);
                w_.append(" = column");
                w_.number(op.fieldIndex);
                w_.append("[lane];\n");
            }
            else
            {
                ordinary(id, 2);
            }
        }
        constexpr std::uint32_t lanes = 16;
        const auto full = plan.extent - plan.extent % lanes;
        w_.append("        }\n    };\n");
        if (full != 0)
        {
            w_.append("    for (std::size_t base = 0; base < ");
            w_.number(full);
            w_.append("U; base += 16U)\n    {\n        visitTile.template operator()<16U>(base);\n    }\n");
        }
        if (plan.extent != full)
        {
            w_.append("    visitTile.template operator()<");
            w_.number(plan.extent - full);
            w_.append("U>(");
            w_.number(full);
            w_.append("U);\n");
        }
        w_.append("    return ");
        w_.reg(plan.accumulator);
        w_.append(";\n}\n");
        w_.instruction_ = savedId;
        w_.range_ = savedRange;
    }

    void fixedTemporary(IrRegister reg)
    {
        w_.append("            [[maybe_unused]] std::int32_t ");
        w_.reg(reg);
        w_.append(";\n");
    }

    void finishInnerTraversal()
    {
        w_.append("                    ");
        const auto next = program_.instruction(program_.block(loop_.latch).firstInstruction).result;
        w_.reg(next);
        w_.append(" = ");
        w_.reg(loop_.limit);
        w_.append(";\n                    ");
        w_.reg(loop_.index);
        w_.append(" = ");
        w_.reg(next);
        w_.append(";\n                    ");
        w_.reg(loop_.condition);
        w_.append(" = false;\n");
    }

    void emitStepCount(const ScalarReferenceLoopPlan::Continuation& repeat)
    {
        // Replay unknown step counts in bounded chunks.
        w_.append("                unsigned steps = 0;\n"
                  "                bool more;\n"
                  "                do\n                {\n                    ++steps;\n");
        finishInnerTraversal();
        endTraversal(repeat);
        // Store the outer decision before setup can overwrite its register.
        w_.append("                    more = ");
        w_.reg(repeat.condition);
        w_.append(
            ";\n                    if (!more)\n                    {\n                        break;\n                    }\n");
        startTraversal(repeat);
        w_.append("                } while (steps < 128U);\n");
    }

    void emitFieldColumns(const BranchedFieldTilePlan& tile)
    {
        // The fixed lane count enables vectorization. Inactive tail lanes
        // have initialized scalar values and never read or write an array row.
        w_.append("                for (std::size_t base = 0; base < rows.size();)\n                {\n"
                  "                    const auto count = std::min<std::size_t>(16U, rows.size() - base);\n");
        fields(tile.fields,
               [&](auto i)
               {
                   w_.append("                    std::array<decltype(PackedRow::f");
                   w_.number(i);
                   w_.append("), 16> column");
                   w_.number(i);
                   w_.append("{};\n");
               });
        w_.append("                    for (std::size_t lane = 0; lane < count; ++lane)\n                    {\n");
        fields(tile.fields,
               [&](auto i)
               {
                   w_.append("                        column");
                   w_.number(i);
                   w_.append("[lane] = rows[base + lane].template provenInitializedField<");
                   w_.number(i);
                   w_.append("U>();\n");
               });
        w_.append("                    }\n                    for (std::uint32_t step = 0; step < steps; ++step)\n"
                  "                    {\n                        for (std::size_t lane = 0; lane < 16U; ++lane)\n"
                  "                        {\n                            PackedRow packed;\n");
        fields(tile.fields,
               [&](auto i)
               {
                   w_.append("                            packed.f");
                   w_.number(i);
                   w_.append(" = column");
                   w_.number(i);
                   w_.append("[lane];\n");
               });
        w_.append("                            packed = update(packed);\n");
        fields(tile.dirty,
               [&](auto i)
               {
                   w_.append("                            column");
                   w_.number(i);
                   w_.append("[lane] = packed.f");
                   w_.number(i);
                   w_.append(";\n");
               });
        w_.append("                        }\n                    }\n"
                  "                    for (std::size_t lane = 0; lane < count; ++lane)\n                    {\n");
        fields(tile.dirty,
               [&](auto i)
               {
                   w_.append("                        rows[base + lane].template provenInitializedField<");
                   w_.number(i);
                   w_.append("U>() = column");
                   w_.number(i);
                   w_.append("[lane];\n");
               });
        w_.append("                    }\n                    base += count;\n                }\n");
    }

    void emitBlock(IrBlockId block)
    {
        std::uint32_t field = 0;
        auto fieldDefinition = kInvalidIrInstructionId;
        bool ended = false;
        for (auto id = program_.block(block).firstInstruction; id != kInvalidIrInstructionId;
             id = program_.instruction(id).next)
        {
            const auto& op = program_.instruction(id);
            w_.instruction_ = id;
            w_.range_ = op.range;
            if (id == start_)
            {
                continue;
            }
            switch (op.opcode)
            {
            case IrOpcode::ReferenceStructField:
                field = op.fieldIndex;
                fieldDefinition = id;
                break;
            case IrOpcode::LoadReference:
            case IrOpcode::LoadReferenceFieldPath:
                w_.append("            ");
                w_.reg(op.result);
                w_.append(" = ");
                member(op.opcode == IrOpcode::LoadReference ? field
                                                            : program_.fieldPathStep(op.argumentOffset).fieldIndex);
                w_.append(";\n");
                break;
            case IrOpcode::StoreReference:
                w_.append("            ");
                member(field);
                w_.append(" = ");
                w_.reg(op.second);
                w_.append(";\n");
                break;
            case IrOpcode::EndValueLifetime:
                ended = op.first == row_;
                // A uniquely defined local starts empty. Every path from that
                // definition ends it before exiting the region, or fails the
                // invocation. This fast path never constructs the descriptor.
                // A reused or incoming register still needs the original reset.
                if (w_.staticReferences_.uniqueDefinition(op.first) != (ended ? start_ : fieldDefinition))
                {
                    w_.append("            cpp_runtime::endValueLifetime(");
                    w_.reg(op.first);
                    w_.append(");\n");
                }
                break;
            case IrOpcode::JumpIfFalse:
                w_.append("            if (!");
                w_.reg(op.first);
                w_.append(")\n            {\n                goto ");
                label(op.target);
                w_.append(";\n            }\n");
                break;
            case IrOpcode::Jump:
                if (ended && packedBody_)
                {
                    w_.append("            return packed;\n");
                    break;
                }
                w_.append("            goto ");
                if (ended && loop_.body == kInvalidIrBlockId)
                {
                    w_.blockLabel(op.target);
                }
                else
                {
                    label(op.target);
                }
                w_.append(";\n");
                break;
            default:
                ordinary(id, 2);
                break;
            }
        }
    }
};

}
