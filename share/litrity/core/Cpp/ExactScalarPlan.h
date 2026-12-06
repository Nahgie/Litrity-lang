#pragma once

#include "Compiler/TypedIR.h"
#include "Cpp/ExactScalarRecurrence.h"
#include "Cpp/FloatingMagnitudeBounds.h"
#include "Runtime/FloatingArithmetic.h"

#include <algorithm>
#include <array>
#include <bit>
#include <memory_resource>
#include <stop_token>
#include <vector>
#include <cstdint>

namespace litrity::cpp_detail
{

// Track exact dyadic intervals and finite magnitude bounds independently. An
// inexact but bounded integer-to-float conversion can still prove later sums or
// products finite. Only the counted recurrence proof supplies a backedge invariant.
class ExactScalarPlan : private FloatingMagnitudeBounds
{
public:
    explicit ExactScalarPlan(std::pmr::memory_resource* resource)
        : values_(0, resource)
    {
    }

    [[nodiscard]] bool prepare(const TypedProgram& program, IrFunctionId id, const std::stop_token& stop)
    {
        const auto& function = program.function(id);
        first_ = function.firstRegister;
        hasExactRecurrence_ = false;
        values_.clear();
        values_.resize(function.registerCount);
        const auto define = [&](IrRegister value)
        {
            if (contains(value))
            {
                auto& count = values_[value - first_].definitions;
                count = static_cast<std::uint8_t>(std::min<std::uint32_t>(2, count + 1U));
            }
        };
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            define(program.parameterRegister(function.parameterOffset + index));
        }
        for (std::uint32_t pass = 0; pass < 2; ++pass)
        {
            for (std::uint32_t block = 0; block < function.blockCount; ++block)
            {
                const auto& source = program.block(function.firstBlock + block);
                if (!source.reachable)
                {
                    continue;
                }
                for (auto instruction = source.firstInstruction; instruction != kInvalidIrInstructionId;
                     instruction = program.instruction(instruction).next)
                {
                    if (stop.stop_requested())
                    {
                        return false;
                    }
                    const auto& value = program.instruction(instruction);
                    if (pass == 0)
                    {
                        define(value.result);
                        switch (value.opcode)
                        {
                        case IrOpcode::MakeReference:
                            if (value.global == kInvalidIrGlobalId && contains(value.first))
                            {
                                // A later reference write may change this local
                                // without defining its value register again.
                                values_[value.first - first_].definitions = 2;
                            }
                            break;
                        case IrOpcode::GeneratorNext:
                            define(value.first);
                            break;
                        case IrOpcode::StringCodepointNext:
                        case IrOpcode::StringGraphemeNext:
                            define(value.second);
                            define(value.third);
                            break;
                        default:
                            break;
                        }
                    }
                    else if (contains(value.result) && values_[value.result - first_].definitions == 1)
                    {
                        auto& entry = values_[value.result - first_];
                        entry.bounds = evaluate(program, value);
                        const auto type = program.registerType(value.result);
                        if (isFloatingType(type))
                        {
                            entry.magnitude = evaluateFloating(value,
                                                               type,
                                                               inputMagnitude(program, value.first),
                                                               inputMagnitude(program, value.second));
                        }
                    }
                }
            }
        }
        if (const auto loop = ExactScalarRecurrence::select(program, function); loop.accumulator != kInvalidIrRegister)
        {
            const auto invariant = recurrence(program, loop);
            if (invariant.known)
            {
                hasExactRecurrence_ = true;
                values_[loop.accumulator - first_].bounds = invariant;
                // Propagate the inductive invariant through the original IR.
                // This does not fold, reorder, fuse, or remove any operation,
                // work charge, failure location, or floating boundary.
                for (std::uint32_t block = 0; block < function.blockCount; ++block)
                {
                    for (auto instruction = program.block(function.firstBlock + block).firstInstruction;
                         instruction != kInvalidIrInstructionId;
                         instruction = program.instruction(instruction).next)
                    {
                        if (stop.stop_requested())
                        {
                            return false;
                        }
                        const auto& value = program.instruction(instruction);
                        if (contains(value.result) && values_[value.result - first_].definitions == 1)
                        {
                            values_[value.result - first_].bounds = evaluate(program, value);
                        }
                    }
                }
            }
        }
        return !stop.stop_requested();
    }

    [[nodiscard]] bool exact(const IrInstruction& instruction) const noexcept
    {
        return singleDefinition(instruction.result) && values_[instruction.result - first_].bounds.known;
    }

    [[nodiscard]] bool finiteArithmetic(const IrInstruction& instruction) const noexcept
    {
        return (instruction.opcode == IrOpcode::AddFloat || instruction.opcode == IrOpcode::SubtractFloat ||
                instruction.opcode == IrOpcode::MultiplyFloat) &&
               singleDefinition(instruction.result) && values_[instruction.result - first_].magnitude.known;
    }

    [[nodiscard]] bool singleDefinition(IrRegister value) const noexcept
    {
        return contains(value) && values_[value - first_].definitions == 1;
    }

    [[nodiscard]] bool magnitudeAtLeastOne(const TypedProgram& program, IrRegister reg) const noexcept
    {
        const auto bounds = get(program, reg);
        if (!bounds.known || (bounds.low <= 0 && bounds.high >= 0))
        {
            return false;
        }
        const auto nearest = static_cast<std::uint64_t>(bounds.low > 0 ? bounds.low : -bounds.high);
        return static_cast<std::int32_t>(std::bit_width(nearest)) + bounds.exponent > 0;
    }

    // Only called for a certified division by a positive power of two.
    [[nodiscard]] std::int32_t reciprocalExponent(const TypedProgram& program,
                                                  const IrInstruction& instruction) const noexcept
    {
        return -get(program, instruction.second).exponent;
    }

    [[nodiscard]] bool exactConversion(const TypedProgram& program, const IrInstruction& instruction) const noexcept
    {
        if (instruction.opcode != IrOpcode::ConvertNumericChecked)
        {
            return false;
        }
        if (isIntegerType(program.registerType(instruction.first)) &&
            isFloatingType(program.registerType(instruction.result)))
        {
            return floating(get(program, instruction.first), program.registerType(instruction.result)).known;
        }
        if (!isFloatingType(program.registerType(instruction.first)) ||
            !isIntegerType(program.registerType(instruction.result)) ||
            program.registerEnumType(instruction.result) != kInvalidIrEnumId)
        {
            return false;
        }
        auto value = get(program, instruction.first);
        if (!value.known)
        {
            return false;
        }
        if (value.exponent < 0)
        {
            // A fractional lattice cannot prove integrality, except for zero.
            return value.low == 0 && value.high == 0;
        }
        if (value.exponent > 53 || magnitude(value) > (kLimit >> value.exponent))
        {
            return false;
        }
        const std::int64_t scale = std::int64_t{1} << value.exponent;
        value.low *= scale;
        value.high *= scale;
        const auto type = program.registerType(instruction.result);
        return isSignedIntegerType(type)
                   ? value.low >= signedIntegerMinimum(type) && value.high <= signedIntegerMaximum(type)
                   : value.low >= 0 && static_cast<std::uint64_t>(value.high) <= unsignedIntegerMaximum(type);
    }

    // This certificate is deliberately narrower than exact arithmetic. Every
    // floating input and result fits a binary32 normal-or-zero lattice, and
    // every operation is exact,
    // so neither rounding, gradual-underflow controls nor exception masks can
    // change its numerical value or flags. Zero's sign may still differ across
    // rounding modes. The caller must exclude every way of observing that sign,
    // including floating parameters, returns, storage and calls. It must also
    // retain the canonical boundary when the target evaluation format is not
    // the declared format; this is not a proof about arbitrary excess precision.
    [[nodiscard]] bool environmentIndependent(const TypedProgram& program,
                                              const IrInstruction& instruction) const noexcept
    {
        const auto floatingRegister = [&](IrRegister value) noexcept
        {
            return contains(value) && isFloatingType(program.registerType(value));
        };
        const auto normalOrZero = [&](IrRegister value) noexcept
        {
            // Even binary64 intermediates must fit the minimum binary32
            // precision. A host may have narrowed an extended evaluation
            // format's precision control before entering generated code.
            return floatingRegister(value) && floating(get(program, value), ValueType::F32).known;
        };
        switch (instruction.opcode)
        {
        case IrOpcode::LoadFloat:
            return normalOrZero(instruction.result);
        case IrOpcode::Move:
            return normalOrZero(instruction.first) && normalOrZero(instruction.result);
        case IrOpcode::AddFloat:
        case IrOpcode::SubtractFloat:
        case IrOpcode::MultiplyFloat:
            return exact(instruction) && normalOrZero(instruction.first) && normalOrZero(instruction.second) &&
                   normalOrZero(instruction.result);
        case IrOpcode::ConvertNumericChecked:
            return exactConversion(program, instruction) &&
                   (floatingRegister(instruction.first) ? normalOrZero(instruction.first)
                                                        : normalOrZero(instruction.result));
        case IrOpcode::EndValueLifetime:
            return normalOrZero(instruction.first);
        default:
            return false;
        }
    }

    // Keep the original CFG but store exact dyadic values as integer coefficients.
    // The pure recurrence has no calls, aliases or externally visible floating
    // values. Its arithmetic must also prove every coefficient fits binary32
    // precision (and thus signed i32) without rounding or changing flags.
    [[nodiscard]] bool canUseIntegerUnits(const TypedProgram& program, const IrFunction& function) const noexcept
    {
        if (!hasExactRecurrence_ || !isIntegerType(function.returnType))
        {
            return false;
        }
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            if (isFloatingType(program.registerType(program.parameterRegister(function.parameterOffset + index))))
            {
                return false;
            }
        }
        const auto sameUnits = [](Bounds input, Bounds output) noexcept
        {
            return input.exponent == output.exponent || (input.low == 0 && input.high == 0);
        };
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            const auto& block = program.block(function.firstBlock + offset);
            for (auto id = block.firstInstruction; id != kInvalidIrInstructionId; id = program.instruction(id).next)
            {
                const auto& instruction = program.instruction(id);
                const auto floating = [&](IrRegister reg) noexcept
                {
                    return contains(reg) && isFloatingType(program.registerType(reg));
                };
                if (!floating(instruction.result) && !floating(instruction.first) && !floating(instruction.second))
                {
                    continue;
                }
                if (!contains(instruction.result) || !environmentIndependent(program, instruction))
                {
                    return false;
                }
                const auto output = get(program, instruction.result);
                switch (instruction.opcode)
                {
                case IrOpcode::LoadFloat:
                    if (const auto literal = evaluate(program, instruction);
                        !literal.known || !sameUnits(literal, output))
                    {
                        return false;
                    }
                    break;
                case IrOpcode::Move:
                    if (!sameUnits(get(program, instruction.first), output))
                    {
                        return false;
                    }
                    break;
                case IrOpcode::AddFloat:
                case IrOpcode::SubtractFloat:
                    if (!sameUnits(get(program, instruction.first), output) ||
                        !sameUnits(get(program, instruction.second), output))
                    {
                        return false;
                    }
                    break;
                case IrOpcode::MultiplyFloat:
                    if (get(program, instruction.first).exponent + get(program, instruction.second).exponent !=
                        output.exponent)
                    {
                        return false;
                    }
                    break;
                case IrOpcode::ConvertNumericChecked:
                    if ((floating(instruction.result) ? output : get(program, instruction.first)).exponent != 0)
                    {
                        return false;
                    }
                    break;
                default:
                    return false;
                }
            }
        }
        return true;
    }

    [[nodiscard]] std::int64_t literalUnits(const TypedProgram& program,
                                            const IrInstruction& instruction) const noexcept
    {
        return evaluate(program, instruction).low;
    }

private:
    struct Bounds
    {
        std::int64_t low = 0;
        std::int64_t high = 0;
        std::int32_t exponent = 0;
        bool known = false;
    };

    struct Value
    {
        Bounds bounds;
        Bound magnitude;
        std::uint8_t definitions = 0;
    };

    static constexpr std::int64_t kLimit = std::int64_t{1} << 53;
    IrRegister first_ = kInvalidIrRegister;
    bool hasExactRecurrence_ = false;
    std::pmr::vector<Value> values_;

    [[nodiscard]] bool contains(IrRegister value) const noexcept
    {
        return value >= first_ && value - first_ < values_.size();
    }

    [[nodiscard]] Bound inputMagnitude(const TypedProgram& program, IrRegister reg) const noexcept
    {
        if (!contains(reg))
        {
            return {};
        }
        const auto type = program.registerType(reg);
        return isIntegerType(type) ? integerBound(type) : values_[reg - first_].magnitude;
    }

    [[nodiscard]] static std::int64_t magnitude(Bounds value) noexcept
    {
        return std::max<std::int64_t>(value.low < 0 ? -value.low : value.low,
                                      value.high < 0 ? -value.high : value.high);
    }

    [[nodiscard]] Bounds get(const TypedProgram& program, IrRegister value) const noexcept
    {
        if (contains(value) && values_[value - first_].bounds.known)
        {
            return values_[value - first_].bounds;
        }
        const auto type = program.registerType(value);
        if (isIntegerType(type) && integerBitWidth(type) <= 32)
        {
            return isSignedIntegerType(type)
                       ? Bounds{signedIntegerMinimum(type), signedIntegerMaximum(type), 0, true}
                       : Bounds{0, static_cast<std::int64_t>(unsignedIntegerMaximum(type)), 0, true};
        }
        return {};
    }

    [[nodiscard]] static Bounds constant(double value) noexcept
    {
        const auto bits = std::bit_cast<std::uint64_t>(value);
        const auto biased = static_cast<std::int32_t>((bits >> 52) & 2047U);
        if (biased == 0 || biased == 2047)
        {
            // Restore the 64-bit wrap even when uint64_t promotes to a wider int.
            return static_cast<std::uint64_t>(bits << 1) == 0 ? Bounds{0, 0, 0, true} : Bounds{};
        }
        std::uint64_t significand = (bits & ((std::uint64_t{1} << 52) - 1)) | (std::uint64_t{1} << 52);
        std::int32_t exponent = biased - 1023 - 52;
        const std::int32_t zeros = std::countr_zero(significand);
        significand >>= zeros;
        exponent += zeros;
        if (exponent < -60 || exponent > 60)
        {
            return {};
        }
        const std::int64_t signedValue =
            (bits >> 63) != 0 ? -static_cast<std::int64_t>(significand) : static_cast<std::int64_t>(significand);
        return {signedValue, signedValue, exponent, true};
    }

    [[nodiscard]] static Bounds floating(Bounds value, ValueType type) noexcept
    {
        const std::int32_t digits = type == ValueType::F32 ? 24 : 53;
        // This narrower normal range excludes underflow, overflow, infinities,
        // NaNs and every rounding case, including excess-precision ABIs.
        return value.known && value.exponent >= -60 && value.exponent <= 60 &&
                       std::bit_width(static_cast<std::uint64_t>(magnitude(value))) <= digits
                   ? value
                   : Bounds{};
    }

    [[nodiscard]] Bounds recurrence(const TypedProgram& program, const ExactScalarRecurrence::Loop& loop) const noexcept
    {
        auto initial = evaluate(program, program.instruction(loop.initial));
        auto step = get(program, loop.step);
        const auto start = evaluate(program, program.instruction(loop.counterInitial));
        const auto end = evaluate(program, program.instruction(loop.bound));
        if (!initial.known || !step.known || !start.known || !end.known || start.exponent != 0 || end.exponent != 0 ||
            start.low != start.high || end.low != end.high)
        {
            return {};
        }
        const auto count = std::max<std::int64_t>(std::int64_t{0}, end.low - start.low);
        const auto exponent = std::min(initial.exponent, step.exponent);
        for (auto* value : {&initial, &step})
        {
            const std::int32_t shift = value->exponent - exponent;
            if (shift > 53 || magnitude(*value) > (kLimit >> shift))
            {
                return {};
            }
            const std::int64_t scale = std::int64_t{1} << shift;
            value->low *= scale;
            value->high *= scale;
        }
        if (loop.subtract)
        {
            step = {static_cast<std::int64_t>(-step.high), static_cast<std::int64_t>(-step.low), exponent, true};
        }
        // Include every prefix, including zero iterations. The integer model
        // cannot overflow: all products and sums are checked before computing.
        const std::int64_t available = kLimit - magnitude(initial);
        if (magnitude(step) != 0 && count > available / magnitude(step))
        {
            return {};
        }
        const Bounds result{static_cast<std::int64_t>(initial.low + count * std::min(std::int64_t{0}, step.low)),
                            static_cast<std::int64_t>(initial.high + count * std::max(std::int64_t{0}, step.high)),
                            exponent,
                            true};
        const auto type = program.registerType(loop.accumulator);
        if (!floating(result, type).known)
        {
            return {};
        }
        // The recurrence proof is inductive only if each original add/subtract
        // is exact. Test the wider invariant-plus-step interval as well.
        if (magnitude(result) > kLimit - magnitude(step))
        {
            return {};
        }
        const Bounds next{static_cast<std::int64_t>(result.low + step.low),
                          static_cast<std::int64_t>(result.high + step.high),
                          exponent,
                          true};
        return floating(next, type).known ? result : Bounds{};
    }

    [[nodiscard]] Bounds evaluate(const TypedProgram& program, const IrInstruction& instruction) const noexcept
    {
        const auto type = program.registerType(instruction.result);
        switch (instruction.opcode)
        {
        case IrOpcode::LoadI32:
            if (isUnsignedIntegerType(type))
            {
                if (instruction.unsignedImmediate > static_cast<std::uint64_t>(kLimit))
                {
                    return {};
                }
                const auto value = static_cast<std::int64_t>(instruction.unsignedImmediate);
                return {value, value, 0, true};
            }
            if (instruction.immediate >= -kLimit && instruction.immediate <= kLimit)
            {
                return {instruction.immediate, instruction.immediate, 0, true};
            }
            return {};
        case IrOpcode::LoadFloat:
            return constant(type == ValueType::F32 ? runtime::narrowFloating(instruction.floatImmediate)
                                                   : instruction.floatImmediate);
        case IrOpcode::Move:
            return get(program, instruction.first);
        case IrOpcode::ConvertNumericChecked:
            return isFloatingType(type) ? floating(get(program, instruction.first), type) : Bounds{};
        case IrOpcode::RemainderI32Checked:
        {
            const auto divisor = get(program, instruction.second);
            if (!divisor.known || divisor.exponent != 0 || divisor.low != divisor.high || divisor.low == 0)
            {
                return {};
            }
            const std::int64_t bound = magnitude(divisor) - 1;
            const std::int64_t lowerBound = isSignedIntegerType(type) ? -bound : 0;
            return {lowerBound, bound, 0, true};
        }
        case IrOpcode::DivideFloat:
        {
            auto numerator = get(program, instruction.first);
            const auto divisor = get(program, instruction.second);
            if (!divisor.known || divisor.low != 1 || divisor.high != 1)
            {
                return {};
            }
            // The exact ratio only changes the dyadic exponent. Both the
            // reciprocal and every nonzero result must stay normal and exact.
            numerator.exponent -= divisor.exponent;
            return floating(numerator, type);
        }
        case IrOpcode::AddFloat:
        case IrOpcode::SubtractFloat:
        case IrOpcode::MultiplyFloat:
            break;
        default:
            return {};
        }
        auto left = get(program, instruction.first);
        auto right = get(program, instruction.second);
        if (!left.known || !right.known)
        {
            return {};
        }
        Bounds result;
        result.known = true;
        if (instruction.opcode == IrOpcode::MultiplyFloat)
        {
            if (magnitude(right) != 0 && magnitude(left) > kLimit / magnitude(right))
            {
                return {};
            }
            const std::array<std::int64_t, 4> products{static_cast<std::int64_t>(left.low * right.low),
                                                       static_cast<std::int64_t>(left.low * right.high),
                                                       static_cast<std::int64_t>(left.high * right.low),
                                                       static_cast<std::int64_t>(left.high * right.high)};
            result.low = *std::min_element(products.begin(), products.end());
            result.high = *std::max_element(products.begin(), products.end());
            result.exponent = left.exponent + right.exponent;
        }
        else
        {
            result.exponent = std::min(left.exponent, right.exponent);
            for (auto* value : {&left, &right})
            {
                const std::int32_t shift = value->exponent - result.exponent;
                if (shift > 53 || magnitude(*value) > (kLimit >> shift))
                {
                    return {};
                }
                const std::int64_t factor = std::int64_t{1} << shift;
                value->low *= factor;
                value->high *= factor;
            }
            result.low = instruction.opcode == IrOpcode::AddFloat ? left.low + right.low : left.low - right.high;
            result.high = instruction.opcode == IrOpcode::AddFloat ? left.high + right.high : left.high - right.low;
        }
        return floating(result, type);
    }
};

}
