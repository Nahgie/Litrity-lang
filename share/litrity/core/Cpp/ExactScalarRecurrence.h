#pragma once

#include "Compiler/TypedIR.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <memory_resource>
#include <utility>
#include <vector>

namespace litrity::cpp_detail
{

// Recognize one straight-line counted loop and bound its accumulator writes.
// The integer affine summary additionally proves the body and its sole live-out.
class ExactScalarRecurrence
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
    };

    [[nodiscard]] static Loop select(const TypedProgram& program, const IrFunction& function) noexcept
    {
        return select(program, function, Accumulator::FloatingSum);
    }

    struct AffineRemainder
    {
        IrRegister accumulator = kInvalidIrRegister;
        IrRegister counter = kInvalidIrRegister;
        std::uint32_t multiplier = 0;
        std::uint32_t increment = 0;
        std::uint32_t divisor = 0;
        std::uint64_t remainingMultiplier = 0;
        std::uint64_t remainingIncrement = 0;
    };

    [[nodiscard]] static bool
    hasIntegerRemainder(const TypedProgram& program, const IrFunction& function, AffineRemainder& affine) noexcept
    {
        affine = {};
        return select(program, function, Accumulator::IntegerRemainder, &affine).accumulator != kInvalidIrRegister;
    }

    struct AffineTail
    {
        std::uint32_t multiplier = 0;
        std::uint32_t divisor = 0;
    };

    struct Reduction
    {
        AffineRemainder affine;
        IrFunctionId callee = kInvalidIrFunctionId;
        // Peak callee frames, including the recursive base case. Zero means an arithmetic loop.
        std::uint32_t frames = 0;
        std::uint32_t iterations = 0;

        [[nodiscard]] std::uint32_t incrementAt(std::uint32_t step) const noexcept
        {
            if (frames == 0)
            {
                return affine.increment;
            }
            return frames == 1 ? step : (frames - 1) - step % (frames - 1);
        }
    };

    struct FractionalTransform
    {
        std::uint32_t scale;
        std::uint32_t bias;
        std::uint32_t maximumSeed;
    };

    // Either rounding direction is exact while the numerator error lies in
    // [0, 2^32). A downward slope starts with the largest admissible bias.
    [[nodiscard]] static FractionalTransform
    fractionalTransform(std::uint64_t scale, std::uint64_t bias, std::uint32_t d, std::uint32_t maximum) noexcept
    {
        constexpr auto unit = std::uint64_t{1} << 32;
        const auto roundedScale = (scale * unit + d - 1) / d;
        const auto roundedBias = (bias * unit + d - 1) / d;
        const auto scaleError = roundedScale * d - scale * unit;
        const auto biasError = roundedBias * d - bias * unit;
        if (scaleError == 0)
        {
            return {static_cast<std::uint32_t>(roundedScale), static_cast<std::uint32_t>(roundedBias), maximum};
        }
        const auto upperLimit = std::min<std::uint64_t>(maximum, (unit - 1 - biasError) / scaleError);
        if (upperLimit < maximum)
        {
            const auto highBias = (bias * unit + unit - 1) / d;
            const auto lowerLimit = std::min<std::uint64_t>(maximum, (highBias * d - bias * unit) / (d - scaleError));
            if (lowerLimit > upperLimit)
            {
                return {static_cast<std::uint32_t>(roundedScale - 1), static_cast<std::uint32_t>(highBias),
                        static_cast<std::uint32_t>(lowerLimit)};
            }
        }
        return {static_cast<std::uint32_t>(roundedScale), static_cast<std::uint32_t>(roundedBias),
                static_cast<std::uint32_t>(upperLimit)};
    }

    [[nodiscard]] static FractionalTransform fractionalTransform(const AffineRemainder& a) noexcept
    {
        // Composing the first step with the tail is valid until the first dividend wraps.
        return fractionalTransform(
            a.multiplier * a.remainingMultiplier % a.divisor,
            (a.increment * a.remainingMultiplier + a.remainingIncrement) % a.divisor,
            a.divisor,
            (static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()) - a.increment) / a.multiplier);
    }

    [[nodiscard]] static Reduction publicReduction(const TypedProgram& program, const IrFunction& function) noexcept
    {
        Reduction reduction;
        const auto loop = select(program, function, Accumulator::IntegerRemainder, &reduction.affine, &reduction);
        if (reduction.frames == 0 && reduction.affine.accumulator != kInvalidIrRegister)
        {
            reduction.iterations = static_cast<std::uint32_t>(program.instruction(loop.bound).immediate);
        }
        return reduction;
    }

    [[nodiscard]] static Reduction calls(const TypedProgram& program, const IrFunction& function) noexcept
    {
        Reduction reduction;
        if (program.integerOverflowMode() == IntegerOverflowMode::Wrapping && function.returnType == ValueType::I32 &&
            function.kind == FunctionKind::Ordinary)
        {
            static_cast<void>(select(program, function, Accumulator::Call, nullptr, &reduction));
        }
        return reduction;
    }

    [[nodiscard]] static std::pmr::vector<std::uint64_t> crossingResidues(const Reduction& proof,
                                                                          std::pmr::memory_resource* resource)
    {
        std::pmr::vector<std::uint64_t> crossed(resource);
        const auto k = proof.affine.multiplier;
        const auto d = proof.affine.divisor;
        const auto count = proof.iterations;
        // Cap emitted data at 8 KiB and the number of inverse images visited per function.
        const auto maximumIncrement = proof.frames == 1 && count != 0 ? count - 1 : proof.affine.increment;
        if (k == 0 || count == 0 || d < 2 || d > 65536 ||
            static_cast<std::uint64_t>(count) * (1ULL + maximumIncrement / k) > 32768)
        {
            return crossed;
        }
        // Extended Euclid produces the inverse of k modulo d when it exists.
        std::int64_t a = d, b = k % d, x = 0, y = 1;
        while (b != 0)
        {
            const auto q = a / b;
            a = std::exchange(b, a % b);
            x = std::exchange(y, x - q * y);
        }
        if (a != 1)
        {
            return crossed;
        }
        const auto inverse = static_cast<std::uint64_t>((x + d) % d);
        crossed.resize((d + 63U) / 64U);
        crossed.front() = 1;
        std::uint64_t inversePower = 1, offset = 0;
        for (std::uint32_t i = 1; i < count; ++i)
        {
            // With initial magnitude r, the preceding residue is congruent to
            // offset - k^(i-1)*r. Invert that map only for residues that can cross.
            // A negative representative -v first becomes nonnegative when the increment reaches k*v.
            // A zero remainder is also absorbing for the sign: v=0 catches it at the
            // next step; include the last zero's inverse image below.
            const auto increment = proof.incrementAt(i);
            for (std::uint32_t v = 0; v <= std::min(increment / k, d - 1); ++v)
            {
                const auto original = static_cast<std::uint32_t>(((offset + v) * inversePower) % d);
                crossed[original / 64] |= std::uint64_t{1} << (original % 64);
            }
            inversePower = inversePower * inverse % d;
            offset = (offset * k + increment) % d;
        }
        const auto finalZero = offset * inversePower % d;
        crossed[finalZero / 64] |= std::uint64_t{1} << (finalZero % 64);
        return crossed;
    }

    // Match f(x,n) = n == 0 ? x : f((x*k+n)%d, n-1) on verified plain i32 IR.
    [[nodiscard]] static AffineTail affineTail(const TypedProgram& program, IrFunctionId id) noexcept
    {
        const auto& fn = program.function(id);
        if (program.integerOverflowMode() != IntegerOverflowMode::Wrapping || fn.blockCount != 3 ||
            fn.kind != FunctionKind::Ordinary || fn.isInitializer || fn.parameterCount != 2 ||
            fn.returnType != ValueType::I32 || fn.returnEnumType != kInvalidIrEnumId)
        {
            return {};
        }
        const auto seed = program.parameterRegister(fn.parameterOffset);
        const auto depth = program.parameterRegister(fn.parameterOffset + 1);
        std::array<IrInstructionId, 32> head{};
        std::array<IrInstructionId, 32> base{};
        std::array<IrInstructionId, 32> step{};
        if (collect(program, fn, fn.entryBlock, head) != 4)
        {
            return {};
        }
        const auto& zero = program.instruction(head[0]);
        const auto& equal = program.instruction(head[1]);
        const auto& branch = program.instruction(head[2]);
        const auto& jump = program.instruction(head[3]);
        if (zero.opcode != IrOpcode::LoadI32 || zero.immediate != 0 || equal.opcode != IrOpcode::EqualI32 ||
            equal.first != depth || equal.second != zero.result ||
            program.registerType(equal.result) != ValueType::Bool || branch.opcode != IrOpcode::JumpIfFalse ||
            branch.first != equal.result || jump.opcode != IrOpcode::Jump ||
            collect(program, fn, jump.target, base) != 1 || collect(program, fn, branch.target, step) != 9)
        {
            return {};
        }
        const auto& done = program.instruction(base[0]);
        const auto& factor = program.instruction(step[0]);
        const auto& product = program.instruction(step[1]);
        const auto& sum = program.instruction(step[2]);
        const auto& modulus = program.instruction(step[3]);
        const auto& residue = program.instruction(step[4]);
        const auto& one = program.instruction(step[5]);
        const auto& decrement = program.instruction(step[6]);
        const auto& call = program.instruction(step[7]);
        const auto& result = program.instruction(step[8]);
        if (done.opcode != IrOpcode::Return || done.first != seed || factor.opcode != IrOpcode::LoadI32 ||
            product.opcode != IrOpcode::MultiplyI32Checked || product.first != seed ||
            product.second != factor.result || sum.opcode != IrOpcode::AddI32Checked || sum.first != product.result ||
            sum.second != depth || modulus.opcode != IrOpcode::LoadI32 ||
            residue.opcode != IrOpcode::RemainderI32Checked || residue.first != sum.result ||
            residue.second != modulus.result || one.opcode != IrOpcode::LoadI32 || one.immediate != 1 ||
            decrement.opcode != IrOpcode::SubtractI32Checked || decrement.first != depth ||
            decrement.second != one.result || call.opcode != IrOpcode::Call || call.callee != id ||
            call.argumentCount != 2 || program.callArgument(call.argumentOffset) != residue.result ||
            program.callArgument(call.argumentOffset + 1) != decrement.result || result.opcode != IrOpcode::Return ||
            result.first != call.result || factor.immediate <= 0 || modulus.immediate < 2 ||
            factor.immediate > std::numeric_limits<std::int32_t>::max() ||
            modulus.immediate > std::numeric_limits<std::int32_t>::max())
        {
            return {};
        }
        const std::array values{seed,
                                depth,
                                zero.result,
                                factor.result,
                                product.result,
                                sum.result,
                                modulus.result,
                                residue.result,
                                one.result,
                                decrement.result,
                                call.result};
        for (std::size_t i = 0; i < values.size(); ++i)
        {
            if (program.registerType(values[i]) != ValueType::I32 ||
                program.registerEnumType(values[i]) != kInvalidIrEnumId)
            {
                return {};
            }
            for (std::size_t j = 0; j < i; ++j)
            {
                if (values[i] == values[j])
                {
                    return {};
                }
            }
        }
        const auto k = static_cast<std::uint32_t>(factor.immediate);
        const auto d = static_cast<std::uint32_t>(modulus.immediate);
        if (static_cast<std::uint64_t>(d - 1) * k + 64 > std::numeric_limits<std::int32_t>::max())
        {
            return {};
        }
        return {k, d};
    }

private:
    enum class Accumulator : std::int32_t
    {
        FloatingSum,
        IntegerRemainder,
        Call,
    };

    [[nodiscard]] static Loop select(const TypedProgram& program,
                                     const IrFunction& function,
                                     Accumulator kind,
                                     AffineRemainder* affine = nullptr,
                                     Reduction* calls = nullptr) noexcept
    {
        if (function.blockCount != 5 || function.registerCount > 256)
        {
            return {};
        }
        for (auto index = function.firstRegister; index < function.firstRegister + function.registerCount; ++index)
        {
            const auto type = program.registerType(index);
            const bool allowedFloat = kind == Accumulator::FloatingSum && isFloatingType(type);
            if ((!isIntegerType(type) && !allowedFloat && type != ValueType::Bool) ||
                program.registerEnumType(index) != kInvalidIrEnumId)
            {
                return {};
            }
        }
        std::array<IrInstructionId, 32> entry{};
        std::array<IrInstructionId, 32> header{};
        std::array<IrInstructionId, 32> body{};
        std::array<IrInstructionId, 32> latch{};
        std::array<IrInstructionId, 32> exit{};
        const auto entryCount = collect(program, function, function.entryBlock, entry);
        if (entryCount == 0 || program.instruction(entry[entryCount - 1]).opcode != IrOpcode::Jump)
        {
            return {};
        }
        const auto headerId = program.instruction(entry[entryCount - 1]).target;
        if (collect(program, function, headerId, header) != 4)
        {
            return {};
        }
        const auto& bound = program.instruction(header[0]);
        const auto& compare = program.instruction(header[1]);
        const auto& branch = program.instruction(header[2]);
        const auto& jump = program.instruction(header[3]);
        if (bound.opcode != IrOpcode::LoadI32 || compare.opcode != IrOpcode::LessI32 ||
            compare.second != bound.result || branch.opcode != IrOpcode::JumpIfFalse ||
            branch.first != compare.result || jump.opcode != IrOpcode::Jump)
        {
            return {};
        }
        const auto counter = compare.first;
        const auto counterType = program.registerType(counter);
        if ((counterType != ValueType::I32 && counterType != ValueType::U32) ||
            program.registerType(bound.result) != counterType)
        {
            return {};
        }
        const auto bodyId = jump.target;
        const auto bodyCount = collect(program, function, bodyId, body);
        if (bodyCount < (calls ? 2U : 3U) || program.instruction(body[bodyCount - 1]).opcode != IrOpcode::Jump)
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
        const auto& update = program.instruction(body[bodyCount - 2]);
        const bool direct = calls && update.opcode == IrOpcode::Call;
        if (!direct && bodyCount < 3)
        {
            return {};
        }
        const auto operationIndex = bodyCount - (direct ? 2 : 3);
        const auto& operation = program.instruction(body[operationIndex]);
        if (!direct && (update.opcode != IrOpcode::Move || update.first != operation.result))
        {
            return {};
        }
        if (kind != Accumulator::FloatingSum)
        {
            // The caller separately proves wrapping arithmetic and a positive
            // literal divisor. No floating-point operation is admitted here.
            const bool call = calls && operation.opcode == IrOpcode::Call;
            const bool remainder = affine && operation.opcode == IrOpcode::RemainderI32Checked;
            if (program.registerType(update.result) != ValueType::I32 || (!call && !remainder))
            {
                return {};
            }
        }
        else if (!isFloatingType(program.registerType(update.result)) ||
                 (operation.opcode != IrOpcode::AddFloat && operation.opcode != IrOpcode::SubtractFloat) ||
                 operation.first != update.result || operation.second == update.result)
        {
            return {};
        }
        Loop result{.accumulator = update.result,
                    .step = operation.second,
                    .bound = header[0],
                    .subtract = operation.opcode == IrOpcode::SubtractFloat};
        // Require exactly the two specified definitions of each mutable local.
        // All scratch values define once; parameters and address-taken values
        // are independently excluded by ExactScalarPlan's definition counts.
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
                if (value.result != kInvalidIrRegister &&
                    ++definitions[value.result - function.firstRegister] >
                        (value.result == result.accumulator || value.result == counter ? 2U : 1U))
                {
                    return {};
                }
                const bool terminator = id == program.block(blocks[block]).lastInstruction || id == header[2];
                if (!terminator && !pure(value.opcode) && !(calls && id == body[operationIndex]))
                {
                    return {};
                }
                if (value.result == result.accumulator)
                {
                    ++accumulatorWrites;
                    const auto load = kind == Accumulator::FloatingSum ? IrOpcode::LoadFloat : IrOpcode::LoadI32;
                    if (block == 0 && (value.opcode == IrOpcode::Move || value.opcode == load))
                    {
                        result.initial = id;
                    }
                    else if (id != body[bodyCount - 2])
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
        if (accumulatorWrites != 2 || counterWrites != 2 || result.initial == kInvalidIrInstructionId ||
            result.counterInitial == kInvalidIrInstructionId)
        {
            return {};
        }
        if (calls && operation.opcode == IrOpcode::Call && operationIndex <= 1 && exitCount == 1 &&
            program.instruction(exit[0]).first == result.accumulator && counterType == ValueType::I32 &&
            bound.immediate > 0 && bound.immediate <= 4096 && operation.argumentCount == 2 &&
            program.callArgument(operation.argumentOffset) == result.accumulator)
        {
            *calls = callReduction(program,
                                   operation,
                                   result.accumulator,
                                   counter,
                                   static_cast<std::uint32_t>(bound.immediate),
                                   operationIndex == 1 ? &program.instruction(body[0]) : nullptr);
        }
        else if (affine && operation.opcode == IrOpcode::RemainderI32Checked && bodyCount == 8 && exitCount == 1 &&
                 program.instruction(exit[0]).first == result.accumulator && counterType == ValueType::I32 &&
                 bound.immediate >= 2 && bound.immediate <= std::numeric_limits<std::int32_t>::max())
        {
            *affine = affineRemainder(program, body, counter, static_cast<std::uint32_t>(bound.immediate));
        }
        return result;
    }

    // Recognize the pure leaf (x * k + salt) % d. Verify the complete callee,
    // including all scratch registers, before removing a logical invocation.
    [[nodiscard]] static AffineTail affineLeaf(const TypedProgram& program, IrFunctionId id) noexcept
    {
        const auto& fn = program.function(id);
        std::array<IrInstructionId, 32> body{};
        if (fn.kind != FunctionKind::Ordinary || fn.blockCount != 1 || fn.parameterCount != 2 ||
            fn.returnType != ValueType::I32 || collect(program, fn, fn.entryBlock, body) != 6)
        {
            return {};
        }
        const auto seed = program.parameterRegister(fn.parameterOffset);
        const auto salt = program.parameterRegister(fn.parameterOffset + 1);
        const auto& factor = program.instruction(body[0]);
        const auto& product = program.instruction(body[1]);
        const auto& add = program.instruction(body[2]);
        const auto& divisor = program.instruction(body[3]);
        const auto& mod = program.instruction(body[4]);
        const auto& ret = program.instruction(body[5]);
        if (factor.opcode != IrOpcode::LoadI32 || divisor.opcode != IrOpcode::LoadI32 || factor.immediate <= 0 ||
            factor.immediate > std::numeric_limits<std::int32_t>::max() || divisor.immediate < 2 ||
            divisor.immediate > std::numeric_limits<std::int32_t>::max() ||
            product.opcode != IrOpcode::MultiplyI32Checked || product.first != seed ||
            product.second != factor.result || add.opcode != IrOpcode::AddI32Checked || add.first != product.result ||
            add.second != salt || mod.opcode != IrOpcode::RemainderI32Checked || mod.first != add.result ||
            mod.second != divisor.result || ret.opcode != IrOpcode::Return || ret.first != mod.result)
        {
            return {};
        }
        const std::array regs{seed, salt, factor.result, product.result, add.result, divisor.result, mod.result};
        for (std::size_t i = 0; i < regs.size(); ++i)
        {
            if (program.registerType(regs[i]) != ValueType::I32 ||
                program.registerEnumType(regs[i]) != kInvalidIrEnumId ||
                std::find(regs.begin(), regs.begin() + i, regs[i]) != regs.begin() + i)
            {
                return {};
            }
        }
        return {static_cast<std::uint32_t>(factor.immediate), static_cast<std::uint32_t>(divisor.immediate)};
    }

    [[nodiscard]] static Reduction callReduction(const TypedProgram& program,
                                                 const IrInstruction& call,
                                                 IrRegister accumulator,
                                                 IrRegister counter,
                                                 std::uint32_t count,
                                                 const IrInstruction* depth) noexcept
    {
        const auto salt = program.callArgument(call.argumentOffset + 1);
        if (depth ? depth->opcode != IrOpcode::LoadI32 || depth->result != salt || depth->immediate < 1 ||
                        depth->immediate > 64
                  : salt != counter)
        {
            return {};
        }
        const auto steps = depth ? static_cast<std::uint32_t>(depth->immediate) : 1U;
        // Bound compiler work and prove every dividend after the first fits i32.
        const auto form = depth ? affineTail(program, call.callee) : affineLeaf(program, call.callee);
        if (form.multiplier == 0 || steps * count > 4096 ||
            static_cast<std::uint64_t>(form.divisor - 1) * form.multiplier + (depth ? steps : count - 1) >
                std::numeric_limits<std::int32_t>::max())
        {
            return {};
        }
        std::uint64_t scale = 1;
        std::uint64_t offset = 0;
        for (std::uint32_t i = 1; i < steps * count; ++i)
        {
            scale = scale * form.multiplier % form.divisor;
            offset = (offset * form.multiplier + (depth ? steps - i % steps : i)) % form.divisor;
        }
        return {{accumulator, counter, form.multiplier, depth ? steps : 0U, form.divisor, scale, offset},
                call.callee,
                depth ? steps + 1 : 1U,
                steps * count};
    }

    [[nodiscard]] static AffineRemainder affineRemainder(const TypedProgram& program,
                                                         const std::array<IrInstructionId, 32>& body,
                                                         IrRegister counter,
                                                         std::uint32_t limit) noexcept
    {
        const auto& factor = program.instruction(body[0]);
        const auto& multiply = program.instruction(body[1]);
        const auto& bias = program.instruction(body[2]);
        const auto& add = program.instruction(body[3]);
        const auto& divisor = program.instruction(body[4]);
        const auto& remainder = program.instruction(body[5]);
        const auto accumulator = program.instruction(body[6]).result;
        const auto literal = [&](const IrInstruction& op)
        {
            return op.opcode == IrOpcode::LoadI32 && program.registerType(op.result) == ValueType::I32 &&
                   op.immediate >= 0 && op.immediate <= std::numeric_limits<std::int32_t>::max();
        };
        if (!literal(factor) || !literal(bias) || !literal(divisor) || divisor.immediate == 0 ||
            multiply.opcode != IrOpcode::MultiplyI32Checked || multiply.first != accumulator ||
            multiply.second != factor.result || add.opcode != IrOpcode::AddI32Checked || add.first != multiply.result ||
            add.second != bias.result || remainder.first != add.result || remainder.second != divisor.result ||
            program.registerType(multiply.result) != ValueType::I32 ||
            program.registerType(add.result) != ValueType::I32 ||
            program.registerType(remainder.result) != ValueType::I32)
        {
            return {};
        }
        const auto m = static_cast<std::uint32_t>(factor.immediate);
        const auto b = static_cast<std::uint32_t>(bias.immediate);
        const auto d = static_cast<std::uint32_t>(divisor.immediate);
        // After a nonnegative first dividend, each remainder lies in [0,d).
        // Prove every subsequent multiplication and addition stays in signed i32.
        if (static_cast<std::uint64_t>(d - 1) * m + b > std::numeric_limits<std::int32_t>::max())
        {
            return {};
        }
        std::uint64_t scale = 1;
        std::uint64_t offset = 0;
        std::uint64_t stepScale = m;
        std::uint64_t stepOffset = b;
        // Compose x -> m*x+b modulo d by squaring at emission time. Each
        // product has at most two signed-i32-sized nonnegative factors.
        for (auto remaining = limit - 1; remaining != 0; remaining >>= 1)
        {
            if ((remaining & 1U) != 0)
            {
                scale = (scale * stepScale) % d;
                offset = (offset * stepScale + stepOffset) % d;
            }
            stepOffset = (stepOffset * stepScale + stepOffset) % d;
            stepScale = (stepScale * stepScale) % d;
        }
        return {accumulator, counter, m, b, d, scale, offset};
    }

    [[nodiscard]] static std::size_t collect(const TypedProgram& program,
                                             const IrFunction& function,
                                             IrBlockId block,
                                             std::array<IrInstructionId, 32>& output) noexcept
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

}
