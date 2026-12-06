#pragma once

#include "Cpp/FixedArrayReductionPlan.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stop_token>

namespace litrity::cpp_detail
{

// A refinement of the closed, total wrapping-region proof. Evaluate the finite
// literals and index in the element's modular ring; retain coefficients only
// for immutable parameters. No assumption about literal ordering is needed.
class FixedArrayLinearReduction
{
public:
    static constexpr std::size_t kMaximumParameters = 64;

    struct Expression
    {
        std::uint64_t constant = 0;
        std::array<std::uint64_t, kMaximumParameters> coefficients{};

        [[nodiscard]] bool invariant() const noexcept
        {
            // Keep this bounded proof allocation-free and noexcept without
            // relying on a standard algorithm's implementation contract.
            for (const auto value : coefficients)
            {
                if (value != 0)
                {
                    return false;
                }
            }
            return true;
        }
    };

    [[nodiscard]] bool
    prepare(const TypedProgram& program, const FixedArrayReductionPlan& plan, const std::stop_token& stop) noexcept
    {
        selected_ = false;
        result_ = {};
        if (!plan.selected() || stop.stop_requested())
        {
            return !stop.stop_requested();
        }
        const auto& selection = plan.selection();
        const auto& function = program.function(selection.caller);
        const auto element = program.arrayType(selection.array).element.type;
        const auto width = integerBitWidth(element);
        if (function.parameterCount > kMaximumParameters)
        {
            return true;
        }
        const auto mask = std::numeric_limits<std::uint64_t>::max() >> (64U - width);
        const auto literal = [&](const IrInstruction& instruction) noexcept
        {
            return (isSignedIntegerType(element) ? static_cast<std::uint64_t>(instruction.immediate)
                                                 : instruction.unsignedImmediate) &
                   mask;
        };
        Expression sum;
        sum.constant = literal(program.instruction(selection.initialSum));
        std::array<Expression, FixedArrayReductionPlan::kMaximumMapInstructions> values{};
        for (std::uint32_t index = 0; index < selection.extent; ++index)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            const auto input = [&](IrRegister reg, std::uint32_t before, Expression& output) noexcept
            {
                if (program.registerType(reg) != element)
                {
                    return false;
                }
                output = {};
                if (reg == selection.map.counter)
                {
                    output.constant = index;
                    return true;
                }
                for (std::uint32_t parameter = 0; parameter < function.parameterCount; ++parameter)
                {
                    if (reg == program.parameterRegister(function.parameterOffset + parameter))
                    {
                        output.coefficients[parameter] = 1;
                        return true;
                    }
                }
                for (std::uint32_t prior = 0; prior < before; ++prior)
                {
                    if (program.instruction(selection.mapInstructions[prior]).result == reg)
                    {
                        output = values[prior];
                        return true;
                    }
                }
                return false;
            };
            for (std::uint32_t position = 0; position < selection.mapInstructionCount; ++position)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto id = selection.mapInstructions[position];
                const auto& instruction = program.instruction(id);
                auto& value = values[position];
                value = {};
                if (id == selection.map.load)
                {
                    value.constant = literal(program.instruction(selection.literalLoads[index]));
                    continue;
                }
                if (id == selection.map.store)
                {
                    if (!input(instruction.result, position, value))
                    {
                        return true;
                    }
                    combine(sum, value, false, mask);
                    continue;
                }
                if (program.registerType(instruction.result) != element)
                {
                    return true;
                }
                if (instruction.opcode == IrOpcode::LoadI32)
                {
                    value.constant = literal(instruction);
                    continue;
                }
                if (!input(instruction.first, position, value))
                {
                    return true;
                }
                if (instruction.opcode == IrOpcode::Move)
                {
                    continue;
                }
                if (instruction.opcode == IrOpcode::NegateI32Checked)
                {
                    scale(value, mask, mask);
                    continue;
                }
                Expression right;
                if (!input(instruction.second, position, right))
                {
                    return true;
                }
                switch (instruction.opcode)
                {
                case IrOpcode::AddI32Checked:
                case IrOpcode::SubtractI32Checked:
                    combine(value, right, instruction.opcode == IrOpcode::SubtractI32Checked, mask);
                    break;
                case IrOpcode::MultiplyI32Checked:
                    if (right.invariant())
                    {
                        scale(value, right.constant, mask);
                    }
                    else if (value.invariant())
                    {
                        const auto factor = value.constant;
                        value = right;
                        scale(value, factor, mask);
                    }
                    else
                    {
                        return true;
                    }
                    break;
                default:
                    return true;
                }
            }
        }
        result_ = sum;
        selected_ = true;
        return true;
    }

    [[nodiscard]] bool selected() const noexcept
    {
        return selected_;
    }

    [[nodiscard]] const Expression& result() const noexcept
    {
        return result_;
    }

private:
    static void combine(Expression& left, const Expression& right, bool subtract, std::uint64_t mask) noexcept
    {
        const auto add = [subtract, mask](std::uint64_t first, std::uint64_t second) noexcept
        {
            const auto wide = static_cast<std::uintmax_t>(first);
            return static_cast<std::uint64_t>(subtract ? wide - second : wide + second) & mask;
        };
        left.constant = add(left.constant, right.constant);
        for (std::size_t index = 0; index < left.coefficients.size(); ++index)
        {
            left.coefficients[index] = add(left.coefficients[index], right.coefficients[index]);
        }
    }

    static void scale(Expression& value, std::uint64_t factor, std::uint64_t mask) noexcept
    {
        value.constant = static_cast<std::uint64_t>(static_cast<std::uintmax_t>(value.constant) * factor) & mask;
        for (auto& coefficient : value.coefficients)
        {
            coefficient = static_cast<std::uint64_t>(static_cast<std::uintmax_t>(coefficient) * factor) & mask;
        }
    }

    bool selected_ = false;
    Expression result_;
};

}
