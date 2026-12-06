#pragma once

#include "Compiler/TypedIR.h"
#include "Cpp/MatrixStorePair.h"
#include "Cpp/ScalarReferenceRegionPlan.h"

#include <array>

namespace litrity::cpp_detail
{

template <typename Writer> class ReferenceEmitter
{
public:
    explicit ReferenceEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    [[nodiscard]] IrInstructionId emitRegion(const IrInstruction& projection)
    {
        const auto end = writer_.scalarReferenceRegions_.end(projection.result, writer_.instruction_);
        if (end == kInvalidIrInstructionId)
        {
            return end;
        }
        const auto& program = writer_.program_;
        const auto path = writer_.staticReferences_.path(program, projection.result);
        writer_.range_ = projection.range;
        writer_.append(
            "    {\n        // Scalar reference region: capture the projection index before any scalar write.\n");
        writer_.append("        const auto regionIndex = cpp_runtime::arraySize(");
        writer_.reg(projection.second);
        writer_.append(");\n        if (!regionIndex)\n        {\n            return ");
        writer_.failure("regionIndex.error()");
        writer_.append(";\n        }\n");
        if (program.registerType(projection.first) == ValueType::Reference)
        {
            writer_.append("        const auto regionRoot = ");
            writer_.reg(projection.first);
            writer_.append(".view().root;\n        if (regionRoot == nullptr)\n        {\n            return ");
            writer_.failure("DiagnosticCode::InvalidReferenceAccess");
            writer_.append(";\n        }\n        auto* regionArray = static_cast<");
            if (program.referenceType(program.registerReferenceType(projection.result)).readOnly)
            {
                writer_.append("const ");
            }
            writer_.registerType(path.root);
            writer_.append("*>(regionRoot);\n");
        }
        else
        {
            writer_.append("        auto* regionArray = &");
            writer_.reg(projection.first);
            writer_.append(";\n");
        }
        writer_.append("        const auto regionInitial = regionArray->element(*regionIndex);\n");
        writer_.append("        if (!regionInitial)\n        {\n            return ");
        writer_.failure("regionInitial.error()");
        writer_.append(";\n        }\n        [[maybe_unused]] const auto* regionElement = *regionInitial;\n");

        struct Field
        {
            IrRegister reference;
            std::uint32_t index;
        };

        std::array<Field, ScalarReferenceRegionPlan::kMaximumReferences> fields{};
        std::size_t fieldCount = 0;
        bool writable = false;
        const auto epoch = writer_.scalarReferenceRegions_.epoch(projection.first);
        for (auto id = projection.next;; id = program.instruction(id).next)
        {
            const auto& instruction = program.instruction(id);
            writer_.instruction_ = id;
            writer_.range_ = instruction.range;
            std::uint32_t field = 0;
            for (std::size_t index = 0; index < fieldCount; ++index)
            {
                if (fields[index].reference == instruction.first)
                {
                    field = fields[index].index;
                    break;
                }
            }
            switch (instruction.opcode)
            {
            case IrOpcode::ReferenceStructField:
                fields[fieldCount++] = {instruction.result, instruction.fieldIndex};
                emitRegionField(instruction.fieldIndex, kInvalidIrRegister);
                break;
            case IrOpcode::LoadReference:
                emitRegionField(field, instruction.result);
                break;
            case IrOpcode::LoadReferenceFieldPath:
            {
                const auto& step = program.fieldPathStep(instruction.argumentOffset);
                writer_.range_ = step.range();
                emitRegionField(step.fieldIndex, instruction.result);
                break;
            }
            case IrOpcode::StoreReference:
                if (!writable)
                {
                    // COW and its callbacks stay at the original first Store.
                    // The verified scalar-only remainder cannot replace, clone
                    // or reborrow this owner. Retain its newly unique element.
                    if (epoch)
                    {
                        writer_.append("        if (epochBase");
                        writer_.number(projection.first);
                        writer_.append(" == nullptr)\n        {\n");
                        writer_.append(
                            "            // Publish the unique epoch only after the original first Store succeeds.\n");
                    }
                    const auto first = writer_.output_.size();
                    writer_.append(
                        "        const auto regionWrite = regionArray->mutableElement(state.memory, *regionIndex);\n");
                    writer_.append("        if (!regionWrite)\n        {\n            return ");
                    writer_.failure("regionWrite.error()");
                    writer_.append(";\n        }\n");
                    if (epoch)
                    {
                        writer_.append("        epochBase");
                        writer_.number(projection.first);
                        writer_.append(" = *regionWrite - *regionIndex;\n");
                        writer_.indentOutput(first);
                        writer_.append("        }\n        else if (!regionArray->ownsStorage(state.memory))\n");
                        writer_.append("        {\n            return ");
                        writer_.failure("DiagnosticCode::InternalFailure");
                        writer_.append(";\n        }\n        auto* regionWritable = epochBase");
                        writer_.number(projection.first);
                        writer_.append(" + *regionIndex;\n");
                    }
                    else
                    {
                        writer_.append("        auto* regionWritable = *regionWrite;\n");
                    }
                    writer_.append("        regionElement = regionWritable;\n");
                    writable = true;
                }
                writer_.append("        {\n            const auto value = cpp_runtime::writeField<");
                writer_.number(field);
                writer_.append("U>(*regionWritable, ");
                writer_.reg(instruction.second);
                writer_.append(")");
                {
                    const auto first = writer_.output_.size();
                    writer_.finishStatus();
                    writer_.indentOutput(first, false);
                }
                break;
            case IrOpcode::EndValueLifetime:
                if (epoch)
                {
                    // All selected descriptors are physically omitted. The
                    // original first successful Store may invoke allocation
                    // callbacks; observe its following End before caching.
                    writer_.append("        if (!epochExclusiveValid");
                    writer_.number(projection.first);
                    writer_.append(")\n        {\n");
                    if (writer_.exclusiveInlineBody_)
                    {
                        writer_.append("            const auto validity = Exclusive\n"
                                       "                ? cpp_runtime::MemoryDomain::Validity::ExclusiveValid\n"
                                       "                : state.memory.classifyValidity();\n");
                    }
                    else
                    {
                        writer_.append("            const auto validity = state.memory.classifyValidity();\n");
                    }
                    writer_.append("            if (validity == cpp_runtime::MemoryDomain::Validity::Invalid)\n");
                    writer_.append("            {\n                return ");
                    writer_.failure("DiagnosticCode::InternalFailure");
                    writer_.append(";\n            }\n            epochExclusiveValid");
                    writer_.number(projection.first);
                    writer_.append(" = epochBase");
                    writer_.number(projection.first);
                    writer_.append(" != nullptr &&\n");
                    writer_.append(
                        "                validity == cpp_runtime::MemoryDomain::Validity::ExclusiveValid;\n");
                    writer_.append("        }\n");
                    break;
                }
                [[fallthrough]];
            default:
            {
                // Unproved regions retain every original End validity check.
                const auto first = writer_.output_.size();
                writer_.emitInstruction(instruction);
                writer_.indentOutput(first);
                break;
            }
            }
            if (id == end)
            {
                break;
            }
        }
        writer_.append("    }\n");
        return end;
    }

    // Emit the same checked path operations with statically known owner types.
    // Every access obtains the descriptor's current root and saved indices;
    // writes resolve again after earlier COW or callbacks, never reuse a read.
    [[nodiscard]] bool emitPointer(IrRegister reference, bool writable, bool parent = false)
    {
        const auto path = writer_.staticReferences_.path(writer_.program_, reference);
        if (path.root == kInvalidIrRegister || (parent && path.size == 0))
        {
            return false;
        }
        writer_.append("        const auto staticView = ");
        writer_.reg(reference);
        writer_.append(".view();\n        if (staticView.root == nullptr)\n        {\n            return ");
        writer_.failure("DiagnosticCode::InvalidReferenceAccess");
        writer_.append(";\n        }\n        auto* staticPath0 = static_cast<");
        if (!writable)
        {
            writer_.append("const ");
        }
        writer_.registerType(path.root);
        writer_.append("*>(staticView.root);\n");
        const std::size_t count = path.size - (parent ? 1U : 0U);
        for (std::size_t index = 0; index < count; ++index)
        {
            const auto& step = writer_.program_.instruction(path.steps[path.size - index - 1]);
            writer_.append("        const auto staticStep");
            writer_.number(index);
            writer_.append(" = staticPath");
            writer_.number(index);
            if (step.opcode == IrOpcode::ReferenceStructField)
            {
                writer_.append("->template field<");
                writer_.number(step.fieldIndex);
                writer_.append("U>();\n");
            }
            else
            {
                const auto type = writer_.program_.registerType(step.first);
                const auto arrayType =
                    type == ValueType::Reference
                        ? writer_.program_.referenceType(writer_.program_.registerReferenceType(step.first)).target.type
                        : type;
                writer_.append(writable && arrayType != ValueType::FixedArray ? "->mutableElement(state.memory, "
                                                                              : "->element(");
                writer_.append("staticView.steps[");
                writer_.number(index);
                writer_.append("U].index);\n");
            }
            writer_.append("        if (!staticStep");
            writer_.number(index);
            writer_.append(")\n        {\n            return ");
            writer_.append("std::unexpected(Failure{\n                staticStep");
            writer_.number(index);
            writer_.append(".error(),\n                ");
            writer_.location(writer_.range_);
            writer_.append(",\n                ");
            writer_.number(writer_.function_);
            writer_.append("U});\n        }\n        auto* staticPath");
            writer_.number(index + 1);
            writer_.append(" = *staticStep");
            writer_.number(index);
            writer_.append(";\n");
        }
        writer_.append("        auto* staticLeaf = staticPath");
        writer_.number(count);
        writer_.append(";\n");
        return true;
    }

    [[nodiscard]] bool emitLoad(const IrInstruction& instruction)
    {
        const auto type = writer_.program_.registerType(instruction.result);
        if (!scalar(type) ||
            writer_.staticReferences_.path(writer_.program_, instruction.first).root == kInvalidIrRegister)
        {
            return false;
        }
        writer_.append("    {\n");
        static_cast<void>(emitPointer(instruction.first, false));
        writer_.append("        ");
        writer_.reg(instruction.result);
        writer_.append(" = *staticLeaf;\n    }\n");
        return true;
    }

    [[nodiscard]] bool emitStore(const IrInstruction& instruction)
    {
        const auto path = writer_.staticReferences_.path(writer_.program_, instruction.first);
        if (!scalar(writer_.program_.registerType(instruction.second)) || path.root == kInvalidIrRegister)
        {
            return false;
        }
        writer_.append("    {\n");
        static_cast<void>(emitPointer(instruction.first, true, path.size != 0));
        if (path.size == 0)
        {
            writer_.append("        *staticLeaf = ");
            writer_.reg(instruction.second);
            writer_.append(";\n    }\n");
            return true;
        }
        const auto& last = writer_.program_.instruction(path.steps[0]);
        writer_.append("        const auto value = ");
        if (last.opcode == IrOpcode::ReferenceStructField)
        {
            writer_.append("cpp_runtime::writeField<");
            writer_.number(last.fieldIndex);
            writer_.append("U>(*staticLeaf, ");
        }
        else
        {
            writer_.append("staticLeaf->set(state.memory, staticView.steps[");
            writer_.number(path.size - 1);
            writer_.append("U].index, ");
        }
        writer_.reg(instruction.second);
        writer_.append(")");
        writer_.finishStatus();
        return true;
    }

    [[nodiscard]] IrInstructionId emitAdjacent(const IrInstruction& projection)
    {
        if (projection.opcode == IrOpcode::MakeReference && projection.next != kInvalidIrInstructionId &&
            writer_.hasPathReferences_ && !writer_.hasMappedReferences_ && !writer_.partitioned_ &&
            !writer_.hasForeign_ && !writer_.hasScheduled_ && !writer_.options_.publishManagedReferences)
        {
            const auto endpoint = writer_.staticReferences_.dequeEndpointLoad(writer_.program_, projection.result);
            if (endpoint != kInvalidIrInstructionId)
            {
                const auto& element = writer_.program_.instruction(projection.next);
                writer_.range_ = element.range;
                writer_.append("    {\n        const auto read = ");
                writer_.reg(projection.first);
                writer_.append(element.immediate == static_cast<std::int64_t>(ContainerProjection::Front)
                                   ? ".tryFront("
                                   : ".tryBack(");
                writer_.reg(writer_.program_.instruction(endpoint).result);
                writer_.append(");\n        if (!read || !*read)\n        {\n            return ");
                writer_.failure("read ? DiagnosticCode::BoundsViolation : read.error()");
                writer_.append(";\n        }\n    }\n");
                return endpoint;
            }
            if (const auto pair = emitMatrixStorePair(); pair != kInvalidIrInstructionId)
            {
                return pair;
            }
            // A freshly taken matrix root has a known address until this non-calling projection.
            const auto& program = writer_.program_;
            const auto& next = program.instruction(projection.next);
            const bool literal = next.opcode == IrOpcode::LoadI32;
            const auto elementId = literal ? next.next : projection.next;
            if (elementId != kInvalidIrInstructionId)
            {
                const auto& element = program.instruction(elementId);
                if (element.opcode == IrOpcode::ReferenceContainerElement &&
                    element.immediate == static_cast<std::int64_t>(ContainerProjection::Matrix) &&
                    element.first == projection.result)
                {
                    return emitMatrixStore(element, &projection, literal ? &next : nullptr);
                }
            }
        }
        if (projection.opcode == IrOpcode::ReferenceContainerElement &&
            projection.immediate == static_cast<std::int64_t>(ContainerProjection::Matrix))
        {
            return emitMatrixStore(projection);
        }
        if (!writer_.hasPathReferences_ || writer_.hasMappedReferences_ ||
            projection.opcode != IrOpcode::ReferenceStructField || projection.next == kInvalidIrInstructionId)
        {
            return kInvalidIrInstructionId;
        }
        const auto& load = writer_.program_.instruction(projection.next);
        if (load.opcode != IrOpcode::LoadReference || load.first != projection.result)
        {
            return kInvalidIrInstructionId;
        }
        const auto scalar = writer_.program_.registerType(load.result);
        if (!isIntegerType(scalar) && !isFloatingType(scalar) && scalar != ValueType::Bool && scalar != ValueType::Char)
        {
            return kInvalidIrInstructionId;
        }
        const auto update = updateEnd(projection, load);
        // Mandatory verification proves one block and exact scalar/reference
        // types. The checked scalar copy cannot fail or invalidate its leaf.
        writer_.range_ = projection.range;
        writer_.append("    {\n        const auto value = ");
        writer_.reg(projection.result);
        writer_.append(".template fieldLoad<");
        writer_.number(projection.fieldIndex);
        writer_.append("U");
        const auto path = writer_.staticReferences_.path(writer_.program_, projection.first);
        if (path.size == 1 && writer_.program_.instruction(path.steps[0]).opcode == IrOpcode::ReferenceArrayElement)
        {
            writer_.append(", ");
            writer_.registerType(path.root);
        }
        writer_.append(">(");
        writer_.reg(projection.first);
        writer_.append(")");
        writer_.finishValue(load.result);
        if (update == kInvalidIrInstructionId)
        {
            return projection.next;
        }
        // The sole intervening instruction uses the original arithmetic mode.
        // It cannot replace either descriptor or defer a side effect to a call.
        writer_.instruction_ = load.next;
        writer_.emitInstruction(writer_.program_.instruction(load.next));
        const auto& store = writer_.program_.instruction(update);
        writer_.instruction_ = update;
        writer_.range_ = store.range;
        if (emitStore(store))
        {
            return update;
        }
        writer_.append("    {\n        const auto value = ");
        writer_.reg(store.first);
        writer_.append(".template storeField<");
        writer_.number(projection.fieldIndex);
        writer_.append("U>(state.memory, ");
        writer_.reg(projection.first);
        writer_.append(", ");
        writer_.reg(store.second);
        writer_.append(")");
        writer_.finishStatus();
        return update;
    }

private:
    [[nodiscard]] IrInstructionId emitMatrixStorePair()
    {
        if (writer_.readOnlyCalls_.enabled())
        {
            return kInvalidIrInstructionId;
        }
        const auto& program = writer_.program_;
        const auto pair = MatrixStorePair::select(program, writer_.instruction_);
        if (pair.first.root == nullptr)
        {
            return kInvalidIrInstructionId;
        }
        for (const auto* store : {&pair.first, &pair.second})
        {
            const auto path = writer_.staticReferences_.path(program, store->root->result);
            if (path.root != store->root->first || path.size != 0 ||
                !scalar(program.registerType(store->write->second)))
            {
                return kInvalidIrInstructionId;
            }
            for (const auto* end : {store->endElement, store->endRoot})
            {
                if (writer_.scalarReferenceLoops_.cache(end->first) != nullptr ||
                    writer_.readOnlyGlobals_.borrowed(end->first))
                {
                    return kInvalidIrInstructionId;
                }
            }
        }
        writer_.append("    if (");
        writer_.reg(pair.first.root->first);
        writer_.append(".trySetAdjacent(state.memory,\n        ");
        writer_.reg(pair.first.element->second);
        writer_.append(", ");
        writer_.number(static_cast<std::uint64_t>(pair.first.column->immediate));
        writer_.append("U, ");
        writer_.reg(pair.first.write->second);
        writer_.append(", ");
        writer_.reg(pair.second.write->second);
        writer_.append("))\n    {\n");
        auto start = writer_.output_.size();
        for (const auto* store : {&pair.first, &pair.second})
        {
            writer_.instruction_ = store->root->next;
            writer_.emitInstruction(*store->column);
            writer_.emitEndLifetimeState(store->endElement->first);
            writer_.emitEndLifetimeState(store->endRoot->first);
        }
        writer_.indentOutput(start);
        writer_.append("    }\n    else\n    {\n");
        start = writer_.output_.size();
        for (const auto* store : {&pair.first, &pair.second})
        {
            // Same two ordinary stores preserve partial success, COW allocation
            // and the original diagnostic/validity boundary for each assignment.
            static_cast<void>(emitMatrixStore(*store->element, store->root, store->column));
        }
        writer_.indentOutput(start);
        writer_.append("    }\n");
        return pair.second.last;
    }

    // A local matrix, a scalar RHS and the immediate end of the coordinate
    // reference need no persistent descriptor. Check the coordinate before the
    // RHS and let the ordinary matrix store detach only after the RHS succeeds.
    [[nodiscard]] IrInstructionId emitMatrixStore(const IrInstruction& projection,
                                                  const IrInstruction* root = nullptr,
                                                  const IrInstruction* literal = nullptr)
    {
        const auto& program = writer_.program_;
        const auto path = writer_.staticReferences_.path(program, projection.first);
        if ((root == nullptr && (path.root == kInvalidIrRegister || path.size != 0)) ||
            (root != nullptr && root->global == kInvalidIrGlobalId && path.root != root->first) ||
            projection.next == kInvalidIrInstructionId || writer_.readOnlyCalls_.enabled())
        {
            return kInvalidIrInstructionId;
        }
        const auto& first = program.instruction(projection.next);
        const bool readModify = first.opcode == IrOpcode::LoadReference;
        if (readModify && (first.first != projection.result || first.next == kInvalidIrInstructionId ||
                           updateEnd(projection, first) == kInvalidIrInstructionId))
        {
            return kInvalidIrInstructionId;
        }
        const auto rhsId = readModify ? first.next : projection.next;
        const auto& rhs = program.instruction(rhsId);
        auto storeId = rhsId;
        if (rhs.opcode != IrOpcode::StoreReference)
        {
            if (!integerArithmetic(rhs.opcode) || rhs.next == kInvalidIrInstructionId)
            {
                return kInvalidIrInstructionId;
            }
            storeId = rhs.next;
        }
        const auto& store = program.instruction(storeId);
        if (store.opcode != IrOpcode::StoreReference || store.first != projection.result ||
            !scalar(program.registerType(store.second)) || (storeId != rhsId && store.second != rhs.result) ||
            store.next == kInvalidIrInstructionId)
        {
            return kInvalidIrInstructionId;
        }
        const auto& end = program.instruction(store.next);
        if (end.opcode != IrOpcode::EndValueLifetime || end.first != projection.result)
        {
            return kInvalidIrInstructionId;
        }
        if (root != nullptr)
        {
            if (end.next == kInvalidIrInstructionId)
            {
                return kInvalidIrInstructionId;
            }
            const auto& rootEnd = program.instruction(end.next);
            if (rootEnd.opcode != IrOpcode::EndValueLifetime || rootEnd.first != root->result ||
                writer_.scalarReferenceLoops_.cache(end.first) != nullptr ||
                writer_.scalarReferenceLoops_.cache(rootEnd.first) != nullptr ||
                writer_.readOnlyGlobals_.borrowed(end.first) || writer_.readOnlyGlobals_.borrowed(rootEnd.first))
            {
                return kInvalidIrInstructionId;
            }
            if (literal != nullptr)
            {
                writer_.instruction_ = root->next;
                writer_.emitInstruction(*literal);
            }
        }
        writer_.range_ = projection.range;
        writer_.append("    {\n        const auto matrixRow = ");
        writer_.reg(projection.second);
        writer_.append(";\n        const auto matrixColumn = ");
        writer_.reg(projection.third);
        if (root != nullptr)
        {
            writer_.append(";\n        auto* matrix = &");
            if (root->global == kInvalidIrGlobalId)
            {
                writer_.reg(root->first);
            }
            else
            {
                writer_.globalValue(root->global);
            }
            writer_.append(";\n");
        }
        else
        {
            writer_.append(";\n        auto* matrix = static_cast<");
            writer_.registerType(path.root);
            writer_.append("*>(");
            writer_.reg(projection.first);
            writer_.append(".view().root);\n        if (matrix == nullptr)\n        {\n            return ");
            writer_.failure(
                "cpp_runtime::arraySize(matrixRow) && cpp_runtime::arraySize(matrixColumn)\n"
                "                    ? DiagnosticCode::InvalidReferenceAccess : DiagnosticCode::BoundsViolation");
            writer_.append(";\n        }\n");
        }
        writer_.append("        const auto target = matrix->scalarTarget(state.memory, matrixRow, matrixColumn);\n"
                       "        if (!target)\n        {\n            return ");
        writer_.failure("target.error()");
        writer_.append(";\n        }\n");
        if (readModify)
        {
            // Only non-calling integer arithmetic follows the read. A shared
            // target is read in place and detached by set() only after success.
            writer_.append("        ");
            writer_.reg(first.result);
            writer_.append(" = *target->element;\n");
        }
        if (storeId != rhsId)
        {
            writer_.instruction_ = rhsId;
            const auto beginning = writer_.output_.size();
            writer_.emitInstruction(rhs);
            writer_.indentOutput(beginning);
        }
        writer_.instruction_ = storeId;
        writer_.range_ = store.range;
        writer_.append("        if (target->writable)\n        {\n            *target->element = ");
        writer_.reg(store.second);
        writer_.append(";\n        }\n        else\n        {\n");
        const auto fallback = writer_.output_.size();
        writer_.append("        const auto value = matrix->set(state.memory, matrixRow, matrixColumn, ");
        writer_.reg(store.second);
        writer_.append(")");
        writer_.finishStatus();
        writer_.indentOutput(fallback);
        if (root != nullptr)
        {
            // These two descriptors are non-owning. Resetting the second cannot change an
            // exclusively owned domain. A shared domain can still fail at either boundary.
            writer_.instruction_ = store.next;
            writer_.range_ = end.range;
            const auto ends = writer_.output_.size();
            writer_.emitEndLifetimeState(end.first);
            writer_.append("    const auto validity = state.memory.classifyValidity();\n"
                           "    if (validity == cpp_runtime::MemoryDomain::Validity::Invalid)\n    {\n        return ");
            writer_.failure("DiagnosticCode::InternalFailure");
            writer_.append(";\n    }\n");
            writer_.instruction_ = end.next;
            const auto& rootEnd = program.instruction(end.next);
            writer_.range_ = rootEnd.range;
            writer_.emitEndLifetimeState(rootEnd.first);
            writer_.append("    if (validity == cpp_runtime::MemoryDomain::Validity::SharedValid && "
                           "!state.memory.valid())\n    {\n        return ");
            writer_.failure("DiagnosticCode::InternalFailure");
            writer_.append(";\n    }\n");
            writer_.indentOutput(ends);
            writer_.append("    }\n");
            return end.next;
        }
        writer_.append("    }\n");
        return storeId;
    }

    void emitRegionField(std::uint32_t field, IrRegister destination)
    {
        writer_.append("        {\n            const auto value = regionElement->template field<");
        writer_.number(field);
        writer_.append("U>();\n            if (!value)\n            {\n                return ");
        writer_.failure("value.error()", "                    ");
        writer_.append(";\n            }\n");
        if (destination != kInvalidIrRegister)
        {
            writer_.append("            ");
            writer_.reg(destination);
            writer_.append(" = **value;\n");
        }
        writer_.append("        }\n");
    }

    [[nodiscard]] static bool scalar(ValueType type) noexcept
    {
        return isIntegerType(type) || isFloatingType(type) || type == ValueType::Bool || type == ValueType::Char;
    }

    [[nodiscard]] IrInstructionId updateEnd(const IrInstruction& projection, const IrInstruction& load) const
    {
        if (load.next == kInvalidIrInstructionId || !isIntegerType(writer_.program_.registerType(load.result)) ||
            writer_.program_.registerEnumType(load.result) != kInvalidIrEnumId)
        {
            return kInvalidIrInstructionId;
        }
        const auto& operation = writer_.program_.instruction(load.next);
        if (!integerArithmetic(operation.opcode) || operation.first != load.result ||
            operation.next == kInvalidIrInstructionId)
        {
            return kInvalidIrInstructionId;
        }
        const auto& store = writer_.program_.instruction(operation.next);
        return store.opcode == IrOpcode::StoreReference && store.first == projection.result &&
                       store.second == operation.result
                   ? operation.next
                   : kInvalidIrInstructionId;
    }

    [[nodiscard]] static bool integerArithmetic(IrOpcode opcode) noexcept
    {
        switch (opcode)
        {
        case IrOpcode::AddI32Checked:
        case IrOpcode::SubtractI32Checked:
        case IrOpcode::MultiplyI32Checked:
        case IrOpcode::DivideI32Checked:
        case IrOpcode::RemainderI32Checked:
            return true;
        default:
            return false;
        }
    }

    Writer& writer_;
};

}
