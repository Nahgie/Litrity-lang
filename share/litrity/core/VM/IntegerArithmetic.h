#pragma once

#include "VM/VirtualMachine.h"

namespace litrity::detail
{

// Shared checked semantics for portable and quickened execution. Diagnostic
// strings are constructed only on failure; successful arithmetic allocates no
// message and never performs the overflowing host operation.
inline RuntimeTrap integerArithmeticTrap(RuntimeTrapKind kind, SourceRange range, std::string message)
{
    return RuntimeTrap{
        .kind = kind, .range = range, .message = std::move(message), .function = kInvalidIrFunctionId, .callStack = {}};
}

inline std::expected<std::int64_t, RuntimeTrap>
checkedSignedInteger(BytecodeOpcode opcode, std::int64_t lhs, std::int64_t rhs, ValueType type, SourceRange range)
{
    const std::int64_t minimum = signedIntegerMinimum(type);
    const std::int64_t maximum = signedIntegerMaximum(type);
    std::int64_t value = 0;
    bool overflow = false;
    bool underflow = false;
    switch (opcode)
    {
    case BytecodeOpcode::AddI32Checked:
        overflow = rhs > 0 && lhs > maximum - rhs;
        underflow = rhs < 0 && lhs < minimum - rhs;
        if (!overflow && !underflow)
        {
            value = lhs + rhs;
        }
        break;
    case BytecodeOpcode::SubtractI32Checked:
        overflow = rhs < 0 && lhs > maximum + rhs;
        underflow = rhs > 0 && lhs < minimum + rhs;
        if (!overflow && !underflow)
        {
            value = lhs - rhs;
        }
        break;
    case BytecodeOpcode::MultiplyI32Checked:
        if (lhs > 0)
        {
            if (rhs > 0)
            {
                overflow = lhs > maximum / rhs;
            }
            else if (rhs < 0)
            {
                underflow = rhs < minimum / lhs;
            }
        }
        else if (lhs < 0)
        {
            if (rhs > 0)
            {
                underflow = lhs < minimum / rhs;
            }
            else if (rhs < 0)
            {
                overflow = lhs < maximum / rhs;
            }
        }
        if (!overflow && !underflow)
        {
            value = lhs * rhs;
        }
        break;
    case BytecodeOpcode::DivideI32Checked:
        if (rhs == 0)
        {
            return std::unexpected(
                integerArithmeticTrap(RuntimeTrapKind::DivisionByZero, range, "integer division by zero"));
        }
        overflow = lhs == minimum && rhs == -1;
        if (!overflow)
        {
            value = lhs / rhs;
        }
        break;
    case BytecodeOpcode::RemainderI32Checked:
        if (rhs == 0)
        {
            return std::unexpected(
                integerArithmeticTrap(RuntimeTrapKind::DivisionByZero, range, "integer remainder by zero"));
        }
        value = lhs == minimum && rhs == -1 ? 0 : lhs % rhs;
        break;
    default:
        return std::unexpected(
            integerArithmeticTrap(RuntimeTrapKind::InvalidBytecode, range, "invalid signed integer operation"));
    }
    if (overflow)
    {
        return std::unexpected(
            integerArithmeticTrap(RuntimeTrapKind::IntegerOverflow,
                                  range,
                                  "integer overflow during " + std::string(valueTypeName(type)) + " arithmetic"));
    }
    if (underflow)
    {
        return std::unexpected(
            integerArithmeticTrap(RuntimeTrapKind::IntegerUnderflow,
                                  range,
                                  "integer underflow during " + std::string(valueTypeName(type)) + " arithmetic"));
    }
    return value;
}

inline std::expected<std::uint64_t, RuntimeTrap>
checkedUnsignedInteger(BytecodeOpcode opcode, std::uint64_t lhs, std::uint64_t rhs, ValueType type, SourceRange range)
{
    const std::uint64_t maximum = unsignedIntegerMaximum(type);
    std::uint64_t value = 0;
    bool overflow = false;
    bool underflow = false;
    switch (opcode)
    {
    case BytecodeOpcode::AddI32Checked:
        overflow = lhs > maximum - rhs;
        if (!overflow)
        {
            value = lhs + rhs;
        }
        break;
    case BytecodeOpcode::SubtractI32Checked:
        underflow = lhs < rhs;
        if (!underflow)
        {
            value = lhs - rhs;
        }
        break;
    case BytecodeOpcode::MultiplyI32Checked:
        overflow = rhs != 0 && lhs > maximum / rhs;
        if (!overflow)
        {
            value = lhs * rhs;
        }
        break;
    case BytecodeOpcode::DivideI32Checked:
        if (rhs == 0)
        {
            return std::unexpected(
                integerArithmeticTrap(RuntimeTrapKind::DivisionByZero, range, "integer division by zero"));
        }
        value = lhs / rhs;
        break;
    case BytecodeOpcode::RemainderI32Checked:
        if (rhs == 0)
        {
            return std::unexpected(
                integerArithmeticTrap(RuntimeTrapKind::DivisionByZero, range, "integer remainder by zero"));
        }
        value = lhs % rhs;
        break;
    default:
        return std::unexpected(
            integerArithmeticTrap(RuntimeTrapKind::InvalidBytecode, range, "invalid unsigned integer operation"));
    }
    if (overflow)
    {
        return std::unexpected(
            integerArithmeticTrap(RuntimeTrapKind::IntegerOverflow,
                                  range,
                                  "integer overflow during " + std::string(valueTypeName(type)) + " arithmetic"));
    }
    if (underflow)
    {
        return std::unexpected(
            integerArithmeticTrap(RuntimeTrapKind::IntegerUnderflow,
                                  range,
                                  "integer underflow during " + std::string(valueTypeName(type)) + " arithmetic"));
    }
    return value;
}

} // namespace litrity::detail
