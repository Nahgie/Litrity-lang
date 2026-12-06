#pragma once

#include "Cpp/ScalarAppendLoopPlan.h"
#include "Cpp/ScalarReferenceLoopEmitter.h"

#include <cstdint>

namespace litrity::cpp_detail
{

template <typename Writer> class ScalarAppendLoopEmitter
{
public:
    explicit ScalarAppendLoopEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    void emit(IrBlockId body)
    {
        if (const auto* loop = writer_.scalarAppendLoops_.integerStringBody(body))
        {
            if (!writer_.usesStringAppendCursor() && !writer_.stringProjections_.cachesValidity() &&
                !writer_.readOnlyCalls_.enabled() && !writer_.readOnlyGlobalContinuation_)
            {
                integerStrings(*loop);
            }
            return;
        }
        if (const auto* map = writer_.scalarAppendLoops_.mapBody(body))
        {
            if (map->terminalSum == kInvalidIrRegister)
            {
                ascendingMap(*map);
            }
            else if (writer_.scalarAppendLoops_.localMapCapacity(map->mapOwner) != 0)
            {
                writer_.append("    if constexpr (!Metered)\n    {\n        if (");
                writer_.reg(map->mapOwner);
                writer_.append(".sumFullRange(");
                writer_.reg(map->counter);
                writer_.append(", ");
                writer_.reg(map->bound);
                writer_.append(", ");
                writer_.reg(map->terminalSum);
                writer_.append("))\n        {\n            goto b");
                writer_.number(map->exit);
                writer_.append(";\n        }\n    }\n");
            }
            return;
        }
        const auto* loop = writer_.scalarAppendLoops_.body(body);
        if (loop == nullptr)
        {
            return;
        }
        const auto& program = writer_.program_;
        const auto& push = program.instruction(loop->push);
        writer_.append("    if constexpr (!Metered)\n    {\n");
        writer_.append("        // Guarded scalar append loop: one capacity/owner admission, original fallback.\n");
        writer_.append("        if (");
        if (isSignedIntegerType(program.registerType(loop->counter)))
        {
            writer_.reg(loop->counter);
            writer_.append(" >= 0 && ");
        }
        writer_.reg(loop->counter);
        writer_.append(" < ");
        writer_.reg(loop->bound);
        writer_.append(")\n        {\n            const auto appendCount = static_cast<std::uint64_t>(");
        writer_.reg(loop->bound);
        writer_.append(") - static_cast<std::uint64_t>(");
        writer_.reg(loop->counter);
        writer_.append(");\n            auto* const appendElements = ");
        writer_.reg(push.first);
        writer_.append(".guardedAppendElements(state.memory, appendCount);\n");
        writer_.append("            if (appendElements != nullptr)\n            {\n");
        const auto localCapacity = writer_.localAppendArrays_.capacity(program, push.first);
        const bool runtimeExtent = writer_.localAppendArrays_.runtimeBacking();
        if (loop->independentValues)
        {
            if (localCapacity == 0 || runtimeExtent)
            {
                writer_.append("                if (appendCount == 1U)\n                {\n");
                iteration(*loop, true);
                writer_.append("                    goto b");
                writer_.number(loop->exit);
                writer_.append(";\n                }\n");
            }
            if (localCapacity != 0)
            {
                if (runtimeExtent)
                {
                    writer_.append("                if constexpr (kLocalOwners)\n                {\n");
                }
                else
                {
                    writer_.append("                if constexpr (cpp_runtime::LocalAppendArray<");
                    writer_.registerType(push.second);
                    writer_.append(", ");
                    writer_.number(localCapacity);
                    writer_.append("U>::kEligible)\n                {\n");
                }
            }
            mapping(*loop, localCapacity != 0);
            if (runtimeExtent)
            {
                writer_.append("                }\n                else\n                {\n");
                mapping(*loop, false);
                writer_.append("                }\n");
            }
            // Pure mapping may be evaluated freely. Reconstruct its final
            // scalar iteration once, preserving every original liveout.
            writer_.append("                ");
            writer_.reg(loop->counter);
            writer_.append(" = static_cast<");
            writer_.registerType(loop->counter);
            writer_.append(">(");
            writer_.reg(loop->bound);
            writer_.append(" - 1);\n");
            iteration(*loop, false);
            writer_.append("                    goto b");
            writer_.number(loop->exit);
            writer_.append(";\n");
            if (localCapacity != 0 && !runtimeExtent)
            {
                writer_.append("                }\n                else\n                {\n");
            }
        }
        if (!loop->independentValues || (localCapacity != 0 && !runtimeExtent))
        {
            writer_.append("                do\n                {\n");
            iteration(*loop, true);
            writer_.append("                } while (");
            writer_.reg(loop->condition);
            writer_.append(");\n");
            writer_.append("                goto b");
            writer_.number(loop->exit);
            writer_.append(";\n");
            if (loop->independentValues)
            {
                writer_.append("                }\n");
            }
        }
        writer_.append("            }\n        }\n    }\n");
    }

private:
    void integerStrings(const ScalarAppendLoopPlan::Loop& loop)
    {
        const auto& program = writer_.program_;
        const auto& push = program.instruction(loop.push);
        const auto& convert = program.instruction(loop.integerString);
        writer_.append("    if constexpr (!Metered)\n    {\n        if (");
        if (isSignedIntegerType(program.registerType(loop.counter)))
        {
            writer_.reg(loop.counter);
            writer_.append(" >= 0 && ");
        }
        writer_.reg(loop.counter);
        writer_.append(" < ");
        writer_.reg(loop.bound);
        writer_.append(" &&\n            ");
        writer_.reg(push.first);
        writer_.append(".tryAppendIntegerBatch(state.memory,\n                static_cast<std::uint64_t>(");
        writer_.reg(loop.bound);
        writer_.append(") - static_cast<std::uint64_t>(");
        writer_.reg(loop.counter);
        writer_.append("),\n                [&]() noexcept\n                {\n");
        for (auto id = program.block(loop.body).firstInstruction; id != program.block(loop.body).lastInstruction;
             id = program.instruction(id).next)
        {
            if (id == loop.integerString)
            {
                writer_.append("                    const auto integerToAppend = ");
                writer_.reg(convert.first);
                writer_.append(";\n");
                id = program.instruction(loop.push).next;
            }
            else
            {
                scalar(id);
            }
        }
        advance(loop);
        writer_.append(
            "                    return integerToAppend;\n                }))\n        {\n            goto b");
        writer_.number(loop.exit);
        writer_.append(";\n        }\n    }\n");
    }

    void ascendingMap(const ScalarAppendLoopPlan::Loop& loop)
    {
        const auto& program = writer_.program_;
        writer_.append(
            "    if constexpr (!Metered)\n    {\n        auto nextMapValue = [&]() noexcept\n            {\n");
        for (auto id = program.block(loop.body).firstInstruction; id != program.block(loop.body).lastInstruction;
             id = program.instruction(id).next)
        {
            const auto& value = program.instruction(id);
            if (id == loop.mapWrite)
            {
                writer_.append("                const auto mappedValue = ");
                writer_.reg(program.callArgument(value.argumentOffset + 1));
                writer_.append(";\n");
            }
            else if (value.opcode != IrOpcode::MakeReference && value.opcode != IrOpcode::EndValueLifetime)
            {
                scalar(id, 3);
            }
        }
        advance(loop, 3);
        writer_.append("                return mappedValue;\n            };\n");
        if (const auto* read = writer_.scalarAppendLoops_.followingMapSum(program, loop))
        {
            writer_.append("        if (const auto sum = ");
            writer_.reg(loop.mapOwner);
            writer_.append(".foldFullBuild(");
            writer_.reg(loop.counter);
            writer_.append(", ");
            writer_.reg(loop.bound);
            writer_.append(", ");
            writer_.emitIntegerConstant(program.instruction(program.block(loop.exit).firstInstruction));
            writer_.append(", nextMapValue))\n        {\n            ");
            writer_.reg(read->terminalSum);
            writer_.append(" = *sum;\n            goto b");
            writer_.number(read->exit);
            writer_.append(";\n        }\n");
        }
        writer_.append("        const auto built = ");
        writer_.reg(loop.mapOwner);
        writer_.append(".tryBuildAscending(");
        writer_.reg(loop.counter);
        writer_.append(", ");
        writer_.reg(loop.bound);
        writer_.append(", nextMapValue);\n        if (!built)\n        {\n            return ");
        writer_.range_ = program.instruction(loop.mapWrite).range;
        writer_.failure("built.error()");
        writer_.append(";\n        }\n        if (*built)\n        {\n            goto b");
        writer_.number(loop.exit);
        writer_.append(";\n        }\n    }\n");
    }

    void iteration(const ScalarAppendLoopPlan::Loop& loop, bool append)
    {
        const auto& program = writer_.program_;
        const auto& push = program.instruction(loop.push);
        for (auto id = program.block(loop.body).firstInstruction; id != program.block(loop.body).lastInstruction;
             id = program.instruction(id).next)
        {
            if (id == loop.push)
            {
                if (append)
                {
                    writer_.append("                    appendElements->emplace_back(static_cast<");
                    writer_.registerType(push.second);
                    writer_.append(">(");
                    writer_.reg(push.second);
                    writer_.append("));\n");
                }
            }
            else
            {
                scalar(id);
            }
        }
        advance(loop);
    }

    void advance(const ScalarAppendLoopPlan::Loop& loop, std::uint32_t indentation = 4)
    {
        const auto& program = writer_.program_;
        for (auto id = program.block(loop.latch).firstInstruction; id != program.block(loop.latch).lastInstruction;
             id = program.instruction(id).next)
        {
            scalar(id, indentation);
        }
        for (auto id = program.block(loop.header).firstInstruction;; id = program.instruction(id).next)
        {
            if (program.instruction(id).opcode == IrOpcode::JumpIfFalse)
            {
                break;
            }
            scalar(id, indentation);
        }
    }

    void mapping(const ScalarAppendLoopPlan::Loop& loop, bool local)
    {
        const auto& program = writer_.program_;
        const auto& push = program.instruction(loop.push);
        writer_.append(
            "                // Independent scalar mapping: construct the admitted range in final storage.\n");
        if (local)
        {
            writer_.append("                appendElements->appendGenerated(");
        }
        else
        {
            writer_.append("                using AppendElement = "
                           "std::remove_reference_t<decltype(*appendElements)>::value_type;\n");
            writer_.append("                appendElements->append_range(std::views::iota(");
        }
        writer_.reg(loop.counter);
        writer_.append(", ");
        writer_.reg(loop.bound);
        writer_.append(local ? ", [=](" : ") |\n                    std::views::transform([=](");
        writer_.registerType(loop.counter);
        writer_.append(" ");
        writer_.reg(loop.counter);
        writer_.append(")\n                {\n");
        mapValue(loop);
        writer_.append(local ? "                    return static_cast<"
                             : "                    return AppendElement{static_cast<");
        writer_.registerType(push.second);
        writer_.append(local ? ">(appendValue);\n                });\n" : ">(appendValue)};\n                }));\n");
    }

public:
    // The whole-function proof can reuse precisely the same wrapping element
    // calculation without reconstructing the scalar liveouts of a generic loop.
    void mapValue(const ScalarAppendLoopPlan::Loop& loop, std::uint32_t indentation = 4)
    {
        const auto& program = writer_.program_;
        const auto& push = program.instruction(loop.push);
        const auto start = writer_.output_.size();
        std::array<IrRegister, ScalarAppendLoopPlan::kMaximumBody> declared{};
        std::size_t count = 0;
        const auto& body = program.block(loop.body);
        const auto end = loop.integerString == kInvalidIrInstructionId ? body.lastInstruction : loop.integerString;
        for (auto id = body.firstInstruction; id != end; id = program.instruction(id).next)
        {
            if (id == loop.push)
            {
                continue;
            }
            const auto value = program.instruction(id).result;
            bool seen = false;
            for (std::size_t index = 0; index < count; ++index)
            {
                seen |= declared[index] == value;
            }
            if (!seen)
            {
                declared[count++] = value;
                writer_.append("    [[maybe_unused]] ");
                writer_.registerType(value);
                writer_.append(" ");
                writer_.reg(value);
                writer_.append("{};\n");
            }
        }
        for (auto id = body.firstInstruction; id != end; id = program.instruction(id).next)
        {
            if (id == loop.push)
            {
                writer_.append("    const auto appendValue = static_cast<");
                writer_.registerType(push.second);
                writer_.append(">(");
                writer_.reg(push.second);
                writer_.append(");\n");
            }
            else
            {
                scalar(id, 0);
            }
        }
        if (loop.integerString != kInvalidIrInstructionId)
        {
            writer_.append("    const auto appendValue = ");
            writer_.reg(program.instruction(loop.integerString).first);
            writer_.append(";\n");
        }
        writer_.indentOutput(start, true, indentation);
    }

private:
    void scalar(IrInstructionId id, std::uint32_t indentation = 4)
    {
        writer_.instruction_ = id;
        const auto& value = writer_.program_.instruction(id);
        const auto first = writer_.output_.size();
        ScalarReferenceLoopEmitter<Writer>(writer_).invalidate(value);
        writer_.emitInstruction(value);
        writer_.indentOutput(first, true, indentation);
    }

    Writer& writer_;
};

}
