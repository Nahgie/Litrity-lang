#pragma once

#include <cstdint>
#include "Cpp/ScalarArrayLoopPlan.h"
#include "Cpp/ScalarReferenceLoopEmitter.h"
#include "Cpp/UniformFixedCopyPlan.h"

namespace litrity::cpp_detail
{

template <typename Writer> class ScalarArrayLoopEmitter
{
public:
    explicit ScalarArrayLoopEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    // A Ready library root can complete a proven empty reduction at its adapter.
    // Name the actual holder there too: only its target-compiled local layout
    // can bypass materialization without removing a possible allocation failure.
    [[nodiscard]] bool publicEmptyFrame()
    {
        auto& w = writer_;
        const auto& empty = w.scalarArrayLoops_.emptyExit();
        const auto id = w.function_;
        const auto& fn = w.program_.function(id);
        if (empty.result == kInvalidIrInstructionId || fn.kind != FunctionKind::Ordinary ||
            fn.returnEnumType != kInvalidIrEnumId || w.partitioned_ || !w.options_.programOutput ||
            w.fixedArrayReductions_.selected() || w.hasForeign_ || w.hasScheduled_ || w.hasGlobalInitialization_ ||
            !w.integerInvocations_.environmentIndependent(id) || w.integerInvocations_.requiresDeclaredPrecision(id) ||
            !w.options_.callLimits.valid() ||
            !runtime::callFrameFits(w.options_.callLimits.maximumStackBytes,
                                    0,
                                    runtime::logicalCallFrameBytes(fn.registerCount, 0)) ||
            std::ranges::find(w.options_.externalFunctions, id) == w.options_.externalFunctions.end())
        {
            return false;
        }
        std::size_t boundIndex = 0;
        for (std::size_t i = 0; i < fn.parameterCount; ++i)
        {
            const auto p = w.program_.parameterRegister(fn.parameterOffset + i);
            if (!isIntegerType(w.program_.registerType(p)))
            {
                return false;
            }
            if (p == empty.bound)
            {
                boundIndex = i;
            }
        }
        bool hasStorage = false;
        for (std::uint32_t i = 0; i < fn.registerCount; ++i)
        {
            const auto value = fn.firstRegister + i;
            const auto type = w.program_.registerType(value);
            if (w.program_.registerEnumType(value) != kInvalidIrEnumId)
            {
                return false;
            }
            if (type == ValueType::FixedArray)
            {
                const auto element = w.program_.arrayType(w.program_.registerArrayType(value)).element;
                if (!isIntegerType(element.type) || element.enumType != kInvalidIrEnumId ||
                    (w.storedFrameRegister(value) && !w.scalarAggregates_.local(value)))
                {
                    return false;
                }
                hasStorage |= w.storedFrameRegister(value);
            }
            else if (!isIntegerType(type) && type != ValueType::Bool)
            {
                return false;
            }
        }
        if (!hasStorage)
        {
            return false;
        }
        auto& proofs = w.programSources_.smallArrayResults;
        const auto pos = std::ranges::lower_bound(proofs, id, {}, &CppProgramSources::SmallArrayResult::function);
        if (pos != proofs.end() && pos->function == id)
        {
            return false;
        }
        proofs.insert(pos, {.function = id, .zeroParameter = boundIndex, .fixedEmptyReduction = true});
        w.append("struct FixedReductionFrame");
        w.number(id);
        w.append("\n{\n");
        for (std::uint32_t i = 0; i < fn.registerCount; ++i)
        {
            const auto value = fn.firstRegister + i;
            if (w.storedFrameRegister(value))
            {
                w.append("    ");
                w.registerType(value);
                w.append(" ");
                w.reg(value);
                w.append(";\n");
            }
        }
        w.append("};\ninline constexpr bool kLocalFixedReduction");
        w.number(id);
        w.append(" = std::is_same_v<\n    cpp_runtime::BoundedFrameStorage<FixedReductionFrame");
        w.number(id);
        w.append(", ");
        w.number(ScalarAggregatePlan::kMaximumLocalBytes);
        w.append("U>, cpp_runtime::LocalFrameStorage<FixedReductionFrame");
        w.number(id);
        w.append(">>;\ninline constexpr auto kFixedReductionIdentity");
        w.number(id);
        w.append(" = ");
        w.emitIntegerConstant(w.program_.instruction(empty.result));
        w.append(";\n\n");
        return true;
    }

    void emit(IrBlockId body)
    {
        const auto& empty = writer_.scalarArrayLoops_.emptyExit();
        if (empty.entry == body)
        {
            writer_.append("    if constexpr (!Metered)\n    {\n        if (");
            writer_.reg(empty.bound);
            writer_.append(" <= 0 && state.memory.exclusivelyValid())\n        {\n            return ");
            writer_.emitIntegerConstant(writer_.program_.instruction(empty.result));
            writer_.append(";\n        }\n    }\n");
        }
        const auto* loop = writer_.scalarArrayLoops_.body(body);
        if (loop == nullptr)
        {
            return;
        }
        const auto& program = writer_.program_;
        const bool fixed = program.registerType(loop->owner) == ValueType::FixedArray;
        const bool copied = loop->copy != kInvalidIrRegister;
        const bool uniform = writer_.uniformFixedCopy_.selected();
        const bool projected = loop->projectedRead != kInvalidIrInstructionId;
        bool projectedUniform = false;
        if (projected)
        {
            const auto callee = program.instruction(loop->projectedRead).callee;
            if (callee == writer_.entry_ || writer_.executionPlan_.framed(callee))
            {
                return;
            }
            const auto plan = UniformFixedCopyPlan::analyze(
                program, program.function(writer_.function_), writer_.stop_, loop->projectedRead);
            projectedUniform = plan.selected() && plan.owner == loop->owner && plan.copy == loop->copy;
        }
        if (uniform && (loop->owner != writer_.uniformFixedCopy_.owner || loop->copy != writer_.uniformFixedCopy_.copy))
        {
            return;
        }
        if (copied && (!writer_.scalarAggregates_.local(loop->owner) || !writer_.scalarAggregates_.local(loop->copy) ||
                       writer_.scalarAggregates_.omitted(loop->owner) || writer_.scalarAggregates_.omitted(loop->copy)))
        {
            return;
        }
        const bool completeCycles = !fixed && loop->offset == kInvalidIrRegister &&
                                    loop->indexReduction != kInvalidIrInstructionId &&
                                    program.instruction(loop->indexReduction).opcode == IrOpcode::RemainderI32Checked;
        // Keep the constant-trip body small enough for native compilers to unroll.
        constexpr std::uint64_t kMaximumOffsetCycle = 16;
        const bool offsetCycles = fixed && loop->offset != kInvalidIrRegister && loop->indexExtent > 1 &&
                                  loop->indexExtent <= kMaximumOffsetCycle &&
                                  program.instruction(loop->indexReduction).opcode == IrOpcode::RemainderI32Checked;
        // Only small immutable sources justify expanding one full cycle in generated code.
        constexpr std::uint64_t kMaximumCopyCycle = 8;
        const bool shortCopyCycle = copied && !uniform && loop->offset == kInvalidIrRegister && loop->indexExtent > 1 &&
                                    loop->indexExtent <= kMaximumCopyCycle &&
                                    program.instruction(loop->indexReduction).opcode == IrOpcode::RemainderI32Checked;
        const bool copyCycles = shortCopyCycle && !projected;
        const bool projectedCycles = shortCopyCycle && projected && !projectedUniform;
        writer_.append("    if constexpr (!Metered)\n    {\n");
        writer_.append("        // Guarded integral array loop: failed admission keeps the original CFG.\n");
        writer_.append("        if (");
        if (loop->projectedRead != kInvalidIrInstructionId)
        {
            const auto& leaf = program.function(program.instruction(loop->projectedRead).callee);
            writer_.append("state.invocation.tailQuota(runtime::logicalCallFrameBytes(");
            writer_.number(leaf.registerCount);
            writer_.append("U, 0U)).remaining != 0 && ");
        }
        if (copied)
        {
            // The original End checks domain validity each iteration. Exclusive
            // ownership and the closed integer-only body keep that result stable.
            writer_.append(uniform ? "fixedExclusiveValid && " : "state.memory.exclusivelyValid() && ");
        }
        if (isSignedIntegerType(program.registerType(loop->counter)))
        {
            writer_.reg(loop->counter);
            writer_.append(" >= 0 && ");
        }
        writer_.reg(loop->counter);
        writer_.append(" < ");
        writer_.reg(loop->bound);
        if (completeCycles)
        {
            // The proven unit increment and positive divisor make two aligned endpoints
            // an exact number of cycles. Test separately to avoid subtracting signed bounds.
            for (const auto value : {loop->counter, loop->bound})
            {
                writer_.append(" &&\n            static_cast<std::make_unsigned_t<decltype(");
                writer_.reg(value);
                writer_.append(")>>(");
                writer_.reg(value);
                writer_.append(") % ");
                writer_.number(loop->indexExtent);
                writer_.append("ULL == 0");
            }
        }
        if (loop->offset != kInvalidIrRegister &&
            program.instruction(loop->indexReduction).opcode == IrOpcode::RemainderI32Checked)
        {
            // Nonnegative counter < bound makes bound - 1 representable.
            // The largest sum fits i32, so each signed remainder is nonnegative.
            writer_.append(" &&\n            ");
            writer_.reg(loop->offset);
            writer_.append(" >= 0 && ");
            writer_.reg(loop->offset);
            writer_.append(" <= std::numeric_limits<std::int32_t>::max() - (");
            writer_.reg(loop->bound);
            writer_.append(" - 1)");
        }
        writer_.append(")\n        {\n");
        if (uniform)
        {
            // MakeArray already proved every slot initialized to fixedOriginal.
            writer_.append("            if (std::cmp_less_equal(");
        }
        else if (fixed)
        {
            // Fixed scalar elements have independent lifetimes in byte storage.
            // Validate the complete prefix, then access each actual object;
            // failed admission retains the original partial-prefix behavior.
            writer_.append(
                "            using WriteAccess = cpp_runtime::ArrayAlgorithmAccess<std::remove_cvref_t<decltype(");
            writer_.reg(loop->owner);
            writer_.append(")>>;\n            if (WriteAccess::validate(");
            writer_.reg(loop->owner);
            writer_.append(") && std::cmp_less_equal(");
        }
        else
        {
            writer_.append("            auto arrayElements = ");
            writer_.reg(loop->owner);
            writer_.append(".guardedUniqueElements(state.memory);\n"
                           "            if (!arrayElements.empty() &&\n"
                           "                std::cmp_less_equal(");
        }
        if (loop->indexReduction == kInvalidIrInstructionId)
        {
            writer_.reg(loop->bound);
        }
        else
        {
            writer_.number(loop->indexExtent);
            writer_.append("ULL");
        }
        // cmp avoids signed/size-width conversions. Every admitted index is
        // subsequently below the validated owner's physical element extent.
        if (uniform)
        {
            writer_.append(", ");
            writer_.number(program.arrayType(program.registerArrayType(loop->owner)).length);
            writer_.append("ULL))\n            {\n");
        }
        else if (fixed)
        {
            writer_.append(", ");
            writer_.reg(loop->owner);
            writer_.append(".size()))\n            {\n");
        }
        else
        {
            writer_.append(", arrayElements.size()))\n            {\n");
            writer_.append("                auto* arrayData = arrayElements.data();\n");
        }
        if (projectedUniform)
        {
            // The validated immutable owner was filled from one scalar, including slot zero.
            writer_.append("                const auto projectedOriginal = WriteAccess::element(");
            writer_.reg(loop->owner);
            writer_.append(", 0U);\n");
        }
        const auto emitIteration = [&](bool cycleIndex)
        {
            auto previous = kInvalidIrInstructionId;
            bool stored = false;
            for (auto id = program.block(body).firstInstruction; id != program.block(body).lastInstruction;
                 id = program.instruction(id).next)
            {
                const auto& value = program.instruction(id);
                writer_.instruction_ = id;
                writer_.range_ = value.range;
                const auto first = writer_.output_.size();
                ScalarReferenceLoopEmitter<Writer>(writer_).invalidate(value);
                if (copied && (id == program.block(body).firstInstruction || value.opcode == IrOpcode::EndValueLifetime))
                {
                    // The source remains unchanged. Only the selected scalar is
                    // observable between the distinct destination's copy and End.
                }
                else if (id == loop->load || (copied && value.opcode == IrOpcode::LoadArrayElement))
                {
                    writer_.append("    ");
                    writer_.reg(value.result);
                    writer_.append(" = ");
                    if (copied && stored && value.first == loop->copy)
                    {
                        writer_.append("copiedElement");
                    }
                    else if (uniform || projectedUniform)
                    {
                        writer_.append(uniform ? "fixedOriginal" : "projectedOriginal");
                    }
                    else
                    {
                        element(*loop, fixed);
                    }
                    writer_.append(";\n");
                }
                else if (id == loop->projectedRead)
                {
                    writer_.append("    ");
                    writer_.reg(value.result);
                    writer_.append(" = copiedElement;\n");
                }
                else if (id == loop->store)
                {
                    writer_.append("    ");
                    if (copied)
                    {
                        writer_.append("[[maybe_unused]] const auto copiedElement");
                        stored = true;
                    }
                    else
                    {
                        element(*loop, fixed);
                    }
                    writer_.append(" = ");
                    writer_.reg(value.result);
                    writer_.append(";\n");
                }
                else if (cycleIndex && id == loop->indexReduction)
                {
                    writer_.append("    ");
                    writer_.reg(value.result);
                    writer_.append(" = static_cast<");
                    writer_.registerType(value.result);
                    writer_.append(">(index);\n");
                }
                else if (id == loop->indexReduction && value.opcode == IrOpcode::RemainderI32Checked)
                {
                    writer_.append("    ");
                    writer_.reg(value.result);
                    writer_.append(" = static_cast<");
                    writer_.registerType(value.result);
                    // Admission proves a nonnegative counter and a positive
                    // typed divisor. Unsigned conversion preserves both values;
                    // the remainder fits the original result type on every host.
                    writer_.append(">(\n        static_cast<std::uint");
                    writer_.number(integerBitWidth(program.registerType(value.first)));
                    writer_.append("_t>(");
                    writer_.reg(value.first);
                    writer_.append(") %\n        static_cast<std::uint");
                    writer_.number(integerBitWidth(program.registerType(value.second)));
                    writer_.append("_t>(");
                    writer_.reg(value.second);
                    writer_.append("));\n");
                }
                else if (offsetCycles && value.opcode == IrOpcode::RemainderI32Checked &&
                         program.registerType(value.first) == ValueType::I32 &&
                         program.registerType(value.result) == ValueType::I32 &&
                         writer_.positiveLiteralDivisor(id, previous))
                {
                    // The adjacent positive i32 divisor excludes zero and INT_MIN % -1.
                    // Keep the native remainder visible across consecutive independent slots.
                    writer_.append("    ");
                    writer_.reg(value.result);
                    writer_.append(" = ");
                    writer_.reg(value.first);
                    writer_.append(" % ");
                    writer_.reg(value.second);
                    writer_.append(";\n");
                }
                else if (value.opcode != IrOpcode::RemainderI32Checked ||
                         !writer_.emitPositiveScalarRemainder(value, previous, true))
                {
                    writer_.emitInstruction(value);
                }
                previous = id;
                indent(first, 4);
            }
            for (auto id = program.block(loop->latch).firstInstruction; id != program.block(loop->latch).lastInstruction;
                 id = program.instruction(id).next)
            {
                scalar(id);
            }
            for (auto id = program.block(loop->header).firstInstruction;; id = program.instruction(id).next)
            {
                const auto& value = program.instruction(id);
                if (value.opcode == IrOpcode::JumpIfFalse)
                {
                    break;
                }
                scalar(id);
            }
        };
        if (completeCycles || offsetCycles || copyCycles || projectedCycles)
        {
            writer_.append("                using ArrayIndex = std::make_unsigned_t<decltype(");
            writer_.reg(loop->counter);
            writer_.append(")>;\n                constexpr ArrayIndex extent = ");
            writer_.number(loop->indexExtent);
            writer_.append("ULL;\n");
        }
        if (projectedCycles)
        {
            // Both endpoints are nonnegative and the counter advances by one. An
            // aligned nonempty range is a whole number of cycles even at INT_MAX.
            // Emit the bounded body directly; an outlined visitor hides the
            // unchanged source slots from native scalar replacement.
            writer_.append("                if (static_cast<ArrayIndex>(");
            writer_.reg(loop->counter);
            writer_.append(") % extent == 0 && static_cast<ArrayIndex>(");
            writer_.reg(loop->bound);
            writer_.append(") % extent == 0)\n                {\n                    do\n                    {\n"
                           "                        for (ArrayIndex index = 0; index < extent; ++index)\n"
                           "                        {\n");
            const auto start = writer_.output_.size();
            emitIteration(true);
            indent(start, 2);
            writer_.append("                        }\n                    } while (");
            writer_.reg(loop->condition);
            writer_.append(");\n                }\n                else\n                {\n");
        }
        const auto remainderStart = writer_.output_.size();
        if (offsetCycles || copyCycles)
        {
            writer_.append("                const auto visit = [&](ArrayIndex index) noexcept "
                           "-> std::expected<void, Failure>\n"
                           "                {\n");
        }
        else
        {
            writer_.append("                do\n                {\n");
        }
        if (completeCycles)
        {
            // Replaying every original body, latch and comparison preserves their scalar live-outs.
            writer_.append("                    for (ArrayIndex index = 0; index < extent; ++index)\n"
                           "                    {\n");
        }
        const auto iteration = writer_.output_.size();
        emitIteration(completeCycles || offsetCycles || copyCycles);
        if (completeCycles)
        {
            indent(iteration, 1);
            writer_.append("                    }\n");
        }
        if (offsetCycles)
        {
            offsetTraversal(*loop);
        }
        else if (copyCycles)
        {
            copyTraversal(*loop);
        }
        else
        {
            writer_.append("                } while (");
            writer_.reg(loop->condition);
            writer_.append(");\n");
        }
        if (projectedCycles)
        {
            indent(remainderStart, 1);
            writer_.append("                }\n");
        }
        if (copied && !uniform)
        {
            // The destination is dead at each latch. Also retire any pre-loop
            // scalar prefix so subsequent code observes an empty physical value.
            writer_.append("                cpp_runtime::endValueLifetime(");
            writer_.reg(loop->copy);
            writer_.append(");\n");
        }
        writer_.append("                goto b");
        writer_.number(loop->exit);
        writer_.append(";\n            }\n        }\n    }\n");
    }

private:
    void copyTraversal(const ScalarArrayLoopPlan::Loop& loop)
    {
        writer_.append("                    return {};\n                };\n"
                       "                if (static_cast<ArrayIndex>(");
        writer_.reg(loop.counter);
        writer_.append(") % extent == 0 && static_cast<ArrayIndex>(");
        writer_.reg(loop.bound);
        writer_.append(") % extent == 0)\n                {\n                    do\n                    {\n");
        for (std::uint64_t index = 0; index < loop.indexExtent; ++index)
        {
            writer_.append("                        if (const auto step = visit(");
            writer_.number(index);
            writer_.append("U); !step)\n                        {\n"
                           "                            return std::unexpected(step.error());\n"
                           "                        }\n");
        }
        writer_.append("                    } while (");
        writer_.reg(loop.condition);
        writer_.append(");\n                }\n                else\n                {\n                    do\n"
                       "                    {\n                        const auto index = static_cast<ArrayIndex>(");
        writer_.reg(loop.counter);
        writer_.append(") % extent;\n");
        emitVisit(1);
        writer_.append("                    } while (");
        writer_.reg(loop.condition);
        writer_.append(");\n                }\n");
    }

    void offsetTraversal(const ScalarArrayLoopPlan::Loop& loop)
    {
        // Both partial cycles use the same bounded loop. The admitted unit increment
        // advances the counter once per successful visit, including in the full cycles.
        writer_.append("                    return {};\n                };\n"
                       "                auto first = (static_cast<ArrayIndex>(");
        writer_.reg(loop.counter);
        writer_.append(") + static_cast<ArrayIndex>(");
        writer_.reg(loop.offset);
        const auto remaining = [&]
        {
            writer_.append("static_cast<ArrayIndex>(");
            writer_.reg(loop.bound);
            writer_.append(") - static_cast<ArrayIndex>(");
            writer_.reg(loop.counter);
            writer_.append(")");
        };
        writer_.append(")) % extent;\n                do\n                {\n"
                       "                    const auto stop = first + std::min(\n"
                       "                        extent - first, ");
        remaining();
        writer_.append(");\n                    for (auto index = first; index < stop; ++index)\n"
                       "                    {\n");
        emitVisit(1);
        writer_.append("                    }\n                    first = 0;\n                    while (");
        remaining();
        writer_.append(" >= extent)\n                    {\n"
                       "                        for (ArrayIndex index = 0; index < extent; ++index)\n"
                       "                        {\n");
        emitVisit(2);
        writer_.append("                        }\n                    }\n                } while (");
        writer_.reg(loop.condition);
        writer_.append(");\n");
    }

    void emitVisit(std::uint32_t extraIndent)
    {
        const auto first = writer_.output_.size();
        writer_.append("                    if (const auto step = visit(index); !step)\n                    {\n"
                       "                        return std::unexpected(step.error());\n                    }\n");
        indent(first, extraIndent);
    }

    void element(const ScalarArrayLoopPlan::Loop& loop, bool fixed)
    {
        if (fixed)
        {
            writer_.append("WriteAccess::element(");
            writer_.reg(loop.owner);
            writer_.append(", static_cast<std::size_t>(");
        }
        else
        {
            writer_.append("arrayData[static_cast<std::size_t>(");
        }
        writer_.reg(loop.index);
        writer_.append(fixed ? "))" : ")].value");
    }

    void indent(std::size_t first, std::uint32_t count)
    {
        writer_.indentOutput(first, true, count);
    }

    void scalar(IrInstructionId id)
    {
        writer_.instruction_ = id;
        const auto first = writer_.output_.size();
        const auto& value = writer_.program_.instruction(id);
        ScalarReferenceLoopEmitter<Writer>(writer_).invalidate(value);
        writer_.emitInstruction(value);
        indent(first, 4);
    }

    Writer& writer_;
};

}
