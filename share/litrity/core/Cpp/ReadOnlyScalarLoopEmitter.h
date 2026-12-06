#pragma once

#include "Cpp/ReadOnlyScalarLoopPlan.h"
#include "Cpp/ScalarReferenceLoopEmitter.h"

#include <cstdint>
#include <string_view>

namespace litrity::cpp_detail
{

template <typename Writer> class ReadOnlyScalarLoopEmitter
{
public:
    explicit ReadOnlyScalarLoopEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    void emit(IrBlockId body)
    {
        if (const auto* outer = writer_.readOnlyScalarLoops_.byteArray(body);
            outer != nullptr && !writer_.usesStringAppendCursor() && !writer_.stringProjections_.cachesValidity() &&
            !writer_.readOnlyCalls_.enabled() && !writer_.readOnlyGlobalContinuation_)
        {
            emitByteArray(*outer);
        }
        const auto* loop = writer_.readOnlyScalarLoops_.body(body);
        if (loop == nullptr || loop->byteSnapshot != kInvalidIrInstructionId)
        {
            return;
        }
        if (loop->stringLength != kInvalidIrInstructionId)
        {
            if (writer_.stringProjections_.region(loop->load) != nullptr &&
                !writer_.stringProjections_.cachesValidity() && !writer_.readOnlyCalls_.enabled() &&
                !writer_.readOnlyGlobalContinuation_ && !writer_.usesStringAppendCursor())
            {
                emitStringLengths(*loop);
            }
            return;
        }
        const auto& program = writer_.program_;
        const auto& load = program.instruction(loop->load);
        const bool fixed = program.registerType(load.first) == ValueType::FixedArray;
        const auto snapshotOwner = fixed ? writer_.scalarAggregates_.snapshotSource(load.first) : kInvalidIrRegister;
        const auto owner = snapshotOwner == kInvalidIrRegister ? load.first : snapshotOwner;
        const bool boundedExtent = writer_.readOnlyGlobalContinuation_ &&
                                   writer_.readOnlyGlobals_.boundedExtent(load.first, loop->limit, loop->header);
        writer_.append("    if constexpr (!Metered)\n    {\n");
        writer_.append(writer_.readOnlyGlobals_.borrowed(load.first)
                           ? "        // Guarded readonly scalar loop: closed global owner, original bounds and End.\n"
                           : "        // Guarded readonly scalar loop: retain the original snapshot and fallback.\n");
        writer_.append("        if (");
        writer_.reg(loop->index);
        writer_.append(" < ");
        writer_.reg(loop->limit);
        writer_.append(" && ");
        writer_.reg(loop->step);
        writer_.append(" == 1U)\n        {\n");
        if (fixed)
        {
            // Fixed elements are individual objects in byte storage, not a T
            // array. Reuse the validated per-slot accessor without a T* span.
            // Failed full initialization keeps the original prefix/failure order.
            writer_.append(
                "            using ReadAccess = cpp_runtime::ArrayAlgorithmAccess<std::remove_cvref_t<decltype(");
            writer_.reg(owner);
            writer_.append(")>>;\n            if (ReadAccess::validate(");
            writer_.reg(owner);
            writer_.append(") && std::cmp_less_equal(");
            writer_.reg(loop->limit);
            writer_.append(", ");
            writer_.reg(owner);
            writer_.append(".size()))\n            {\n");
        }
        else if (writer_.readOnlyGlobals_.borrowed(load.first))
        {
            // The closed global proof supplies lifetime and no mutation. get()
            // itself does not require the current/owning domain to be valid or
            // equal; retain the original fatal End. A dominating length can
            // prove the extent; otherwise retain the original runtime guard.
            writer_.append(
                "            using ReadAccess = cpp_runtime::ArrayAlgorithmAccess<std::remove_cvref_t<decltype(");
            writer_.reg(load.first);
            writer_.append(")>>;\n            const auto readElements = ");
            if (!boundedExtent)
            {
                writer_.reg(load.first);
                writer_.append(".size() == 0\n                ? decltype(ReadAccess::contiguous(");
                writer_.reg(load.first);
                writer_.append(")){}\n                : ");
            }
            writer_.append("ReadAccess::contiguous(");
            writer_.reg(load.first);
            writer_.append(");\n");
        }
        else
        {
            writer_.append("            const auto readElements = ");
            writer_.reg(load.first);
            writer_.append(".guardedReadElements(state.memory);\n");
        }
        if (!fixed)
        {
            if (boundedExtent)
            {
                writer_.append("            // The original same-global length dominates this immutable loop.\n");
                writer_.append("            {\n");
            }
            else
            {
                writer_.append("            if (std::cmp_less_equal(");
                writer_.reg(loop->limit);
                writer_.append(", readElements.size()))\n            {\n");
            }
            writer_.append("                const auto* const readData = readElements.data();\n");
        }
        writer_.append("                const auto readLimit = static_cast<std::size_t>(");
        writer_.reg(loop->limit);
        writer_.append(");\n");
        const bool reduction = loop->reduction != kInvalidIrInstructionId;
        if (reduction)
        {
            const auto& add = program.instruction(loop->reduction);
            const auto& assign = program.instruction(add.next);
            writer_.append(
                "                // One unsigned recurrence; publish the original scalar liveouts after the loop.\n");
            writer_.append("                using ReadValue = std::remove_cvref_t<decltype(");
            writer_.reg(assign.result);
            writer_.append(")>;\n                using ReadUnsigned = std::make_unsigned_t<ReadValue>;\n");
            writer_.append("                using ReadArithmetic = std::common_type_t<ReadUnsigned, unsigned int>;\n");
            writer_.append("                ReadUnsigned readSum = static_cast<ReadUnsigned>(");
            writer_.reg(assign.result);
            writer_.append(");\n");
        }
        writer_.append("                for (auto readIndex = static_cast<std::size_t>(");
        writer_.reg(loop->index);
        writer_.append("); readIndex < readLimit; ++readIndex)\n                {\n                    ");
        writer_.reg(load.result);
        if (fixed)
        {
            writer_.append(" = ReadAccess::element(");
            writer_.reg(owner);
            writer_.append(", readIndex);\n");
        }
        else
        {
            writer_.append(" = readData[readIndex].value;\n");
        }
        if (reduction)
        {
            writer_.append(
                "                    readSum = static_cast<ReadUnsigned>(static_cast<ReadArithmetic>(readSum) +\n");
            writer_.append("                                                       static_cast<ReadArithmetic>(");
            writer_.reg(load.result);
            writer_.append("));\n                }\n");
            const auto& add = program.instruction(loop->reduction);
            touch(loop->reduction);
            writer_.append("                ");
            writer_.reg(add.result);
            writer_.append(" = static_cast<ReadValue>(readSum);\n");
            scalar(add.next, 3);
            const auto latch = program.block(loop->latch).firstInstruction;
            touch(latch);
            writer_.append("                ");
            writer_.reg(program.instruction(latch).result);
            writer_.append(" = ");
            writer_.reg(loop->limit);
            writer_.append(";\n");
            scalar(program.instruction(latch).next, 3);
        }
        else
        {
            for (auto id = load.next; id != program.block(body).lastInstruction; id = program.instruction(id).next)
            {
                scalar(id);
            }
            for (auto id = program.block(loop->latch).firstInstruction;
                 id != program.block(loop->latch).lastInstruction;
                 id = program.instruction(id).next)
            {
                scalar(id);
            }
            writer_.append("                }\n");
        }
        // Both liveout index/latch registers retain their original final values.
        // The proved or guarded size_t extent keeps every real Element in bounds.
        // Unit-stride indexing exposes the reduction to standard automatic vectorization.
        writer_.append("                ");
        writer_.reg(loop->condition);
        writer_.append(" = false;\n                goto ");
        writer_.blockLabel(loop->exit);
        writer_.append(";\n            }\n        }\n    }\n");
    }

    void emitByteSnapshot(IrInstructionId id)
    {
        const auto* loop = writer_.readOnlyScalarLoops_.byteEntry(id);
        if (loop == nullptr)
        {
            return;
        }
        const auto& program = writer_.program_;
        const auto& make = program.instruction(loop->byteSnapshot);
        const auto savedRange = writer_.range_;
        writer_.append("    if constexpr (!Metered)\n    {\n");
        const bool fromElement = loop->byteElement != kInvalidIrInstructionId;
        if (fromElement)
        {
            const auto& element = program.instruction(id);
            writer_.append("        // Guarded readonly scalar loop: borrow bytes from the private array element.\n"
                           "        const auto byteElement = ");
            writer_.reg(element.first);
            writer_.append(".element(");
            writer_.reg(element.second);
            writer_.append(");\n        if (byteElement && state.memory.exclusivelyValid() && ");
            writer_.reg(element.first);
            writer_.append(".ownsStorage(state.memory) &&\n"
                           "            (*byteElement)->ownsStorage(state.memory) && "
                           "(*byteElement)->hasCloneCapacity(3U))\n"
                           "        {\n");
        }
        else
        {
            writer_.append("        // Guarded readonly scalar loop: borrow bytes from the unchanged string owner.\n"
                           "        if (");
            writer_.reg(make.first);
            writer_.append(".hasCloneCapacity(2U) && state.memory.exclusivelyValid())\n        {\n");
        }
        emitByteBody(*loop, fromElement ? "(*byteElement)->view()" : "");
        writer_.append("            borrowedByteCleanup = true;\n            goto ");
        writer_.blockLabel(loop->exit);
        writer_.append(";\n        }\n    }\n");
        writer_.instruction_ = id;
        writer_.range_ = savedRange;
    }

private:
    using Loop = ReadOnlyScalarLoopPlan::Loop;

    // A rejected element resumes the original body at its current index. Every
    // completed prefix step publishes the original scalar and latch liveouts.
    void emitStringLengths(const Loop& loop)
    {
        const auto& program = writer_.program_;
        const auto& load = program.instruction(loop.load);
        const auto& length = program.instruction(loop.stringLength);
        const auto& narrow = program.instruction(length.next);
        const auto& add = program.instruction(loop.reduction);
        const auto& move = program.instruction(add.next);
        const auto& advance = program.instruction(program.block(loop.latch).firstInstruction);
        writer_.append("    if constexpr (!Metered)\n    {\n");
        writer_.append("        // A retained string array permits one exclusive, effect-free length traversal.\n");
        writer_.append("        const auto strings = ");
        writer_.reg(load.first);
        writer_.append(".guardedReadElements(state.memory);\n        if (");
        writer_.reg(loop.step);
        writer_.append(" == 1U && ");
        writer_.reg(loop.limit);
        writer_.append(" <= strings.size())\n        {\n            while (");
        writer_.reg(loop.index);
        writer_.append(" < ");
        writer_.reg(loop.limit);
        writer_.append(")\n            {\n                const auto& item = strings.data()[");
        writer_.reg(loop.index);
        writer_.append(
            "].value;\n                if (!item.ownsStorage(state.memory) || !item.hasCloneCapacity(2U))\n                {\n                    break;\n                }\n");
        writer_.append("                const auto bytes = static_cast<std::uint64_t>(item.view().size());\n");
        writer_.append("                const auto converted = cpp_runtime::convert<std::remove_cvref_t<decltype(");
        writer_.reg(narrow.result);
        writer_.append(
            ")>>(bytes);\n                if (!converted)\n                {\n                    break;\n                }\n                ");
        writer_.reg(length.result);
        writer_.append(" = bytes;\n                ");
        writer_.reg(narrow.result);
        writer_.append(" = *converted;\n                ");
        writer_.reg(add.result);
        writer_.append(" = runtime::wrappingAdd(");
        writer_.reg(move.result);
        writer_.append(", ");
        writer_.reg(narrow.result);
        writer_.append(");\n                ");
        writer_.reg(move.result);
        writer_.append(" = ");
        writer_.reg(add.result);
        writer_.append(";\n                ");
        writer_.reg(advance.result);
        writer_.append(" = ++");
        writer_.reg(loop.index);
        writer_.append(";\n            }\n            if (");
        writer_.reg(loop.index);
        writer_.append(" == ");
        writer_.reg(loop.limit);
        writer_.append(")\n            {\n                ");
        writer_.reg(loop.condition);
        writer_.append(" = false;\n                goto ");
        writer_.blockLabel(loop.exit);
        writer_.append(";\n            }\n        }\n    }\n");
    }

    void emitByteArray(const Loop& loop)
    {
        const auto& program = writer_.program_;
        const auto& compare = program.instruction(program.block(loop.arrayHeader).firstInstruction);
        const auto& branch = program.instruction(compare.next);
        const auto body = program.instruction(branch.next).target;
        const auto& element = program.instruction(loop.byteElement);
        const auto latch = program.instruction(program.instruction(loop.byteCleanup).next).target;
        const auto add = program.block(latch).firstInstruction;
        const auto savedInstruction = writer_.instruction_;
        const auto savedRange = writer_.range_;
        writer_.append("    if constexpr (!Metered)\n    {\n"
                       "        // Check the unchanged field array once for this nested byte loop.\n"
                       "        if (state.memory.exclusivelyValid() && ");
        writer_.reg(element.first);
        writer_.append(".ownsStorage(state.memory) && ");
        writer_.reg(program.instruction(add).second);
        writer_.append(" == 1U &&\n            std::cmp_less_equal(");
        writer_.reg(compare.second);
        writer_.append(", ");
        writer_.reg(element.first);
        writer_.append(".size()))\n        {\n            while (");
        writer_.reg(compare.first);
        writer_.append(" < ");
        writer_.reg(compare.second);
        writer_.append(")\n            {\n                using FieldAccess = "
                       "cpp_runtime::ArrayAlgorithmAccess<std::remove_cvref_t<decltype(");
        writer_.reg(element.first);
        writer_.append(")>>;\n                const auto& field = FieldAccess::element(std::as_const(");
        writer_.reg(element.first);
        writer_.append("), static_cast<std::size_t>(");
        writer_.reg(compare.first);
        writer_.append("));\n                if (!field.ownsStorage(state.memory) || !field.hasCloneCapacity(3U))\n"
                       "                {\n                    ");
        writer_.reg(compare.result);
        writer_.append(" = true;\n                    goto ");
        writer_.blockLabel(body);
        writer_.append(";\n                }\n");
        const auto first = writer_.output_.size();
        emitByteBody(loop, "field.view()");
        writer_.indentOutput(first);
        scalar(add, 3);
        scalar(program.instruction(add).next, 3);
        writer_.append("            }\n            ");
        writer_.reg(compare.result);
        writer_.append(" = false;\n            goto ");
        writer_.blockLabel(branch.target);
        writer_.append(";\n        }\n    }\n");
        writer_.instruction_ = savedInstruction;
        writer_.range_ = savedRange;
    }

    void emitByteBody(const Loop& loop, std::string_view fieldView)
    {
        const auto& program = writer_.program_;
        const auto& make = program.instruction(loop.byteSnapshot);
        const auto& move = program.instruction(make.next);
        const auto& load = program.instruction(loop.load);
        if (!fieldView.empty())
        {
            for (auto op = program.instruction(loop.byteElement).next; op != loop.byteSnapshot;
                 op = program.instruction(op).next)
            {
                scalar(op, 2);
            }
        }
        auto current = move.next;
        for (unsigned i = 0; i < 3; ++i)
        {
            scalar(current, 2);
            current = program.instruction(current).next;
        }
        writer_.append("            const auto readBytes = ");
        if (!fieldView.empty())
        {
            writer_.append(fieldView);
        }
        else
        {
            writer_.reg(make.first);
            writer_.append(".view()");
        }
        writer_.append(";\n            ");
        writer_.reg(loop.limit);
        writer_.append(" = static_cast<std::uint64_t>(readBytes.size());\n            while (");
        writer_.reg(loop.index);
        writer_.append(" < ");
        writer_.reg(loop.limit);
        writer_.append(")\n            {\n                ");
        writer_.reg(load.result);
        writer_.append(" = static_cast<std::uint8_t>(readBytes[static_cast<std::size_t>(");
        writer_.reg(loop.index);
        writer_.append(")]);\n");
        for (auto op = load.next; op != program.block(loop.body).lastInstruction; op = program.instruction(op).next)
        {
            scalar(op, 3);
        }
        for (auto op = program.block(loop.latch).firstInstruction; op != program.block(loop.latch).lastInstruction;
             op = program.instruction(op).next)
        {
            scalar(op, 3);
        }
        writer_.append("            }\n            ");
        writer_.reg(loop.condition);
        writer_.append(" = false;\n");
        if (!fieldView.empty())
        {
            // Replay the total scalar suffix. All three owning slots stayed
            // empty, and no operation since the exclusive guard can call out.
            const auto firstEnd = program.block(loop.exit).firstInstruction;
            const auto secondEnd = program.instruction(firstEnd).next;
            for (auto op = program.instruction(secondEnd).next; op != loop.byteCleanup;
                 op = program.instruction(op).next)
            {
                scalar(op, 2);
            }
        }
    }

    void touch(IrInstructionId id)
    {
        writer_.instruction_ = id;
        const auto& value = writer_.program_.instruction(id);
        writer_.range_ = value.range;
        ScalarReferenceLoopEmitter<Writer>(writer_).invalidate(value);
    }

    void scalar(IrInstructionId id, std::uint32_t indentation = 4)
    {
        touch(id);
        const auto& value = writer_.program_.instruction(id);
        const auto first = writer_.output_.size();
        writer_.emitInstruction(value);
        writer_.indentOutput(first, true, indentation);
    }

    Writer& writer_;
};

}
