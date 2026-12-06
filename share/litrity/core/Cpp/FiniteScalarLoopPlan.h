#pragma once

#include "Compiler/TypedIR.h"
#include "Cpp/ComplexLocalPlan.h"
#include "Cpp/ExactScalarPlan.h"
#include "Cpp/FloatingMagnitudeBounds.h"

#include <cstdint>
#include <array>
#include <algorithm>
#include <bit>
#include <bitset>
#include <limits>
#include <memory_resource>
#include <span>
#include <stop_token>
#include <vector>
#include "Runtime/FloatingArithmetic.h"
#include "Runtime/LibraryOperation.h"

namespace litrity::cpp_detail
{

// Recognize one straight-line counted loop with an independent accumulator step.
// The subsequent invariant proof does not depend on the iteration count.
class FiniteScalarLoopPattern
{
public:
    struct Loop
    {
        IrRegister accumulator = kInvalidIrRegister;
        IrRegister step = kInvalidIrRegister;
        IrInstructionId initial = kInvalidIrInstructionId;
        IrInstructionId counterInitial = kInvalidIrInstructionId;
        IrInstructionId bound = kInvalidIrInstructionId;
        bool subtract = false;
        IrRegister counter = kInvalidIrRegister;
        IrRegister boundRegister = kInvalidIrRegister;
        IrInstructionId sum = kInvalidIrInstructionId;
        std::array<IrBlockId, 5> blocks{};
    };

    [[nodiscard]] static Loop
    select(const TypedProgram& program, const IrFunction& function, bool complexLocals = false) noexcept
    {
        if (function.blockCount != 5 || function.registerCount > 256)
        {
            return {};
        }
        for (auto index = function.firstRegister; index < function.firstRegister + function.registerCount; ++index)
        {
            const auto type = program.registerType(index);
            if ((!isIntegerType(type) && !isFloatingType(type) && type != ValueType::Bool &&
                 !(complexLocals && type == ValueType::Struct)) ||
                program.registerEnumType(index) != kInvalidIrEnumId)
            {
                return {};
            }
        }
        std::array<IrInstructionId, 32> entry{};
        std::array<IrInstructionId, 32> header{};
        std::array<IrInstructionId, 64> body{};
        std::array<IrInstructionId, 32> latch{};
        std::array<IrInstructionId, 32> exit{};
        const auto entryCount = collect(program, function, function.entryBlock, entry);
        if (entryCount == 0 || program.instruction(entry[entryCount - 1]).opcode != IrOpcode::Jump)
        {
            return {};
        }
        const auto headerId = program.instruction(entry[entryCount - 1]).target;
        const auto headerCount = collect(program, function, headerId, header);
        if (headerCount != 3 && headerCount != 4)
        {
            return {};
        }
        const auto offset = headerCount - 3;
        const auto& compare = program.instruction(header[offset]);
        const auto& branch = program.instruction(header[offset + 1]);
        const auto& jump = program.instruction(header[offset + 2]);
        if (compare.opcode != IrOpcode::LessI32 || branch.opcode != IrOpcode::JumpIfFalse ||
            branch.first != compare.result || jump.opcode != IrOpcode::Jump)
        {
            return {};
        }
        if (offset != 0)
        {
            const auto& bound = program.instruction(header[0]);
            if (bound.opcode != IrOpcode::LoadI32 || compare.second != bound.result)
            {
                return {};
            }
        }
        const auto counter = compare.first;
        const auto counterType = program.registerType(counter);
        if ((counterType != ValueType::I32 && counterType != ValueType::U32) ||
            program.registerType(compare.second) != counterType)
        {
            return {};
        }
        const auto bodyId = jump.target;
        const auto bodyCount = collect(program, function, bodyId, std::span{body}.first(complexLocals ? 64 : 32));
        if (bodyCount < 3 || program.instruction(body[bodyCount - 1]).opcode != IrOpcode::Jump)
        {
            return {};
        }
        const auto latchId = program.instruction(body[bodyCount - 1]).target;
        const auto latchCount = collect(program, function, latchId, latch);
        if (latchCount != 4 && latchCount != 5)
        {
            return {};
        }
        const auto& one = program.instruction(latch[latchCount - 4]);
        const auto& add = program.instruction(latch[latchCount - 3]);
        const auto& advance = program.instruction(latch[latchCount - 2]);
        const auto& back = program.instruction(latch[latchCount - 1]);
        if (one.opcode != IrOpcode::LoadI32 ||
            (counterType == ValueType::I32 ? one.immediate != 1 : one.unsignedImmediate != 1) ||
            add.opcode != IrOpcode::AddI32Checked || add.first != counter || add.second != one.result ||
            advance.opcode != IrOpcode::Move || advance.first != add.result || advance.result != counter ||
            back.opcode != IrOpcode::Jump || back.target != headerId)
        {
            return {};
        }
        if (latchCount == 5)
        {
            const auto& old = program.instruction(latch[0]);
            if (old.opcode != IrOpcode::Move || old.first != counter)
            {
                return {};
            }
        }
        const auto exitId = branch.target;
        const auto exitCount = collect(program, function, exitId, exit);
        if (exitCount == 0 || program.instruction(exit[exitCount - 1]).opcode != IrOpcode::Return)
        {
            return {};
        }
        const std::array blocks{function.entryBlock, headerId, bodyId, latchId, exitId};
        for (std::size_t index = 0; index < blocks.size(); ++index)
        {
            for (std::size_t other = 0; other < index; ++other)
            {
                if (blocks[index] == blocks[other])
                {
                    return {};
                }
            }
        }
        auto bodyEnd = bodyCount - 1;
        while (complexLocals && bodyEnd > 2 &&
               program.instruction(body[bodyEnd - 1]).opcode == IrOpcode::EndValueLifetime)
        {
            --bodyEnd;
        }
        const auto updateId = body[bodyEnd - 1];
        const auto sumId = body[bodyEnd - 2];
        const auto& update = program.instruction(updateId);
        const auto& sum = program.instruction(sumId);
        if (update.opcode != IrOpcode::Move || !isFloatingType(program.registerType(update.result)) ||
            update.first != sum.result || (sum.opcode != IrOpcode::AddFloat && sum.opcode != IrOpcode::SubtractFloat) ||
            sum.first != update.result || sum.second == update.result)
        {
            return {};
        }
        Loop result{.accumulator = update.result,
                    .step = sum.second,
                    .bound = offset == 0 ? kInvalidIrInstructionId : header[0],
                    .subtract = sum.opcode == IrOpcode::SubtractFloat,
                    .counter = counter,
                    .boundRegister = compare.second,
                    .sum = sumId,
                    .blocks = blocks};
        // Require exactly the two specified definitions of each mutable local.
        // All scratch values define once. Parameters cannot be overwritten, and
        // the admitted operation set has no address-taking instruction.
        std::uint32_t accumulatorWrites = 0;
        std::uint32_t counterWrites = 0;
        std::array<std::uint32_t, 256> definitions{};
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            ++definitions[program.parameterRegister(function.parameterOffset + index) - function.firstRegister];
        }
        for (std::size_t block = 0; block < blocks.size(); ++block)
        {
            for (auto id = program.block(blocks[block]).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                const auto& value = program.instruction(id);
                if (value.global != kInvalidIrGlobalId)
                {
                    return {};
                }
                if (block == 2 && id != result.sum &&
                    (value.first == result.accumulator || value.second == result.accumulator ||
                     value.third == result.accumulator))
                {
                    return {};
                }
                if (block == 2 && (value.opcode == IrOpcode::LibraryCall || value.opcode == IrOpcode::MakeStruct))
                {
                    for (std::uint32_t argument = 0; argument < value.argumentCount; ++argument)
                    {
                        if (program.callArgument(value.argumentOffset + argument) == result.accumulator)
                        {
                            return {};
                        }
                    }
                }
                if (value.result != kInvalidIrRegister &&
                    ++definitions[value.result - function.firstRegister] >
                        (value.result == result.accumulator || value.result == counter ? 2U : 1U))
                {
                    return {};
                }
                const bool terminator = id == program.block(blocks[block]).lastInstruction || id == header[offset + 1];
                const bool localPair = complexLocals && (value.opcode == IrOpcode::MakeStruct ||
                                                         value.opcode == IrOpcode::LoadStructField ||
                                                         value.opcode == IrOpcode::EndValueLifetime);
                if (!terminator && !localPair && !pure(value.opcode))
                {
                    return {};
                }
                if (value.result == result.accumulator)
                {
                    ++accumulatorWrites;
                    if (block == 0 && (value.opcode == IrOpcode::Move || value.opcode == IrOpcode::LoadFloat))
                    {
                        result.initial = id;
                    }
                    else if (id != updateId)
                    {
                        return {};
                    }
                }
                if (value.result == counter)
                {
                    ++counterWrites;
                    if (block == 0 && (value.opcode == IrOpcode::Move || value.opcode == IrOpcode::LoadI32))
                    {
                        result.counterInitial = id;
                    }
                    else if (id != latch[latchCount - 2])
                    {
                        return {};
                    }
                }
            }
        }
        return accumulatorWrites == 2 && counterWrites == 2 && result.initial != kInvalidIrInstructionId &&
                       result.counterInitial != kInvalidIrInstructionId
                   ? result
                   : Loop{};
    }

private:
    [[nodiscard]] static std::size_t collect(const TypedProgram& program,
                                             const IrFunction& function,
                                             IrBlockId block,
                                             std::span<IrInstructionId> output) noexcept
    {
        if (block < function.firstBlock || block - function.firstBlock >= function.blockCount ||
            !program.block(block).reachable)
        {
            return 0;
        }
        std::size_t count = 0;
        for (auto id = program.block(block).firstInstruction; id != kInvalidIrInstructionId;
             id = program.instruction(id).next)
        {
            if (count == output.size())
            {
                return 0;
            }
            output[count++] = id;
        }
        return count;
    }

    [[nodiscard]] static bool pure(IrOpcode opcode) noexcept
    {
        switch (opcode)
        {
        case IrOpcode::LibraryCall:
        case IrOpcode::LoadI32:
        case IrOpcode::LoadBool:
        case IrOpcode::LoadFloat:
        case IrOpcode::Move:
        case IrOpcode::AddI32Checked:
        case IrOpcode::SubtractI32Checked:
        case IrOpcode::MultiplyI32Checked:
        case IrOpcode::DivideI32Checked:
        case IrOpcode::RemainderI32Checked:
        case IrOpcode::NegateI32Checked:
        case IrOpcode::ConvertNumericChecked:
        case IrOpcode::ConvertIntegerChecked:
        case IrOpcode::LessI32:
        case IrOpcode::AddFloat:
        case IrOpcode::SubtractFloat:
        case IrOpcode::MultiplyFloat:
        case IrOpcode::DivideFloat:
        case IrOpcode::NegateFloat:
            return true;
        default:
            return false;
        }
    }
};

// Successful guarded entry supplies finite parameter
// bounds; all original domain errors, work charges and fenv scopes remain.
class FiniteScalarLoopPlan : private FloatingMagnitudeBounds
{
public:
    static constexpr std::int32_t kNoGuard = std::numeric_limits<std::int32_t>::min();

    explicit FiniteScalarLoopPlan(std::pmr::memory_resource* resource)
        : values_(resource)
        , parameters_(resource)
        , safe_(resource)
    {
    }

    [[nodiscard]] bool prepare(const TypedProgram& program, IrFunctionId id, const std::stop_token& stop)
    {
        enabled_ = false;
        first_ = kInvalidIrRegister;
        values_.clear();
        parameters_.clear();
        safe_.clear();
        if (stop.stop_requested())
        {
            return false;
        }
        const auto& function = program.function(id);
        if (function.kind != FunctionKind::Ordinary || function.isInitializer || function.registerCount > 256 ||
            function.parameterCount > function.registerCount || !isFloatingType(function.returnType))
        {
            return true;
        }
        const auto loop = FiniteScalarLoopPattern::select(program, function);
        if (loop.accumulator == kInvalidIrRegister)
        {
            return !stop.stop_requested();
        }
        first_ = function.firstRegister;
        values_.resize(function.registerCount);
        safe_.resize(function.registerCount, false);
        parameters_.resize(function.parameterCount, kNoGuard);
        bool dynamicBound = loop.bound != kInvalidIrInstructionId;
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            const auto reg = program.parameterRegister(function.parameterOffset + index);
            const auto type = program.registerType(reg);
            if (isFloatingType(type))
            {
                parameters_[index] = type == ValueType::F32 ? 32 : 256;
                put(reg, {parameters_[index], true, false});
            }
            else
            {
                put(reg, integerBound(type));
            }
            dynamicBound |= reg == loop.boundRegister;
        }
        if (!dynamicBound)
        {
            return true;
        }
        // First pass learns an independent per-step bound. The unknown
        // accumulator cannot be consumed before the selected final update.
        Bound initialCounter;
        for (std::size_t block = 0; block < loop.blocks.size(); ++block)
        {
            if (block == 1)
            {
                put(loop.counter, integerBound(program.registerType(loop.counter)));
            }
            for (auto instruction = program.block(loop.blocks[block]).firstInstruction;
                 instruction != kInvalidIrInstructionId;
                 instruction = program.instruction(instruction).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& value = program.instruction(instruction);
                if (value.opcode == IrOpcode::LibraryCall && !scalarMath(program, value))
                {
                    return true;
                }
                if (instruction == loop.sum || value.result == loop.accumulator || value.result == loop.counter)
                {
                    if (instruction == loop.initial || instruction == loop.counterInitial)
                    {
                        put(value.result, evaluate(program, value));
                        if (instruction == loop.counterInitial)
                        {
                            initialCounter = get(loop.counter);
                        }
                    }
                    continue;
                }
                if (contains(value.result))
                {
                    put(value.result, evaluate(program, value));
                }
            }
        }
        const auto initial = get(loop.accumulator);
        const auto step = get(loop.step);
        if (!initial.known || !initialCounter.zero || !step.known)
        {
            return true;
        }
        const auto type = program.registerType(loop.accumulator);
        const auto invariant = accumulatorBound(initial, step, type);
        if (!finite(invariant, type))
        {
            return true;
        }
        put(loop.accumulator, invariant);
        for (std::size_t block = 0; block < loop.blocks.size(); ++block)
        {
            for (auto instruction = program.block(loop.blocks[block]).firstInstruction;
                 instruction != kInvalidIrInstructionId;
                 instruction = program.instruction(instruction).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& value = program.instruction(instruction);
                if (instruction == loop.initial || value.result == loop.accumulator || value.result == loop.counter)
                {
                    continue;
                }
                if (!contains(value.result))
                {
                    continue;
                }
                const auto result = evaluate(program, value);
                put(value.result, result);
                if (value.opcode == IrOpcode::AddFloat || value.opcode == IrOpcode::SubtractFloat ||
                    value.opcode == IrOpcode::MultiplyFloat)
                {
                    safe_[value.result - first_] = result.known;
                }
            }
        }
        // The recurrence sum uses the independently proved invariant even
        // when the final Move would otherwise make its register look unknown.
        const auto& sum = program.instruction(loop.sum);
        safe_[sum.result - first_] = evaluate(program, sum).known;
        if (stop.stop_requested())
        {
            return false;
        }
        enabled_ = safe_[sum.result - first_] != 0;
        return true;
    }

    // The caller has certified closed, fully initialized local pairs. Track a bound on
    // both components and whether a denominator has a component of magnitude at least one.
    [[nodiscard]] bool prepareComplexInputs(const TypedProgram& program,
                                            const IrFunction& function,
                                            const ExactScalarPlan& exact,
                                            const std::stop_token& stop)
    {
        first_ = function.firstRegister;
        values_.assign(function.registerCount, {});
        parameters_.assign(function.parameterCount, kNoGuard);
        safe_.assign(function.registerCount, false);
        enabled_ = false;
        std::bitset<ComplexLocalPlan::kRegisters> unitDenominators;
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            const auto reg = program.parameterRegister(function.parameterOffset + index);
            const auto type = program.registerType(reg);
            if (isFloatingType(type) && exact.singleDefinition(reg))
            {
                parameters_[index] = type == ValueType::F32 ? 32 : 256;
                put(reg, {parameters_[index], true, false});
            }
        }
        for (std::uint32_t block = 0; block < function.blockCount; ++block)
        {
            const auto& source = program.block(function.firstBlock + block);
            if (!source.reachable)
            {
                continue;
            }
            for (auto id = source.firstInstruction; id != kInvalidIrInstructionId; id = program.instruction(id).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& op = program.instruction(id);
                if (!exact.singleDefinition(op.result))
                {
                    continue;
                }
                if (program.registerType(op.result) == ValueType::Struct)
                {
                    recordComplexBounds(program, op, exact, unitDenominators);
                    continue;
                }
                auto bound = evaluate(program, op);
                if (op.opcode == IrOpcode::LoadStructField)
                {
                    bound = get(op.first);
                }
                if (op.opcode == IrOpcode::DivideFloat && exact.exact(op))
                {
                    bound = get(op.first);
                    bound.exponent += exact.reciprocalExponent(program, op);
                    bound = rounded(bound, program.registerType(op.result));
                }
                put(op.result, bound);
                if (bound.known && !exact.exact(op) &&
                    (op.opcode == IrOpcode::AddFloat || op.opcode == IrOpcode::SubtractFloat ||
                     op.opcode == IrOpcode::MultiplyFloat))
                {
                    safe_[op.result - first_] = true;
                    enabled_ = true;
                }
            }
        }
        const auto loop = FiniteScalarLoopPattern::select(program, function, true);
        if (loop.sum != kInvalidIrInstructionId)
        {
            const auto initial = evaluate(program, program.instruction(loop.initial));
            const auto step = get(loop.step);
            const auto type = program.registerType(loop.accumulator);
            if (finite(accumulatorBound(initial, step, type), type))
            {
                safe_[program.instruction(loop.sum).result - first_] = true;
                enabled_ = true;
            }
        }
        return true;
    }

    [[nodiscard]] bool enabled() const noexcept
    {
        return enabled_;
    }

    [[nodiscard]] std::int32_t parameterExponent(std::uint32_t index) const noexcept
    {
        return enabled_ && index < parameters_.size() ? parameters_[index] : kNoGuard;
    }

    [[nodiscard]] bool safe(const IrInstruction& instruction) const noexcept
    {
        return enabled_ && contains(instruction.result) && safe_[instruction.result - first_] != 0 &&
               (instruction.opcode == IrOpcode::AddFloat || instruction.opcode == IrOpcode::SubtractFloat ||
                instruction.opcode == IrOpcode::MultiplyFloat);
    }

private:
    std::pmr::vector<Bound> values_;
    std::pmr::vector<std::int32_t> parameters_;
    std::pmr::vector<std::uint8_t> safe_;
    IrRegister first_ = kInvalidIrRegister;
    bool enabled_ = false;

    [[nodiscard]] bool contains(IrRegister reg) const noexcept
    {
        return reg >= first_ && reg - first_ < values_.size();
    }

    [[nodiscard]] Bound get(IrRegister reg) const noexcept
    {
        return contains(reg) ? values_[reg - first_] : Bound{};
    }

    void put(IrRegister reg, Bound value) noexcept
    {
        if (contains(reg))
        {
            values_[reg - first_] = value;
        }
    }

    void recordComplexBounds(const TypedProgram& program,
                             const IrInstruction& op,
                             const ExactScalarPlan& exact,
                             std::bitset<ComplexLocalPlan::kRegisters>& unitDenominators) noexcept
    {
        const auto kind = program.structType(program.registerStructType(op.result)).libraryKind;
        if (kind != runtime::LibraryStructKind::Complex32 && kind != runtime::LibraryStructKind::Complex64)
        {
            return;
        }
        const auto index = op.result - first_;
        switch (op.opcode)
        {
        case IrOpcode::MakeStruct:
        {
            const auto re = program.callArgument(op.argumentOffset);
            const auto im = program.callArgument(op.argumentOffset + 1);
            put(op.result, sum(get(re), get(im)));
            unitDenominators[index] = exact.magnitudeAtLeastOne(program, re) || exact.magnitudeAtLeastOne(program, im);
            break;
        }
        case IrOpcode::Move:
            put(op.result, get(op.first));
            unitDenominators[index] = unitDenominators[op.first - first_];
            break;
        case IrOpcode::LibraryCall:
            if (op.fieldIndex == static_cast<std::uint32_t>(runtime::LibraryOperation::ComplexDivide))
            {
                const auto left = get(program.callArgument(op.argumentOffset));
                const auto right = program.callArgument(op.argumentOffset + 1);
                if (get(right).known && unitDenominators[right - first_])
                {
                    // |z/w| <= |z| for |w| >= 1. Twice the component bound covers |z|,
                    // and rounding cannot cross this representable power of two.
                    const auto component =
                        kind == runtime::LibraryStructKind::Complex32 ? ValueType::F32 : ValueType::F64;
                    put(op.result, rounded(sum(left, left), component));
                }
            }
            break;
        default:
            break;
        }
    }

    [[nodiscard]] static Bound integerConstant(std::uint64_t magnitude) noexcept
    {
        return magnitude == 0 ? Bound{0, true, true}
                              : Bound{static_cast<std::int32_t>(std::bit_width(magnitude - 1)), true, false};
    }

    [[nodiscard]] static Bound accumulatorBound(Bound initial, Bound step, ValueType type) noexcept
    {
        if (!initial.known || !step.known)
        {
            return {};
        }
        if (step.zero)
        {
            return initial;
        }
        // RN-even at R=2^H cannot cross R when |step| <= 2^(H-p).
        // Monotonicity makes [-R,R] inductive for every iteration count.
        const auto precision = type == ValueType::F32 ? 24 : 53;
        return {std::max(initial.zero ? step.exponent : initial.exponent, step.exponent + precision), true, false};
    }

    [[nodiscard]] static std::int32_t ceilingDivide(std::int32_t exponent, std::int32_t divisor) noexcept
    {
        return exponent / divisor + (exponent > 0 && exponent % divisor != 0 ? 1 : 0);
    }

    [[nodiscard]] static bool scalarMath(const TypedProgram& program, const IrInstruction& value) noexcept
    {
        const auto* signature = runtime::librarySignature(value.fieldIndex);
        return signature != nullptr && signature->scope == "math" &&
               (signature->arguments == runtime::LibraryArguments::Floating ||
                signature->arguments == runtime::LibraryArguments::Numeric ||
                signature->arguments == runtime::LibraryArguments::Integer) &&
               value.argumentCount <= 3 && value.argumentCount == signature->argumentCount &&
               value.result != kInvalidIrRegister &&
               (isFloatingType(program.registerType(value.result)) ||
                isIntegerType(program.registerType(value.result)) ||
                program.registerType(value.result) == ValueType::Bool);
    }

    [[nodiscard]] Bound math(const TypedProgram& program, const IrInstruction& instruction) const noexcept
    {
        const auto type = program.registerType(instruction.result);
        if (!isFloatingType(type))
        {
            return integerBound(type);
        }
        std::array<Bound, 3> inputs{{{0, true, true}, {0, true, true}, {0, true, true}}};
        for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
        {
            inputs[index] = get(program.callArgument(instruction.argumentOffset + index));
            if (!inputs[index].known)
            {
                return {};
            }
        }
        const auto a = inputs[0];
        const auto b = inputs[1];
        const auto c = inputs[2];
        using runtime::LibraryOperation;
        switch (static_cast<LibraryOperation>(instruction.fieldIndex))
        {
        case LibraryOperation::MathClamp:
            return sum(a, sum(b, c));
        case LibraryOperation::MathMidpoint:
            return {std::max(a.exponent, b.exponent), true, a.zero && b.zero};
        case LibraryOperation::MathCopySign:
            return a;
        case LibraryOperation::MathFmod:
            return b;
        case LibraryOperation::MathRemainder:
            return {b.exponent - 1, true, b.zero};
        case LibraryOperation::MathFma:
            return sum(product(a, b), c);
        case LibraryOperation::MathLerp:
            return sum(a, product(c, sum(a, b)));
        case LibraryOperation::MathHypot2:
        case LibraryOperation::MathHypot3:
            return {std::max({a.exponent, b.exponent, c.exponent}) + 1, true, a.zero && b.zero && c.zero};
        case LibraryOperation::MathSqrt:
            return {ceilingDivide(a.exponent, 2), true, a.zero};
        case LibraryOperation::MathCbrt:
            return {ceilingDivide(a.exponent, 3) + 1, true, a.zero};
        case LibraryOperation::MathLog:
        case LibraryOperation::MathLog1p:
            return {type == ValueType::F32 ? 7 : 10, true, false};
        case LibraryOperation::MathLog2:
            return {type == ValueType::F32 ? 8 : 11, true, false};
        case LibraryOperation::MathLog10:
            return {type == ValueType::F32 ? 6 : 9, true, false};
        case LibraryOperation::MathSin:
        case LibraryOperation::MathCos:
        case LibraryOperation::MathAsin:
        case LibraryOperation::MathAtan:
            return {1, true, false};
        case LibraryOperation::MathAcos:
        case LibraryOperation::MathAtan2:
            return {2, true, false};
        case LibraryOperation::MathTan:
            // The certified finite-domain phase distance exceeds 2^-82.
            // The composed tangent bound is below 2^84, including rounding.
            return {85, true, false};
        default:
            return {};
        }
    }

    [[nodiscard]] Bound evaluate(const TypedProgram& program, const IrInstruction& value) const noexcept
    {
        if (!contains(value.result))
        {
            return {};
        }
        const auto type = program.registerType(value.result);
        const auto a = get(value.first);
        const auto b = get(value.second);
        if (isIntegerType(type) || type == ValueType::Bool)
        {
            if (value.opcode == IrOpcode::LoadI32)
            {
                const auto raw = static_cast<std::uint64_t>(value.immediate);
                return integerConstant(isUnsignedIntegerType(type) ? value.unsignedImmediate
                                       : value.immediate < 0       ? std::uint64_t{0} - raw
                                                                   : raw);
            }
            if (value.opcode == IrOpcode::Move)
            {
                return a;
            }
            if (value.opcode == IrOpcode::RemainderI32Checked && b.known)
            {
                return b;
            }
            return integerBound(type);
        }
        return value.opcode == IrOpcode::LibraryCall ? rounded(math(program, value), type)
                                                     : evaluateFloating(value, type, a, b);
    }
};

}
