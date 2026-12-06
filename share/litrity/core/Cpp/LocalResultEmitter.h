#pragma once

#include "Cpp/AppendReductionEmitter.h"
#include "Cpp/ExactScalarRecurrence.h"
#include "Cpp/FixedCycleReduction.h"
#include "Cpp/ScalarAggregatePlan.h"
#include "Cpp/SplitReductionPlan.h"
#include "Runtime/CallLimits.h"

#include <array>
#include <bit>
#include <bitset>
#include <limits>
#include <optional>

namespace litrity::cpp_detail
{
// A total, bounded projection touches only input and static constants after public admission.
// Partial projections are evaluated first and need an engaged result before taking that snapshot.
template <typename Writer> class LocalResultEmitter
{
public:
    explicit LocalResultEmitter(Writer& writer)
        : w_(writer)
        , p_(writer.program_)
        , f_(p_.function(writer.function_))
    {
    }

    // A private uniformly initialized array is updated by its loop counter.
    // Only the residue class of the final read contributes to the result.
    bool uniqueSlot(bool publish)
    {
        using Op = IrOpcode;
        using Type = ValueType;
        const auto extent = w_.localUniqueArrays_.capacity();
        if (extent == 0 || f_.blockCount != 5 || f_.parameterCount != 1 || f_.returnType != Type::I32 ||
            f_.returnEnumType != kInvalidIrEnumId ||
            p_.arrayType(w_.localUniqueArrays_.arrayType()).element.type != Type::I32 ||
            p_.arrayType(w_.localUniqueArrays_.arrayType()).element.enumType != kInvalidIrEnumId)
        {
            return false;
        }
        const auto input = p_.parameterRegister(f_.parameterOffset);
        if (p_.registerType(input) != Type::I32 || p_.registerEnumType(input) != kInvalidIrEnumId)
        {
            return false;
        }
        ReductionCursor ir(p_, f_, input);
        const auto empty = ir.define(Op::MakeArray, Type::DynamicArray);
        const auto owner = ir.define(Op::Move, Type::DynamicArray, empty);
        ir.end(empty);
        ir.resize(owner, ir.constant(Type::I32, extent), input);
        const auto counter = ir.define(Op::Move, Type::I32, ir.constant(Type::I32, 0));
        const auto header = ir.jump();
        ir.block(header);
        std::int64_t count;
        const auto exit = ir.condition(counter, ir.literal(Type::I32, count));
        ir.block(ir.jump());
        const auto index = ir.define(Op::RemainderI32Checked, Type::I32, counter, ir.constant(Type::I32, extent));
        const auto value = ir.define(Op::LoadArrayElement, Type::I32, owner, index);
        ir.storeElement(owner, index, ir.define(Op::AddI32Checked, Type::I32, value, counter));
        ir.block(ir.jump());
        ir.define(Op::Move, Type::I32, counter);
        ir.advance(Type::I32, counter, ir.constant(Type::I32, 1), header);
        ir.block(exit);
        const auto slot = ir.define(Op::RemainderI32Checked, Type::I32, input, ir.constant(Type::I32, extent));
        const auto result = ir.define(Op::LoadArrayElement, Type::I32, owner, slot);
        ir.end(owner);
        if (!ir.returns(result) || count <= 0 || count > std::numeric_limits<std::int32_t>::max())
        {
            return false;
        }
        const auto cycles = static_cast<std::uint64_t>(count) / extent;
        const auto tail = static_cast<std::uint64_t>(count) % extent;
        begin(CppProgramSources::ProjectionKind::Expression, publish);
        layout("LocalUniqueArray", static_cast<std::uint32_t>(extent));
        w_.append("    const auto initial = static_cast<std::uint32_t>(input);\n");
        if (std::has_single_bit(extent))
        {
            w_.append("    const auto slot = initial % ");
            w_.number(extent);
            w_.append("U;\n    if (input < 0 && slot != 0)\n");
        }
        else
        {
            w_.append("    const auto remainder = input % ");
            w_.number(extent);
            w_.append(";\n    const auto slot = static_cast<std::uint32_t>(remainder);\n    if (remainder < 0)\n");
        }
        w_.append("    {\n        return {};\n    }\n    return static_cast<std::int32_t>(initial + slot * ");
        w_.number(cycles);
        w_.append("U + ");
        w_.number(static_cast<std::uint32_t>(cycles == 0 ? 0 : extent * cycles * (cycles - 1) / 2));
        w_.append("U");
        if (tail != 0)
        {
            w_.append(" + (slot < ");
            w_.number(tail);
            w_.append("U ? slot + ");
            w_.number(extent * cycles);
            w_.append("U : 0U)");
        }
        w_.append(");\n}\n\n");
        return true;
    }

    void select(const AppendReductionEmitter<Writer>& compact)
    {
        if (p_.integerOverflowMode() != IntegerOverflowMode::Wrapping || f_.kind != FunctionKind::Ordinary ||
            f_.isInitializer || f_.returnType != ValueType::I32 || f_.returnEnumType != kInvalidIrEnumId ||
            f_.parameterCount > 1 || f_.registerCount > 64 || f_.blockCount > 16)
        {
            return;
        }
        const auto input = f_.parameterCount ? p_.parameterRegister(f_.parameterOffset) : kInvalidIrRegister;
        if (input != kInvalidIrRegister &&
            (p_.registerType(input) != ValueType::I32 || p_.registerEnumType(input) != kInvalidIrEnumId))
        {
            return;
        }
        if (w_.frameBody_)
        {
            // Framed roots qualify only through a complete scalar call-tree proof.
            if (input != kInvalidIrRegister)
            {
                recurrence(input);
            }
            return;
        }
        if (const auto result = constantReturn())
        {
            begin(CppProgramSources::ProjectionKind::Constant);
            w_.append("    return static_cast<std::int32_t>(");
            w_.number(static_cast<std::uint32_t>(*result));
            w_.append("U);\n}\n\n");
            return;
        }
        if (input == kInvalidIrRegister)
        {
            return;
        }
        if (const auto interval = compact.decimalInterval())
        {
            w_.append("inline constexpr bool kDecimalIntervalFits");
            w_.number(w_.function_);
            w_.append(" = sizeof(cpp_runtime::String) <= 1024U / ");
            w_.number(interval->count);
            w_.append("U;\n");
            begin(CppProgramSources::ProjectionKind::DecimalInterval);
            w_.append("    return static_cast<std::int32_t>(");
            w_.number(interval->initial);
            w_.append("U + cpp_runtime::String::decimalI32IntervalBytes<");
            w_.number(interval->count);
            w_.append("U>(input));\n}\n\n");
            return;
        }
        if (w_.scalarArrayLoops_.selected() && fixedCycle(input))
        {
            return;
        }
        if (const auto terms = compact.affineSum(input))
        {
            begin();
            layout("LocalAppendArray", w_.localAppendArrays_.capacity());
            affineResult(*terms);
            return;
        }
        if (w_.readOnlyLiterals_.selected() && singletonSum(input))
        {
            return;
        }
        if (w_.readOnlyScalarLoops_.hasByteSnapshot())
        {
            if (const auto split = SplitReductionPlan::select(p_, f_);
                split && split->fieldInitial == 0 && split->radix == 10 && split->bias == 48 &&
                (split->separator < 48 || split->separator > 57))
            {
                begin(CppProgramSources::ProjectionKind::DecimalSplit);
                w_.append("    constexpr auto tail = cpp_runtime::summarizeSplitSuffix(\n        ");
                w_.stringViewLiteral(split->suffix);
                w_.append(", ");
                w_.number(split->separator);
                w_.append("U, 0U, 10U, 48U);\n    const auto prefix = cpp_runtime::decimalSplitPrefix(input, ");
                w_.number(split->separator);
                w_.append("U);\n    return static_cast<std::int32_t>(\n        ");
                w_.number(split->initial);
                w_.append("U + (prefix * tail.factor + tail.addend) * ");
                w_.number(split->count);
                w_.append("U);\n}\n\n");
                return;
            }
        }
        recurrence(input);
    }

private:
    void begin(CppProgramSources::ProjectionKind kind = CppProgramSources::ProjectionKind::Expression,
               bool publish = true)
    {
        if (publish)
        {
            w_.programSources_.projectedLocalRoots.push_back({w_.function_, kind});
        }
        w_.append(kind == CppProgramSources::ProjectionKind::Expression
                      ? "[[nodiscard]] inline std::optional<std::int32_t> projectedLocalResult"
                      : "[[nodiscard]] inline std::int32_t projectedLocalResult");
        w_.number(w_.function_);
        w_.append(f_.parameterCount ? "([[maybe_unused]] std::int32_t input) noexcept\n{\n" : "() noexcept\n{\n");
    }

    void layout(std::string_view name, std::uint32_t capacity)
    {
        w_.append("    if constexpr (!cpp_runtime::");
        w_.append(name);
        w_.append("<std::int32_t, ");
        w_.number(capacity);
        w_.append("U>::kEligible)\n    {\n        return {};\n    }\n");
    }

    void affineResult(AffineI32 terms)
    {
        w_.append("    return static_cast<std::int32_t>(static_cast<std::uint32_t>(input) * ");
        w_.number(terms.coefficient);
        w_.append("U + ");
        w_.number(terms.offset);
        w_.append("U);\n}\n\n");
    }

    bool fixedCycle(IrRegister input)
    {
        const auto cycle = FixedCycleReduction::select(p_, f_, input);
        if (!cycle.extent || !w_.storedFrameRegister(cycle.owner) || !w_.scalarAggregates_.local(cycle.owner))
        {
            return false;
        }
        for (auto r = f_.firstRegister; r < f_.firstRegister + f_.registerCount; ++r)
        {
            if (r != cycle.owner && w_.storedFrameRegister(r))
            {
                return false;
            }
        }
        w_.append("struct FixedReductionFrame");
        w_.number(w_.function_);
        w_.append("\n{\n    ");
        w_.registerType(cycle.owner);
        w_.append(" ");
        w_.reg(cycle.owner);
        w_.append(";\n};\n[[nodiscard]] constexpr bool canProjectFixedCycle");
        w_.number(w_.function_);
        w_.append("(std::int32_t input) noexcept\n{\n    using Holder = FixedReductionFrame");
        w_.number(w_.function_);
        w_.append(";\n    return std::is_same_v<cpp_runtime::BoundedFrameStorage<Holder, ");
        w_.number(ScalarAggregatePlan::kMaximumLocalBytes);
        w_.append("U>, cpp_runtime::LocalFrameStorage<Holder>> &&\n"
                  "           static_cast<std::uint32_t>(input) <= ");
        w_.number(cycle.maximumSeed);
        w_.append("U;\n}\n");
        begin(CppProgramSources::ProjectionKind::FixedCycle);
        // At most 16 phase sums fit in 64 bytes. Decode an immediate only
        // when restoring the stride needs at most a shift.
        if (const auto packed = cycle.pack(); packed && (packed->bits == 0 || std::has_single_bit(packed->stride)))
        {
            if (packed->bits != 0)
            {
                w_.append("    const auto shift = (static_cast<std::uint32_t>(input) % ");
                w_.number(cycle.extent);
                w_.append("U) * ");
                w_.number(packed->bits);
                w_.append("U;\n    const auto digit = static_cast<std::uint32_t>((");
                w_.number(packed->digits);
                w_.append("ULL >> shift) & ");
                w_.number((std::uint64_t{1} << packed->bits) - 1);
                w_.append("U);\n");
            }
            w_.append("    return static_cast<std::int32_t>(");
            w_.number(packed->base);
            w_.append("U");
            if (packed->bits != 0)
            {
                w_.append(" + digit * ");
                w_.number(packed->stride);
                w_.append("U");
            }
            w_.append(");\n}\n\n");
            return true;
        }
        w_.append("    static constexpr std::uint32_t sums[] = {\n        ");
        for (unsigned i = 0; i < cycle.extent; ++i)
        {
            w_.number(static_cast<std::uint32_t>(cycle.sums[i]));
            w_.append("U,");
            if (i + 1 < cycle.extent)
            {
                w_.append(i % 4 == 3 ? "\n        " : " ");
            }
        }
        w_.append("\n    };\n    return static_cast<std::int32_t>(sums[static_cast<std::uint32_t>(input) % ");
        w_.number(cycle.extent);
        w_.append("U]);\n}\n\n");
        return true;
    }

    bool nestedFrameFits(IrFunctionId callee, std::uint32_t frames = 1) const
    {
        const auto& limits = w_.options_.callLimits;
        // The root is already counted. At most 65 simultaneously live callee frames
        // are certified, including the recursive call with depth zero.
        const auto frameBytes = runtime::logicalCallFrameBytes(p_.function(callee).registerCount, 0);
        return frames < limits.selectedCallDepth() && w_.executionPlan_.operations(callee).empty() &&
               runtime::callFrameFits(
                   limits.maximumStackBytes, runtime::logicalCallFrameBytes(f_.registerCount, 0), frameBytes * frames);
    }

    void firstDividend(const ExactScalarRecurrence::AffineRemainder& affine)
    {
        w_.append("static_cast<std::int32_t>(static_cast<std::uint32_t>(input) * ");
        w_.number(affine.multiplier);
        if (affine.increment != 0)
        {
            w_.append("U + ");
            w_.number(affine.increment);
        }
        w_.append("U)");
    }

    void recurrence(IrRegister input)
    {
        const auto proof = ExactScalarRecurrence::publicReduction(p_, f_);
        if (proof.affine.accumulator == kInvalidIrRegister || (w_.frameBody_ && proof.frames == 0))
        {
            return;
        }
        if (proof.frames != 0 && (!nestedFrameFits(proof.callee, proof.frames) ||
                                  (proof.frames == 1 ? w_.executionPlan_.framed(proof.callee)
                                                     : !w_.scalarInvocations_.selfOnlyTail(proof.callee))))
        {
            return;
        }
        // The recurrence proof begins at the loop header. Prove its two initial values at public entry.
        ReductionCursor ir(p_, f_, input);
        const auto seed = ir.define(IrOpcode::Move, ValueType::I32, input);
        const auto counter = ir.define(IrOpcode::Move, ValueType::I32, ir.constant(ValueType::I32, 0));
        const auto header = ir.jump();
        ir.block(header);
        const auto& a = proof.affine;
        if (!ir.good || seed != a.accumulator || counter != a.counter)
        {
            return;
        }
        if (proof.iterations == 1 || a.divisor == 1 || a.multiplier == 0)
        {
            begin(CppProgramSources::ProjectionKind::TotalRecurrence);
            w_.append("    return ");
            firstDividend(a);
            w_.append(" % static_cast<std::int32_t>(");
            w_.number(a.divisor);
            w_.append("U);\n}\n\n");
            return;
        }
        // Only a bounded, invertible recurrence gets a sign table. Otherwise the negative
        // first dividend still uses the full invocation with its original signed remainders.
        const auto signs = ExactScalarRecurrence::crossingResidues(proof, w_.output_.get_allocator().resource());
        begin(signs.empty() ? CppProgramSources::ProjectionKind::Expression
                            : CppProgramSources::ProjectionKind::SignedTableRecurrence);
        if (proof.frames <= 1)
        {
            const auto fraction = ExactScalarRecurrence::fractionalTransform(a);
            w_.append("    const auto seed = static_cast<std::uint32_t>(input);\n    if (seed <= ");
            w_.number(fraction.maximumSeed);
            w_.append("U)\n    {\n        const auto fraction = static_cast<std::uint32_t>(seed * ");
            w_.number(fraction.scale);
            w_.append("U + ");
            w_.number(fraction.bias);
            w_.append("U);\n        return static_cast<std::int32_t>((static_cast<std::uint64_t>(fraction) * ");
            w_.number(a.divisor);
            w_.append("U) >> 32);\n    }\n");
        }
        w_.append("    const auto first = ");
        firstDividend(a);
        w_.append(";\n    constexpr auto reduce = [](std::uint32_t residue) noexcept\n    {\n"
                  "        return static_cast<std::int32_t>((static_cast<std::uint64_t>(residue) * ");
        w_.number(a.remainingMultiplier);
        w_.append("ULL +\n                                      ");
        w_.number(a.remainingIncrement);
        w_.append("ULL) % ");
        w_.number(a.divisor);
        w_.append(
            "ULL);\n    };\n    if (first >= 0)\n    {\n        return reduce(static_cast<std::uint32_t>(first));\n    }\n");
        if (signs.empty())
        {
            w_.append("    return {};\n}\n\n");
            return;
        }
        w_.append("    static constexpr std::uint64_t crossed[] = {");
        for (std::size_t i = 0; i < signs.size(); ++i)
        {
            w_.append(i % 4 == 0 ? "\n        " : " ");
            w_.number(signs[i]);
            w_.append("ULL,");
        }
        w_.append("\n    };\n    constexpr std::uint32_t divisor = ");
        w_.number(a.divisor);
        w_.append("U;\n    const std::uint32_t magnitude = 0U - static_cast<std::uint32_t>(first);\n"
                  "    const auto r = magnitude % divisor;\n    const auto fraction = static_cast<std::uint32_t>(r * ");
        // A sign table bounds d to 65536. For r < d, rounding error is at most
        // d*(d-1) < 2^32, so this projection needs no further range check.
        const auto negative = ExactScalarRecurrence::fractionalTransform(
            (a.divisor - a.remainingMultiplier) % a.divisor, a.remainingIncrement, a.divisor, a.divisor - 1);
        w_.number(negative.scale);
        w_.append("U + ");
        w_.number(negative.bias);
        w_.append(
            "U);\n    const auto value = static_cast<std::int32_t>((static_cast<std::uint64_t>(fraction) * divisor) >> 32);\n"
            "    const bool nonnegative = ((crossed[r / 64] >> (r % 64)) & 1U) != 0;\n"
            "    return nonnegative ? value : value - static_cast<std::int32_t>(divisor);\n}\n\n");
    }

    bool singletonSum(IrRegister input)
    {
        using Op = IrOpcode;
        using Type = ValueType;
        IrFunctionId callee = kInvalidIrFunctionId;
        ReductionCursor ir(p_, f_, input);
        const auto literal = ir.unaryArgument(Op::MakeArray, Type::DynamicArray, input, callee);
        const auto owner = ir.define(Op::Move, Type::DynamicArray, literal);
        ir.end(literal);
        std::int64_t initial, count;
        const auto sum = ir.define(Op::Move, Type::I32, ir.literal(Type::I32, initial));
        const auto index = ir.define(Op::Move, Type::I32, ir.constant(Type::I32, 0));
        const auto header = ir.jump();
        ir.block(header);
        const auto exit = ir.condition(index, ir.literal(Type::I32, count));
        ir.block(ir.jump());
        const auto term = ir.unaryArgument(Op::Call, Type::I32, owner, callee);
        ir.assign(sum, ir.define(Op::AddI32Checked, Type::I32, sum, term));
        ir.block(ir.jump());
        ir.define(Op::Move, Type::I32, index);
        ir.advance(Type::I32, index, ir.constant(Type::I32, 1), header);
        ir.block(exit);
        ir.end(owner);
        if (!ir.returns(sum) || count <= 0 || !nestedFrameFits(callee))
        {
            return false;
        }
        const auto& leaf = p_.function(callee);
        if (leaf.parameterCount != 1 || leaf.blockCount != 1 || leaf.registerCount > 64)
        {
            return false;
        }
        const auto array = p_.parameterRegister(leaf.parameterOffset);
        ReductionCursor read(p_, leaf, array);
        const auto value = read.define(Op::LoadArrayElement, Type::I32, array, read.constant(Type::I32, 0));
        read.end(array);
        if (!read.returns(value))
        {
            return false;
        }
        begin();
        layout("LocalUniqueArray", 1);
        affineResult({static_cast<std::uint32_t>(count), static_cast<std::uint32_t>(initial)});
        return true;
    }

    // A locally folded string comparison can leave loads, literal owner cleanup and a known branch.
    // Follow only its executed path. Parameters, arbitrary calls and nonliteral ownership stay unknown.
    std::optional<std::int32_t> constantReturn() const
    {
        std::array<std::optional<std::int32_t>, 64> known{};
        std::bitset<64> literals;
        auto id = p_.block(f_.entryBlock).firstInstruction;
        for (unsigned n = 0; n < 64 && id != kInvalidIrInstructionId; ++n)
        {
            const auto& op = p_.instruction(id);
            const auto dst = op.result - f_.firstRegister;
            const auto src = op.first - f_.firstRegister;
            id = op.next;
            switch (op.opcode)
            {
            case IrOpcode::LoadString:
                literals.set(dst);
                break;
            case IrOpcode::Move:
                if (p_.registerType(op.result) != ValueType::String || !literals.test(src))
                {
                    return {};
                }
                literals.set(dst);
                break;
            case IrOpcode::EndValueLifetime:
                if (!literals.test(src))
                {
                    return {};
                }
                literals.reset(src);
                break;
            case IrOpcode::LoadI32:
            case IrOpcode::LoadBool:
                known[dst] = static_cast<std::int32_t>(op.immediate);
                break;
            case IrOpcode::JumpIfFalse:
                if (!known[src])
                {
                    return {};
                }
                if (*known[src])
                {
                    break;
                }
                [[fallthrough]];
            case IrOpcode::Jump:
                id = p_.block(op.target).firstInstruction;
                break;
            case IrOpcode::Return:
                return known[src];
            default:
                return {};
            }
        }
        return {};
    }

    Writer& w_;
    const TypedProgram& p_;
    const IrFunction& f_;
};
}
