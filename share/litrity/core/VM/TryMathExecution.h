#pragma once

#include "Bytecode/Bytecode.h"
#include "Compiler/ScalarLibraryEvaluation.h"
#include "VM/Value.h"
#include "VM/VirtualMachine.h"

#include <array>
#include <expected>
#include <string_view>

namespace litrity::detail
{
template <typename Read, typename Resolve, typename Trap>
[[nodiscard]] std::expected<bool, RuntimeTrap> executeTryMath(const BytecodeProgram& program,
                                                              const BytecodeInstruction& instruction,
                                                              Read&& read,
                                                              Resolve&& resolve,
                                                              Trap&& trap,
                                                              runtime::MathEvaluationContext evaluation = {})
{
    const auto invalid = [&](std::string_view message)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode, instruction.range, message));
    };
    const auto* signature = runtime::librarySignature(instruction.fieldIndex);
    if (!signature || signature->arguments != runtime::LibraryArguments::TryMath ||
        instruction.argumentCount != signature->argumentCount || instruction.argumentCount < 2 ||
        instruction.argumentCount > 3 || instruction.argumentOffset > program.callArguments.size() ||
        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset)
    {
        return invalid("try math arguments are outside verified storage");
    }
    std::array<std::uint64_t, 3> operands{};
    const auto inputCount = instruction.argumentCount - 1;
    ValueType type = ValueType::Invalid;
    const VmValue* output = nullptr;
    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        if (reg >= program.registerTypes.size())
        {
            return invalid("try math argument register is invalid");
        }
        const auto value = read(reg, program.registerTypes[reg]);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        if (index == inputCount)
        {
            output = *value;
        }
        else
        {
            if (index == 0)
            {
                type = program.registerTypes[reg];
            }
            else if (program.registerTypes[reg] != type)
            {
                return invalid("try math input types differ");
            }
            operands[index] = (*value)->scalar.unsignedInteger();
        }
    }
    if (output == nullptr || output->type != ValueType::Reference ||
        output->referenceType >= program.referenceTypes.size())
    {
        return invalid("try math output reference metadata is invalid");
    }
    const auto& reference = program.referenceTypes[output->referenceType];
    if (reference.readOnly || reference.target.type != type)
    {
        return invalid("try math output reference has an incompatible target");
    }
    const auto result = evaluateScalarLibrary(
        static_cast<runtime::LibraryOperation>(instruction.fieldIndex), type, operands, false, evaluation);
    if (!result)
    {
        switch (result.error())
        {
        case runtime::MathError::IntegerOverflow:
        case runtime::MathError::Domain:
        case runtime::MathError::Pole:
            return false;
        case runtime::MathError::InvalidArgument:
        case runtime::MathError::InvalidOperation:
            return invalid("try math kernel received an invalid operation");
        }
        return invalid("try math kernel returned an invalid status");
    }
    const auto destination = resolve(*output, true);
    if (!destination)
    {
        return std::unexpected(destination.error());
    }
    (*destination)->scalar.setUnsignedInteger(*result);
    return true;
}
} // namespace litrity::detail
