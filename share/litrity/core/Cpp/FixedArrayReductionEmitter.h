#pragma once

#include "Cpp/FixedArrayLinearReduction.h"
#include "Cpp/ScalarAggregatePlan.h"

namespace litrity::cpp_detail
{

template <typename Writer> class FixedArrayReductionEmitter
{
public:
    explicit FixedArrayReductionEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    // Lift one holder type for BOTH branches: two distinct structs with the
    // same fields need not have identical padding on every implementation.
    // A layout that would allocate retains its original allocation failures.
    [[nodiscard]] bool begin()
    {
        if (!writer_.fixedArrayReductions_.selected())
        {
            return false;
        }
        const auto& function = writer_.program_.function(writer_.function_);
        bool hasStorage = false;
        for (std::uint32_t index = 0; index < function.registerCount; ++index)
        {
            const auto value = function.firstRegister + index;
            if (!stored(value))
            {
                continue;
            }
            if (!writer_.scalarAggregates_.local(value))
            {
                return false;
            }
            hasStorage = true;
        }
        if (!hasStorage)
        {
            return false;
        }
        FixedArrayLinearReduction linear;
        if (!linear.prepare(writer_.program_, writer_.fixedArrayReductions_, writer_.stop_))
        {
            return false;
        }
        linearSelected_ = linear.selected();
        writer_.append("    struct InlineValues\n    {\n");
        for (std::uint32_t index = 0; index < function.registerCount; ++index)
        {
            const auto value = function.firstRegister + index;
            if (stored(value))
            {
                writer_.append("        ");
                writer_.registerType(value);
                writer_.append(" ");
                writer_.reg(value);
                writer_.append(";\n");
            }
        }
        writer_.append("    };\n    if constexpr (!Metered && std::is_same_v<\n");
        writer_.append("        cpp_runtime::BoundedFrameStorage<InlineValues, ");
        writer_.number(ScalarAggregatePlan::kMaximumLocalBytes);
        writer_.append("U>,\n        cpp_runtime::LocalFrameStorage<InlineValues>>)\n    {\n");
        const auto start = writer_.output_.size();
        emit(linear);
        writer_.indentOutput(start);
        writer_.append("    }\n    else\n    {\n");
        return true;
    }

private:
    [[nodiscard]] bool stored(IrRegister value) const noexcept
    {
        return writer_.framedRegister(value) && !writer_.fixedReadOnlyParameters_.borrowed(value) &&
               !writer_.scalarAggregates_.omitted(value) && !writer_.scalarReferenceRegions_.omitted(value);
    }

    void valid(SourceRange range, IrFunctionId function)
    {
        writer_.append(linearSelected_ ? "    if (!reductionExclusiveValid && !state.memory.valid())\n    {\n"
                                       : "    if (!state.memory.valid())\n    {\n");
        writer_.append("        return std::unexpected(Failure{\n");
        writer_.append("            DiagnosticCode::InternalFailure, ");
        writer_.location(range);
        writer_.append(", ");
        writer_.number(function);
        writer_.append("U});\n    }\n");
    }

    void emit(const FixedArrayLinearReduction& linear)
    {
        const auto& selected = writer_.fixedArrayReductions_.selection();
        const auto& program = writer_.program_;
        const auto& function = program.function(selected.caller);
        const auto& callee = program.function(selected.callee);
        const auto savedRange = writer_.range_;
        const auto savedInstruction = writer_.instruction_;
        writer_.append("    // Closed literal/map/reduction: no mutable intermediate array or second traversal.\n");
        writer_.append("    constexpr auto kFrameBytes = runtime::logicalCallFrameBytes(");
        writer_.number(function.registerCount);
        writer_.append("U, 0U);\n    const auto status = state.invocation.enter(kFrameBytes);\n");
        writer_.append("    if (status != DiagnosticCode::None)\n    {\n");
        writer_.append("        return std::unexpected(Failure{status, callSite, caller});\n    }\n");
        writer_.append("    const cpp_runtime::Frame frame(state.invocation, kFrameBytes);\n");
        if (linearSelected_)
        {
            // The selected region has no domain effect. Cache only an exclusive
            // observation; sharing preserves each later check and failure site.
            // Nonlinear maps retain the original queries: their measured tail
            // and stack costs did not justify retaining this certificate.
            writer_.append("    const auto reductionValidity = state.memory.classifyValidity();\n");
            writer_.append("    if (reductionValidity == cpp_runtime::MemoryDomain::Validity::Invalid)\n    {\n");
            writer_.append(
                "        return std::unexpected(Failure{DiagnosticCode::InternalFailure, callSite, caller});\n    }\n");
            writer_.append("    const bool reductionExclusiveValid =\n");
            writer_.append("        reductionValidity == cpp_runtime::MemoryDomain::Validity::ExclusiveValid;\n");
        }
        else
        {
            writer_.append("    if (!state.memory.valid())\n    {\n");
            writer_.append(
                "        return std::unexpected(Failure{DiagnosticCode::InternalFailure, callSite, caller});\n    }\n");
        }
        for (std::uint32_t index = 0; index < function.registerCount; ++index)
        {
            const auto value = function.firstRegister + index;
            if (program.registerType(value) == ValueType::FixedArray ||
                writer_.fixedArrayLiterals_.load(value) != kInvalidIrInstructionId)
            {
                continue;
            }
            writer_.append("    [[maybe_unused]] ");
            writer_.registerType(value);
            writer_.append(" ");
            writer_.reg(value);
            writer_.append(";\n");
        }
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            writer_.append("    ");
            writer_.reg(program.parameterRegister(function.parameterOffset + index));
            writer_.append(" = p");
            writer_.number(index);
            writer_.append(";\n");
        }
        valid(program.instruction(selected.temporaryEnd).range, selected.caller);
        writer_.append("    using ReductionValue = ");
        writer_.type(program.arrayType(selected.array).element.type);
        writer_.append(";\n    using ReductionUnsigned = std::make_unsigned_t<ReductionValue>;\n");
        writer_.append("    using ReductionArithmetic = std::common_type_t<ReductionUnsigned, unsigned int>;\n");
        if (linearSelected_)
        {
            emitLinear(linear.result(), function.parameterCount);
        }
        else
        {
            emitStreaming();
        }
        // Pure, total arithmetic may be streamed or folded, but the original
        // call's logical admission remains after the map at its original site.
        writer_.append("    constexpr auto kReductionFrameBytes = runtime::logicalCallFrameBytes(");
        writer_.number(callee.registerCount);
        writer_.append("U, 0U);\n    const auto reductionStatus = state.invocation.enter(kReductionFrameBytes);\n");
        writer_.append("    if (reductionStatus != DiagnosticCode::None)\n    {\n");
        writer_.append("        return std::unexpected(Failure{reductionStatus, ");
        writer_.location(program.instruction(selected.call).range);
        writer_.append(", ");
        writer_.number(selected.caller);
        writer_.append("U});\n    }\n    state.invocation.leave(kReductionFrameBytes);\n");
        valid(program.instruction(selected.call).range, selected.caller);
        for (const auto end : selected.reducerEnds)
        {
            valid(program.instruction(end).range, selected.callee);
        }
        valid(program.instruction(selected.ownerEnd).range, selected.caller);
        writer_.append("    return static_cast<ReductionValue>(reductionSum);\n");
        writer_.instruction_ = savedInstruction;
        writer_.range_ = savedRange;
    }

    void emitLinear(const FixedArrayLinearReduction::Expression& expression, std::uint32_t parameters)
    {
        writer_.append("    // Finite modular linear reduction over immutable parameters.\n");
        writer_.append("    const auto reductionSum = static_cast<ReductionUnsigned>(\n");
        writer_.append("        static_cast<ReductionArithmetic>(");
        writer_.number(expression.constant);
        writer_.append("ULL)");
        for (std::uint32_t index = 0; index < parameters; ++index)
        {
            const auto coefficient = expression.coefficients[index];
            if (coefficient == 0)
            {
                continue;
            }
            writer_.append(" +\n        static_cast<ReductionArithmetic>(");
            writer_.number(coefficient);
            writer_.append("ULL) *\n            static_cast<ReductionArithmetic>(static_cast<ReductionUnsigned>(p");
            writer_.number(index);
            writer_.append("))");
        }
        writer_.append(");\n");
    }

    void emitStreaming()
    {
        const auto& selected = writer_.fixedArrayReductions_.selection();
        const auto& program = writer_.program_;
        writer_.append("    static constexpr std::array<ReductionValue, ");
        writer_.number(selected.extent);
        writer_.append("U> reductionLiteral{\n");
        for (std::size_t index = 0; index < selected.extent; ++index)
        {
            writer_.append("        ");
            writer_.emitIntegerConstant(program.instruction(selected.literalLoads[index]));
            writer_.append(index + 1 == selected.extent ? "};\n" : ",\n");
        }
        writer_.append("    ReductionUnsigned reductionSum = static_cast<ReductionUnsigned>(");
        writer_.emitIntegerConstant(program.instruction(selected.initialSum));
        writer_.append(");\n    for (");
        writer_.reg(selected.map.counter);
        writer_.append(" = 0; ");
        writer_.reg(selected.map.counter);
        writer_.append(" < ");
        writer_.number(selected.extent);
        writer_.append("; ++");
        writer_.reg(selected.map.counter);
        writer_.append(")\n    {\n        ");
        writer_.reg(program.instruction(selected.map.load).result);
        writer_.append(" = reductionLiteral[static_cast<std::size_t>(");
        writer_.reg(selected.map.counter);
        writer_.append(")];\n");
        for (std::size_t index = 0; index < selected.mapInstructionCount; ++index)
        {
            const auto id = selected.mapInstructions[index];
            if (id == selected.map.load || id == selected.map.store)
            {
                continue;
            }
            writer_.instruction_ = id;
            writer_.range_ = program.instruction(id).range;
            const auto start = writer_.output_.size();
            writer_.emitInstruction(program.instruction(id));
            writer_.indentOutput(start);
        }
        writer_.append("        reductionSum = static_cast<ReductionUnsigned>(\n");
        writer_.append("            static_cast<ReductionArithmetic>(reductionSum) +\n");
        writer_.append("            static_cast<ReductionArithmetic>(static_cast<ReductionUnsigned>(");
        writer_.reg(program.instruction(selected.map.store).result);
        writer_.append(")));\n    }\n");
    }

    Writer& writer_;
    bool linearSelected_ = false;
};

}
