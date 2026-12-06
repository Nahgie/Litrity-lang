#pragma once

#include "Compiler/TypedIR.h"
#include "Runtime/LibraryOperation.h"

namespace litrity::cpp_detail
{
template <typename Writer> class ClosedNumericEmitter
{
public:
    explicit ClosedNumericEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    void emit(const IrInstruction& instruction)
    {
        using runtime::LibraryOperation;
        const auto operation = static_cast<LibraryOperation>(instruction.fieldIndex);
        const auto argument = [&](std::uint32_t index)
        {
            writer_.reg(writer_.program_.callArgument(instruction.argumentOffset + index));
        };
        if (operation == LibraryOperation::RandomSeed)
        {
            writer_.append("    {\n        auto value = ");
            writer_.reg(instruction.result);
            writer_.append(".initialize(\n            ");
            argument(0);
            writer_.append(")");
            writer_.finishStatus();
            return;
        }
        if (operation == LibraryOperation::ArrayShuffle)
        {
            writer_.append("    {\n        auto value = cpp_runtime::closedShuffle(\n"
                           "            state.memory,\n            ");
            argument(0);
            writer_.append(",\n            ");
            argument(1);
            writer_.append(",\n            [&state](std::uint64_t amount)\n"
                           "            {\n                cpp_runtime::libraryCheckpoint<Metered>(state, amount);\n"
                           "            })");
            writer_.finishStatus();
            return;
        }
        writer_.append("    {\n        auto value = cpp_runtime::");
        switch (operation)
        {
        case LibraryOperation::TimeMonotonicNanoseconds:
            writer_.append("closedMonotonic(state.clock)");
            writer_.finishValue(instruction.result);
            return;
        case LibraryOperation::TimeTryUnixMilliseconds:
            writer_.append("closedUnixMilliseconds(\n            ");
            writer_.append(writer_.hasManaged_ ? "state.memory" : "nullptr");
            break;
        case LibraryOperation::TimeTryConvert:
            writer_.append("closedConvertTime(\n            ");
            writer_.append(writer_.hasManaged_ ? "state.memory" : "nullptr");
            break;
        case LibraryOperation::TimeTryFromUnixMilliseconds:
            writer_.append("closedFromUnixMilliseconds(\n            state.memory");
            break;
        case LibraryOperation::TimeTryNormalizeCalendar:
            writer_.append("closedNormalizeCalendar(\n            state.memory");
            break;
        case LibraryOperation::TimeTryToUnixMilliseconds:
            writer_.append("closedToUnixMilliseconds(\n            state.memory");
            break;
        case LibraryOperation::RandomNextU64:
        case LibraryOperation::RandomUniformU64:
        case LibraryOperation::RandomUniformI64:
        case LibraryOperation::RandomUniformF32:
        case LibraryOperation::RandomUniformF64:
            writer_.append("closedRandom<static_cast<runtime::LibraryOperation>(");
            writer_.number(instruction.fieldIndex);
            writer_.append("U)>(\n            state.memory,\n            ");
            argument(0);
            writer_.append(",\n            [&state](std::uint64_t amount)\n"
                           "            {\n                cpp_runtime::libraryCheckpoint<Metered>(state, amount);\n"
                           "            }");
            for (std::uint32_t index = 1; index < instruction.argumentCount; ++index)
            {
                writer_.append(",\n            ");
                argument(index);
            }
            writer_.append(")");
            writer_.finishValue(instruction.result);
            return;
        default:
            writer_.unsupported("unsupported closed numeric operation");
            return;
        }
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            writer_.append(",\n            ");
            argument(index);
        }
        writer_.append(")");
        writer_.finishValue(instruction.result);
    }

private:
    Writer& writer_;
};
} // namespace litrity::cpp_detail
