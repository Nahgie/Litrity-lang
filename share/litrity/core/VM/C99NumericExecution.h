#pragma once

#include "Bytecode/Bytecode.h"
#include "Runtime/C99Numeric.h"
#include "Runtime/FixedMath.h"
#include "Runtime/LibraryOperation.h"
#include "VM/Value.h"
#include "VM/VirtualMachine.h"

#include <array>
#include <expected>
#include <string_view>

namespace litrity::detail
{
template <typename Read, typename Write, typename Resolve, typename Trap>
[[nodiscard]] std::expected<void, RuntimeTrap> executeC99Numeric(const BytecodeProgram& program,
                                                                 const BytecodeInstruction& instruction,
                                                                 Read&& read,
                                                                 Write&& write,
                                                                 Resolve&& resolve,
                                                                 Trap&& trap)
{
    using runtime::LibraryOperation;
    const auto invalid = [&](std::string_view message)
    {
        return std::unexpected(trap(RuntimeTrapKind::InvalidBytecode, instruction.range, message));
    };
    const auto* signature = runtime::librarySignature(instruction.fieldIndex);
    if (!signature || signature->arguments != runtime::LibraryArguments::C99Numeric ||
        instruction.argumentCount != signature->argumentCount || instruction.argumentCount > 4 ||
        instruction.argumentOffset > program.callArguments.size() ||
        instruction.argumentCount > program.callArguments.size() - instruction.argumentOffset ||
        instruction.result >= program.registerTypes.size())
    {
        return invalid("mixed numeric call is outside verified storage");
    }
    std::array<const VmValue*, 4> arguments{};
    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        if (reg >= program.registerTypes.size())
        {
            return invalid("mixed numeric argument register is invalid");
        }
        const auto value = read(reg, program.registerTypes[reg]);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        arguments[index] = *value;
    }
    const auto scalar = [&](VmScalarPayload payload) -> std::expected<void, RuntimeTrap>
    {
        const auto destination = write(instruction.result, program.registerTypes[instruction.result]);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        (*destination)->scalar = payload;
        return {};
    };
    const auto fixedOperation = static_cast<LibraryOperation>(instruction.fieldIndex);
    if (runtime::fixedMathOperation(fixedOperation))
    {
        std::array<std::uint64_t, 3> words{};
        const auto last = instruction.argumentCount - 1;
        const bool output = runtime::fixedMathOutput(runtime::fixedMathArgument(fixedOperation, last));
        for (unsigned i = 0; i < instruction.argumentCount - static_cast<unsigned>(output); ++i)
        {
            words[i] = arguments[i]->scalar.unsignedInteger();
        }
        const auto result = arguments[runtime::specialMathOrders(fixedOperation)]->type == ValueType::F32
                                ? runtime::evaluateFixedMath<float>(fixedOperation, words)
                                : runtime::evaluateFixedMath<double>(fixedOperation, words);
        if (!result)
        {
            return std::unexpected(trap(RuntimeTrapKind::InvalidArgument, instruction.range, "invalid math argument"));
        }
        if (result->publish)
        {
            const auto destination = resolve(*arguments[last], true);
            if (!destination)
            {
                return std::unexpected(destination.error());
            }
            (*destination)->scalar.setUnsignedInteger(result->output);
        }
        VmScalarPayload payload;
        payload.setUnsignedInteger(result->value);
        return scalar(payload);
    }
    const auto execute = [&]<typename T>() -> std::expected<void, RuntimeTrap>
    {
        const auto operation = static_cast<LibraryOperation>(instruction.fieldIndex);
        const auto first = static_cast<T>(arguments[0]->scalar.floating());
        VmScalarPayload payload;
        const auto floating = [&](T value)
        {
            payload.setFloating(static_cast<double>(value));
            return scalar(payload);
        };
        const auto store = [&](std::uint32_t index, auto value) -> std::expected<void, RuntimeTrap>
        {
            const auto destination = resolve(*arguments[index], true);
            if (!destination)
            {
                return std::unexpected(destination.error());
            }
            if constexpr (std::is_floating_point_v<decltype(value)>)
            {
                (*destination)->scalar.setFloating(static_cast<double>(value));
            }
            else
            {
                (*destination)->scalar.setSignedInteger(value);
            }
            return {};
        };
        switch (operation)
        {
        case LibraryOperation::MathLdexp:
        case LibraryOperation::MathScalbn:
        case LibraryOperation::MathScalbln:
            return floating(runtime::scaleBinary(first, arguments[1]->scalar.signedInteger()));
        case LibraryOperation::MathIlogb:
        case LibraryOperation::MathTryIlogb:
        {
            const auto result = runtime::integerExponent(first);
            if (operation == LibraryOperation::MathIlogb)
            {
                if (!result)
                {
                    return std::unexpected(trap(
                        RuntimeTrapKind::InvalidArgument, instruction.range, "ilogb requires a finite nonzero input"));
                }
                payload.setSignedInteger(*result);
            }
            else
            {
                if (result)
                {
                    const auto stored = store(1, *result);
                    if (!stored)
                    {
                        return stored;
                    }
                }
                payload.setBoolean(result.has_value());
            }
            return scalar(payload);
        }
        case LibraryOperation::MathFrexp:
        {
            std::int32_t exponent = 0;
            const auto result = runtime::splitExponent(first, exponent);
            const auto stored = store(1, exponent);
            return stored ? floating(result) : stored;
        }
        case LibraryOperation::MathModf:
        {
            T integral{};
            const auto result = runtime::splitFraction(first, integral);
            const auto stored = store(1, integral);
            return stored ? floating(result) : stored;
        }
        case LibraryOperation::MathRemquo:
        {
            std::int32_t quotient = 0;
            const auto result =
                runtime::quotientRemainder(first, static_cast<T>(arguments[1]->scalar.floating()), quotient);
            if (!result)
            {
                return std::unexpected(trap(RuntimeTrapKind::InvalidArgument,
                                            instruction.range,
                                            "remquo requires a finite dividend and nonzero divisor"));
            }
            const auto stored = store(2, quotient);
            return stored ? floating(*result) : stored;
        }
        default:
            return invalid("unknown mixed numeric operation");
        }
    };
    if (arguments[0]->type == ValueType::F32)
    {
        return execute.template operator()<float>();
    }
    if (arguments[0]->type == ValueType::F64)
    {
        return execute.template operator()<double>();
    }
    return invalid("mixed numeric input requires a floating value");
}
} // namespace litrity::detail
