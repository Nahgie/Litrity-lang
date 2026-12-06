#pragma once

#include "Compiler/TypedIR.h"
#include "Runtime/LibraryOperation.h"
#include <array>

namespace litrity::cpp_detail
{
template <class Writer> class TextUtilityEmitter
{
public:
    explicit TextUtilityEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    void emitBorrowedRepeat(const IrFunction& function)
    {
        const auto& program = writer_.program_;
        if (function.parameterCount != 1 || function.registerCount != 4 || function.blockCount != 1 ||
            function.returnType != ValueType::String)
        {
            return;
        }
        const auto parameter = program.parameterRegister(function.parameterOffset);
        if (program.registerType(parameter) != ValueType::String)
        {
            return;
        }
        constexpr std::array sequence{IrOpcode::Move,
                                      IrOpcode::LoadI32,
                                      IrOpcode::LibraryCall,
                                      IrOpcode::EndValueLifetime,
                                      IrOpcode::EndValueLifetime,
                                      IrOpcode::Return};
        std::array<const IrInstruction*, sequence.size()> body;
        auto id = program.block(function.entryBlock).firstInstruction;
        for (std::size_t i = 0; i < sequence.size(); ++i)
        {
            if (id == kInvalidIrInstructionId || program.instruction(id).opcode != sequence[i])
            {
                return;
            }
            body[i] = &program.instruction(id);
            id = body[i]->next;
        }
        const auto& [capture, count, repeat, endCapture, endParameter, result] = body;
        if (id != kInvalidIrInstructionId || capture->first != parameter || capture->result == parameter ||
            program.registerType(capture->result) != ValueType::String ||
            program.registerType(count->result) != ValueType::U64 || count->unsignedImmediate < 2 ||
            count->unsignedImmediate > kMaxStringConcatParts ||
            repeat->fieldIndex != static_cast<std::uint32_t>(runtime::LibraryOperation::TextRepeat) ||
            repeat->argumentCount != 2 || program.callArgument(repeat->argumentOffset) != capture->result ||
            program.callArgument(repeat->argumentOffset + 1) != count->result || repeat->result == parameter ||
            repeat->result == capture->result || endCapture->first != capture->result ||
            endParameter->first != parameter || result->first != repeat->result)
        {
            return;
        }
        // The caller owns p0 throughout. Both omitted retains must fit and
        // acquiring the result must succeed without a foreign callback. Keep
        // the ordinary frame and body for every other admission and failure boundary.
        writer_.append("    if constexpr (std::is_same_v<decltype(cpp_runtime::textCheckpoint<Metered>(state)),\n"
                       "                                 runtime::stdlib::UnmeteredWork>)\n    {\n"
                       "        if (state.invocation.admitsUnboundedLeaf() && p0.hasCloneCapacity(2U))\n        {\n"
                       "            const auto input = p0.view();\n"
                       "            auto value = cpp_runtime::String::fillIdleRepeat<");
        writer_.number(count->unsignedImmediate);
        writer_.append("U>(\n                state.memory, input.size(), [&](std::span<char> output) noexcept\n"
                       "                {\n                    runtime::stdlib::repeatFixedTextTo<");
        writer_.number(count->unsignedImmediate);
        writer_.append("U>(output, input);\n"
                       "                });\n            if (value)\n            {\n"
                       "                return std::move(*value);\n            }\n        }\n    }\n");
    }

    void emit(const IrInstruction& instruction)
    {
        writer_.append("    {\n        auto value = cpp_runtime::textUtility<static_cast<runtime::LibraryOperation>(");
        writer_.number(instruction.fieldIndex);
        writer_.append(")>(\n            state.memory, ");
        writer_.reg(instruction.result);
        writer_.append(",\n            cpp_runtime::textCheckpoint<Metered>(state)");
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            writer_.append(",\n            ");
            writer_.reg(writer_.program_.callArgument(instruction.argumentOffset + index));
        }
        writer_.append(")");
        writer_.finishStatus();
    }

private:
    Writer& writer_;
};
} // namespace litrity::cpp_detail
