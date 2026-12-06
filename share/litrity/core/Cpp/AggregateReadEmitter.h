#pragma once

#include "Compiler/TypedIR.h"
#include "Cpp/ReadOnlyAggregateLoopPlan.h"
#include "Cpp/ScalarAggregatePlan.h"

#include <bitset>

namespace litrity::cpp_detail
{

template <typename Writer> class AggregateReadEmitter
{
public:
    explicit AggregateReadEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    [[nodiscard]] IrInstructionId emit(const IrInstruction& load)
    {
        const auto& program = writer_.program_;
        if (load.opcode != IrOpcode::LoadArrayElement || program.registerType(load.result) != ValueType::Struct ||
            program.registerType(load.first) == ValueType::Reference || writer_.hasForeign_ || writer_.hasScheduled_)
        {
            return kInvalidIrInstructionId;
        }
        const auto projection = ScalarAggregatePlan::projectedRead(program, load);
        if (projection.lastField == kInvalidIrInstructionId)
        {
            return emitFrameProjection(load);
        }
        const auto lastField = projection.lastField;

        // The whole-source initialization check precedes the original field
        // reads. Only scalar scratch is omitted; the source is never borrowed
        // across an effect and the original End's domain check stays in place.
        checkedSource(load);
        for (auto fieldId = load.next;; fieldId = program.instruction(fieldId).next)
        {
            const auto& field = program.instruction(fieldId);
            writer_.range_ = field.range;
            writer_.append("        {\n            const auto value = cpp_runtime::readField<");
            writer_.number(field.fieldIndex);
            writer_.append("U>(**aggregateSource);\n            if (!value)\n            {\n                return ");
            writer_.failure("value.error()", "                    ");
            writer_.append(";\n            }\n            ");
            writer_.reg(field.result);
            writer_.append(" = *value;\n        }\n");
            if (fieldId == lastField)
            {
                break;
            }
        }
        writer_.append("    }\n");
        return lastField;
    }

private:
    void checkedSource(const IrInstruction& load)
    {
        writer_.range_ = load.range;
        writer_.append("    {\n        const auto aggregateSource = ");
        writer_.reg(load.first);
        writer_.append(".element(");
        writer_.reg(load.second);
        writer_.append(");\n        if (!aggregateSource)\n        {\n            return ");
        writer_.failure("aggregateSource.error()");
        writer_.append(";\n        }\n        if (!(*aggregateSource)->initialized())\n        {\n            return ");
        writer_.failure("DiagnosticCode::InvalidReferenceAccess");
        writer_.append(";\n        }\n");
    }

    [[nodiscard]] IrInstructionId emitFrameProjection(const IrInstruction& load)
    {
        const auto& program = writer_.program_;
        if (!writer_.frameBody_ || writer_.options_.publishManagedReferences ||
            program.integerOverflowMode() != IntegerOverflowMode::Wrapping ||
            program.registerType(load.first) != ValueType::DynamicArray ||
            !ScalarAggregatePlan::flat(program, load.result) ||
            program.structType(program.registerStructType(load.result)).libraryKind != runtime::LibraryStructKind::None)
        {
            return kInvalidIrInstructionId;
        }
        auto end = load.next;
        std::bitset<32> fields;
        for (std::size_t count = 0; end != kInvalidIrInstructionId; end = program.instruction(end).next)
        {
            const auto& value = program.instruction(end);
            if (value.opcode == IrOpcode::EndValueLifetime && value.first == load.result)
            {
                break;
            }
            if (++count > ReadOnlyAggregateLoopPlan::kMaximumBodyInstructions)
            {
                return kInvalidIrInstructionId;
            }
            if (value.opcode == IrOpcode::LoadStructField && value.first == load.result &&
                isIntegerType(program.registerType(value.result)) &&
                program.registerEnumType(value.result) == kInvalidIrEnumId && value.fieldIndex < fields.size())
            {
                fields.set(value.fieldIndex);
            }
            else if (!ReadOnlyAggregateLoopPlan::pureInteger(program, value))
            {
                return kInvalidIrInstructionId;
            }
        }
        if (fields.none() || end == kInvalidIrInstructionId)
        {
            return kInvalidIrInstructionId;
        }
        // Snapshot all observed scalar fields at the original copy, before
        // any IR register is written. The owner and physical scratch retain
        // their original lifetime ends and work checks.
        checkedSource(load);
        for (std::size_t i = 0; i < fields.size(); ++i)
        {
            if (fields[i])
            {
                writer_.append("        const auto snapshotField");
                writer_.number(i);
                writer_.append(" = (*aggregateSource)->template provenInitializedField<");
                writer_.number(i);
                writer_.append("U>();\n");
            }
        }
        auto last = kInvalidIrInstructionId;
        for (auto id = load.next; id != end; id = program.instruction(id).next)
        {
            const auto& value = program.instruction(id);
            writer_.instruction_ = id;
            if (value.opcode == IrOpcode::LoadStructField)
            {
                writer_.append("        ");
                writer_.reg(value.result);
                writer_.append(" = snapshotField");
                writer_.number(value.fieldIndex);
                writer_.append(";\n");
            }
            else
            {
                const auto first = writer_.output_.size();
                writer_.emitInstruction(value);
                writer_.indentOutput(first, true, 1);
            }
            last = id;
        }
        writer_.append("    }\n");
        return last;
    }

    Writer& writer_;
};

}
