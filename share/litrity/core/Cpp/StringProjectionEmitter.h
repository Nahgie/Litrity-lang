#pragma once

#include <cstdint>
#include "Cpp/ScalarReferenceLoopEmitter.h"
#include "Cpp/StringProjectionPlan.h"

namespace litrity::cpp_detail
{

template <typename Writer> class StringProjectionEmitter
{
public:
    StringProjectionEmitter(Writer& writer, IrBlockId block) noexcept
        : writer_(writer)
        , block_(block)
    {
    }

    [[nodiscard]] IrInstructionId emit()
    {
        const auto* region = writer_.stringProjections_.region(writer_.instruction_);
        if (region == nullptr)
        {
            const auto& instruction = writer_.program_.instruction(writer_.instruction_);
            if (instruction.opcode == IrOpcode::LoadString && instruction.next != kInvalidIrInstructionId)
            {
                return emitAppendAssignment(instruction.next, &instruction);
            }
            if (instruction.opcode == IrOpcode::ConcatString || instruction.opcode == IrOpcode::ConcatStrings)
            {
                return emitAppendAssignment(writer_.instruction_, nullptr);
            }
            return kInvalidIrInstructionId;
        }
        if (region->local)
        {
            return emitLocal(*region);
        }
        const auto& program = writer_.program_;
        const auto& load = program.instruction(region->instructions[0]);
        const auto& length = program.instruction(region->instructions[2]);
        auto last = region->instructions[2];
        std::uint32_t ends = 0;
        while (ends != 2)
        {
            last = program.instruction(last).next;
            ends += last == region->valueEnd || last == region->viewEnd;
        }
        writer_.range_ = load.range;
        writer_.append("    {\n        // Borrow an adjacent byte-length projection; keep owner and original Ends.\n");
        writer_.append("        const auto projectedString = ");
        writer_.reg(load.first);
        writer_.append(".element(");
        writer_.reg(load.second);
        writer_.append(");\n        if (!projectedString)\n        {\n            return ");
        writer_.failure("projectedString.error()");
        writer_.append(
            ";\n        }\n        const bool projectionBorrowed = (*projectedString)->hasCloneCapacity(2U);\n");
        writer_.append("        if (projectionBorrowed)\n        {\n            ");
        writer_.reg(length.result);
        writer_.append(
            " = static_cast<std::uint64_t>((*projectedString)->view().size());\n        }\n        else\n        {\n");
        // Saturation preserves the original two clone attempts and their distinct failures.
        for (const auto id : region->instructions)
        {
            writer_.instruction_ = id;
            const auto begin = writer_.output_.size();
            const auto& instruction = program.instruction(id);
            ScalarReferenceLoopEmitter<Writer>(writer_).invalidate(instruction);
            writer_.emitInstruction(instruction);
            writer_.indentOutput(begin, true, 2);
        }
        writer_.append("        }\n");
        bool firstEnd = true;
        for (auto id = program.instruction(region->instructions[2]).next;; id = program.instruction(id).next)
        {
            writer_.instruction_ = id;
            const auto& instruction = program.instruction(id);
            const auto begin = writer_.output_.size();
            ScalarReferenceLoopEmitter<Writer>(writer_).invalidate(instruction);
            if (instruction.opcode == IrOpcode::EndValueLifetime)
            {
                writer_.range_ = instruction.range;
                // Successful borrowing leaves both private scratch owners empty.
                // The original Ends reset them after every successful fallback.
                writer_.append("    if (!projectionBorrowed)\n    {\n");
                const auto cleanup = writer_.output_.size();
                writer_.emitEndLifetimeState(instruction.first);
                writer_.indentOutput(cleanup);
                writer_.append("    }\n");
                if (firstEnd)
                {
                    writer_.append(
                        "    // Only the exclusive first-End observation spans this effect-free interval.\n");
                    writer_.append("    const auto projectionValidity = state.memory.classifyValidity();\n");
                    writer_.append("    if (projectionValidity == cpp_runtime::MemoryDomain::Validity::Invalid)\n");
                }
                else
                {
                    writer_.append(
                        "    if ((!projectionBorrowed ||\n"
                        "         projectionValidity != cpp_runtime::MemoryDomain::Validity::ExclusiveValid) &&\n");
                    writer_.append("        !state.memory.valid())\n");
                }
                writer_.append("    {\n        return ");
                writer_.failure("DiagnosticCode::InternalFailure");
                writer_.append(";\n    }\n");
                firstEnd = false;
            }
            else
            {
                writer_.emitInstruction(instruction);
            }
            writer_.indentOutput(begin);
            if (id == last)
            {
                break;
            }
        }
        writer_.append("    }\n");
        return last;
    }

private:
    [[nodiscard]] IrInstructionId emitAppendAssignment(IrInstructionId concatId, const IrInstruction* literal)
    {
        const auto& program = writer_.program_;
        if (writer_.readOnlyCalls_.enabled())
        {
            return kInvalidIrInstructionId;
        }
        const auto selected = StringProjectionPlan::appendAssignment(program, concatId, literal);
        if (!selected)
        {
            return kInvalidIrInstructionId;
        }
        const auto [left, right, endId] = *selected;
        const auto& concat = program.instruction(concatId);
        const auto& move = program.instruction(concat.next);
        const auto& end = program.instruction(endId);
        const bool cached = literal != nullptr && writer_.usesStringAppendCursor() &&
                            writer_.stringProjections_.appendOwner() == left &&
                            writer_.stringProjections_.preservesAppend(block_);
        std::size_t fallback = 0;
        if (literal != nullptr)
        {
            writer_.range_ = literal->range;
            writer_.append("    if (constexpr auto appendBytes = ");
            writer_.stringViewLiteral(program.stringConstant(literal->stringConstant));
            writer_.append(";\n        Metered || !");
            if (cached)
            {
                writer_.append(
                    "appendCursor.write(\n            std::span<const char, appendBytes.size()>{appendBytes}, ");
            }
            else
            {
                writer_.reg(left);
                writer_.append(
                    ".tryAppendFreshLiteral(\n            state.memory, std::span<const char, appendBytes.size()>{appendBytes}, ");
            }
            writer_.reg(right);
            writer_.append(", ");
            writer_.reg(concat.result);
            writer_.append("))\n    {\n");
            fallback = writer_.output_.size();
            if (cached)
            {
                writer_.append("    appendCursor.publish();\n");
            }
            writer_.append("    ");
            writer_.reg(right);
            writer_.append(" = cpp_runtime::String::literal(appendBytes);\n");
            writer_.instruction_ = concatId;
        }
        writer_.append("    if (!");
        writer_.reg(concat.result);
        writer_.append(".view().empty() || !");
        writer_.reg(left);
        writer_.append(".tryAppendInPlace(state.memory, ");
        writer_.reg(right);
        writer_.append(
            "))\n    {\n        const auto status = cpp_runtime::completeStringAppend(\n            state.memory, ");
        writer_.reg(left);
        writer_.append(", ");
        writer_.reg(right);
        writer_.append(", ");
        writer_.reg(concat.result);
        writer_.append(");\n        if (!status)\n        {\n");
        if (concat.range.beginOffset != move.range.beginOffset || concat.range.endOffset != move.range.endOffset ||
            concat.range.sourceId != move.range.sourceId)
        {
            writer_.range_ = move.range;
            writer_.append("            if (status.error().atAssignment)\n            {\n                return ");
            writer_.failure("status.error().code");
            writer_.append(";\n            }\n");
        }
        writer_.range_ = concat.range;
        writer_.append("            return ");
        writer_.failure("status.error().code");
        writer_.append(";\n        }\n    }\n");
        if (literal != nullptr)
        {
            writer_.instruction_ = move.next;
            writer_.emitInstruction(end);
            writer_.instruction_ = end.next;
            writer_.emitInstruction(program.instruction(end.next));
            if (cached)
            {
                writer_.append(
                    "    if constexpr (!Metered)\n    {\n        appendCursor.acquire(state.memory);\n    }\n");
            }
            writer_.indentOutput(fallback);
            writer_.append("    }\n");
            return end.next;
        }
        return concat.next;
    }

    [[nodiscard]] IrInstructionId emitLocal(const StringProjectionPlan::Region& region)
    {
        const auto& program = writer_.program_;
        const auto& view = program.instruction(region.instructions[0]);
        writer_.range_ = view.range;
        writer_.append("    {\n        // Borrow a local string projection; retain saturation and the original End.\n");
        if (region.cacheValidity)
        {
            writer_.append("        if (!projectionBorrowed");
            writer_.number(region.cacheSlot);
            writer_.append(")\n        {\n");
        }
        const auto guard = writer_.output_.size();
        writer_.append("        if (!");
        writer_.reg(view.first);
        const bool borrowedParameter = view.first == writer_.stringProjections_.borrowedParameter();
        writer_.append(borrowedParameter ? ".hasCloneCapacity(2U))\n        {\n"
                                         : ".hasCloneCapacity(1U))\n        {\n");
        // Include the parameter's unmaterialized retain at the original view site.
        writer_.append("            return ");
        writer_.failure("DiagnosticCode::ResourceLimitExceeded");
        writer_.append(";\n");
        writer_.append("        }\n");
        if (region.cacheValidity)
        {
            writer_.append("        projectionBytes");
            writer_.number(region.cacheSlot);
            writer_.append(" = ");
            writer_.reg(view.first);
            writer_.append(".view();\n        projectionBorrowed");
            writer_.number(region.cacheSlot);
            writer_.append(" = true;\n");
            writer_.indentOutput(guard);
            writer_.append("        }\n");
        }
        for (auto id = view.next;; id = program.instruction(id).next)
        {
            writer_.instruction_ = id;
            auto instruction = program.instruction(id);
            const auto begin = writer_.output_.size();
            ScalarReferenceLoopEmitter<Writer>(writer_).invalidate(instruction);
            if (id == region.instructions[2])
            {
                // The owner supplies the bytes. Keep the original view's unit below.
                instruction.first = view.first;
            }
            if (id == region.instructions[2] && view.opcode == IrOpcode::MakeStringCodepointsView)
            {
                writer_.range_ = instruction.range;
                writer_.append("    ");
                writer_.reg(instruction.result);
                writer_.append(" = unicode::countUtf8Scalars(");
                if (region.cacheValidity)
                {
                    writer_.append("projectionBytes");
                    writer_.number(region.cacheSlot);
                }
                else
                {
                    writer_.reg(view.first);
                    writer_.append(".view()");
                }
                writer_.append(");\n");
            }
            else if (id == region.instructions[2] && region.cacheValidity)
            {
                writer_.range_ = instruction.range;
                if (instruction.opcode == IrOpcode::StringViewLength)
                {
                    writer_.append("    ");
                    writer_.reg(instruction.result);
                    writer_.append(" = static_cast<std::uint64_t>(projectionBytes");
                    writer_.number(region.cacheSlot);
                    writer_.append(".size());\n");
                }
                else
                {
                    writer_.append("    {\n        auto value = cpp_runtime::stringIndex<false>(projectionBytes");
                    writer_.number(region.cacheSlot);
                    writer_.append(", ");
                    writer_.reg(instruction.second);
                    writer_.append(")");
                    writer_.finishValue(instruction.result);
                }
            }
            else if (id == region.viewEnd)
            {
                writer_.range_ = instruction.range;
                // The private view has no other definitions or observations;
                // borrowing never constructs it, including saturation failure.
                // Keep the original End validity boundary without empty cleanup.
                writer_.append(
                    region.cacheValidity
                        ? "    if (!projectionExclusiveValid && !state.memory.valid())\n    {\n        return "
                        : "    if (!state.memory.valid())\n    {\n        return ");
                writer_.failure("DiagnosticCode::InternalFailure");
                writer_.append(";\n    }\n");
            }
            else
            {
                writer_.emitInstruction(instruction);
            }
            writer_.indentOutput(begin);
            if (id == region.viewEnd)
            {
                break;
            }
        }
        writer_.append("    }\n");
        return region.viewEnd;
    }

    Writer& writer_;
    IrBlockId block_;
};

}
