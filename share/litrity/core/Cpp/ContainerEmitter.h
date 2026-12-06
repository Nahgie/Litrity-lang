#pragma once

#include "Compiler/TypedIR.h"

#include <algorithm>
#include <array>
#include <limits>

namespace litrity::cpp_detail
{

template <typename Writer> class ContainerEmitter
{
public:
    explicit ContainerEmitter(Writer& writer) noexcept
        : writer_(writer)
    {
    }

    // Every allocation in this leaf belongs to a local scalar container or
    // its frame descriptors. No parameter, global, callback or return can
    // retain it after the function destroys its last owner.
    [[nodiscard]] bool privateScalarContainerLeaf(const IrFunction& function) const
    {
        const auto& program = writer_.program_;
        const auto scalar = [](ValueType type)
        {
            return isIntegerType(type) || type == ValueType::Bool;
        };
        if (!scalar(function.returnType) || program.integerOverflowMode() != IntegerOverflowMode::Wrapping)
        {
            return false;
        }
        for (std::uint32_t i = 0; i < function.parameterCount; ++i)
        {
            if (!scalar(program.registerType(program.parameterRegister(function.parameterOffset + i))))
            {
                return false;
            }
        }
        bool container = false;
        for (std::uint32_t i = 0; i < function.registerCount; ++i)
        {
            const auto reg = function.firstRegister + i;
            const auto type = program.registerType(reg);
            if (type == ValueType::Container)
            {
                const auto& value = program.containerType(program.registerContainerType(reg));
                if (value.value.type != ValueType::I32 ||
                    (value.kind != ContainerKind::Queue && value.kind != ContainerKind::Deque &&
                     !(value.kind == ContainerKind::FlatMap && value.key.type == ValueType::I32)))
                {
                    return false;
                }
                container = true;
            }
            else if (!scalar(type) && type != ValueType::Reference && type != ValueType::ContainerCursor)
            {
                return false;
            }
        }
        if (!container)
        {
            return false;
        }
        using Op = IrOpcode;
        for (std::uint32_t i = 0; i < function.blockCount; ++i)
        {
            const auto& block = program.block(function.firstBlock + i);
            for (auto id = block.firstInstruction; id != kInvalidIrInstructionId; id = program.instruction(id).next)
            {
                const auto& op = program.instruction(id);
                if (op.global != kInvalidIrGlobalId || writer_.stop_.stop_requested())
                {
                    return false;
                }
                switch (op.opcode)
                {
                case Op::LoadI32:
                case Op::LoadBool:
                case Op::Move:
                case Op::AddI32Checked:
                case Op::SubtractI32Checked:
                case Op::MultiplyI32Checked:
                case Op::RemainderI32Checked:
                case Op::ConvertIntegerChecked:
                case Op::ConvertNumericChecked:
                case Op::LessI32:
                case Op::EqualI32:
                case Op::NotEqualI32:
                case Op::Jump:
                case Op::JumpIfFalse:
                case Op::Return:
                case Op::MakeContainer:
                case Op::ContainerCall:
                case Op::MakeReference:
                case Op::LoadReference:
                case Op::ReferenceContainerElement:
                case Op::EndValueLifetime:
                case Op::ContainerCursorBegin:
                case Op::ContainerCursorNext:
                case Op::ContainerCursorRead:
                case Op::ContainerCursorEnd:
                    break;
                default:
                    return false;
                }
            }
        }
        return true;
    }

    // At the body's final jump the first store and both descriptor lifetimes
    // have completed. A regular last iteration reconstructs all live temporaries.
    void emitMatrixWritePrefix(IrBlockId body)
    {
        using Op = IrOpcode;
        const auto& program = writer_.program_;
        if (program.integerOverflowMode() != IntegerOverflowMode::Wrapping || writer_.readOnlyCalls_.enabled())
        {
            return;
        }
        constexpr std::array bodyOps{Op::MakeReference,
                                     Op::LoadI32,
                                     Op::DivideI32Checked,
                                     Op::LoadI32,
                                     Op::RemainderI32Checked,
                                     Op::ReferenceContainerElement,
                                     Op::AddI32Checked,
                                     Op::StoreReference,
                                     Op::EndValueLifetime,
                                     Op::EndValueLifetime,
                                     Op::Jump};
        const auto store = matchBlock(body, bodyOps);
        if (!store[0])
        {
            return;
        }
        const auto& root = *store[0];
        const auto& row = *store[2];
        const auto& column = *store[4];
        const auto& element = *store[5];
        const auto& add = *store[6];
        const auto index = row.first;
        const auto width = store[1]->immediate;
        if (root.global != kInvalidIrGlobalId || root.first == kInvalidIrRegister || width <= 0 ||
            width > std::numeric_limits<std::int32_t>::max() || width != store[3]->immediate ||
            row.second != store[1]->result || column.first != index || column.second != store[3]->result ||
            element.immediate != static_cast<std::int64_t>(ContainerProjection::Matrix) ||
            element.first != root.result || element.second != row.result || element.third != column.result ||
            (add.first != index && add.second != index) || store[7]->first != element.result ||
            store[7]->second != add.result || store[8]->first != element.result || store[9]->first != root.result ||
            program.registerType(index) != ValueType::I32 || program.registerType(root.first) != ValueType::Container)
        {
            return;
        }
        const auto& type = program.containerType(program.registerContainerType(root.first));
        if (type.kind != ContainerKind::Matrix || type.value.type != ValueType::I32)
        {
            return;
        }
        constexpr std::array latchOps{Op::Move, Op::LoadI32, Op::AddI32Checked, Op::Move, Op::Jump};
        const auto latch = matchBlock(store.back()->target, latchOps);
        if (!latch[0] || latch[0]->first != index || latch[1]->immediate != 1 || latch[2]->first != index ||
            latch[2]->second != latch[1]->result || latch[3]->result != index || latch[3]->first != latch[2]->result)
        {
            return;
        }
        constexpr std::array headerOps{Op::LessI32, Op::JumpIfFalse, Op::Jump};
        const auto header = matchBlock(latch.back()->target, headerOps);
        if (!header[0] || header[0]->first != index || header[1]->first != header[0]->result ||
            header[2]->target != body)
        {
            return;
        }
        const auto bound = header[0]->second;
        const auto offset = add.first == index ? add.second : add.first;
        // Reject aliasing IR, including an RHS base overwritten in the latch.
        std::array distinct{index,
                            bound,
                            offset,
                            store[1]->result,
                            row.result,
                            store[3]->result,
                            column.result,
                            add.result,
                            latch[0]->result,
                            latch[1]->result,
                            latch[2]->result};
        std::ranges::sort(distinct);
        if (std::ranges::adjacent_find(distinct) != distinct.end() ||
            !std::ranges::all_of(distinct,
                                 [&](IrRegister reg)
                                 {
                                     return program.registerType(reg) == ValueType::I32 &&
                                            program.registerEnumType(reg) == kInvalidIrEnumId;
                                 }))
        {
            return;
        }
        writer_.append("    if constexpr (!Metered)\n    {\n        ");
        writer_.reg(root.first);
        writer_.append(".fillLinearMiddle(state.memory, ");
        writer_.reg(index);
        writer_.append(", ");
        writer_.reg(bound);
        writer_.append(", ");
        writer_.number(static_cast<std::uint64_t>(width));
        writer_.append("U, ");
        writer_.reg(offset);
        writer_.append(");\n    }\n");
    }

    void emitIntegerMapBuild(IrBlockId body, IrInstructionId receiver)
    {
        using Op = IrOpcode;
        const auto& program = writer_.program_;
        const auto& block = program.block(body);
        if (block.lastInstruction == kInvalidIrInstructionId ||
            program.instruction(block.lastInstruction).opcode != Op::Jump)
        {
            return;
        }
        const auto latchId = program.instruction(block.lastInstruction).target;
        constexpr std::array latchOps{Op::Move, Op::LoadI32, Op::AddI32Checked, Op::Move, Op::Jump};
        const auto latch = matchBlock(latchId, latchOps);
        if (!latch[0])
        {
            return;
        }
        constexpr std::array headerOps{Op::LessI32, Op::JumpIfFalse, Op::Jump};
        const auto headerId = latch.back()->target;
        const auto header = matchBlock(headerId, headerOps);
        const auto index = latch[0]->first;
        if (!header[0] || header[2]->target != body || header[0]->first != index ||
            header[1]->first != header[0]->result || latch[1]->immediate != 1 || latch[2]->first != index ||
            latch[2]->second != latch[1]->result || latch[3]->result != index || latch[3]->first != latch[2]->result)
        {
            return;
        }
        const auto bound = header[0]->second;
        std::array controls{index, bound, latch[0]->result, latch[1]->result, latch[2]->result, header[0]->result};
        std::ranges::sort(controls);
        if (std::ranges::adjacent_find(controls) != controls.end())
        {
            return;
        }
        auto rootId = block.firstInstruction;
        for (; rootId != block.lastInstruction; rootId = program.instruction(rootId).next)
        {
            const auto& op = program.instruction(rootId);
            if (op.opcode == Op::MakeReference)
            {
                break;
            }
            if (op.opcode != Op::Move && op.opcode != Op::LoadI32 && op.opcode != Op::AddI32Checked &&
                op.opcode != Op::SubtractI32Checked && op.opcode != Op::MultiplyI32Checked &&
                op.opcode != Op::RemainderI32Checked)
            {
                return;
            }
            if (op.result == index || op.result == bound || program.registerType(op.result) != ValueType::I32)
            {
                return;
            }
        }
        const auto& root = program.instruction(rootId);
        if (rootId != receiver || root.opcode != Op::MakeReference ||
            !writer_.staticReferences_.immediateContainerReceiver(program, root.result) ||
            writer_.localScalarMaps_.owns(root.first))
        {
            return;
        }
        const auto& write = program.instruction(root.next);
        const auto& type = program.containerType(write.containerType);
        if (type.kind != ContainerKind::FlatMap || type.key.type != ValueType::I32 ||
            type.value.type != ValueType::I32 || type.key.enumType != kInvalidIrEnumId ||
            type.value.enumType != kInvalidIrEnumId ||
            write.unsignedImmediate != static_cast<std::uint64_t>(ContainerOperation::Write) ||
            write.argumentCount != 2 || program.instruction(write.next).next != block.lastInstruction)
        {
            return;
        }
        const auto scalar = [&](IrInstructionId id)
        {
            writer_.instruction_ = id;
            const auto start = writer_.output_.size();
            writer_.emitInstruction(program.instruction(id));
            writer_.indentOutput(start, true, 3);
        };
        writer_.append("    if constexpr (!Metered)\n    {\n        if (auto* entries = ");
        writer_.reg(root.first);
        writer_.append(".prepareIntegerWrites(state.memory, ");
        writer_.reg(index);
        writer_.append(", ");
        writer_.reg(bound);
        // The caller already evaluated the first key and value. Keep every
        // subsequent expression and its failure location in source order.
        writer_.append("))\n        {\n            for (;;)\n            {\n");
        writer_.range_ = write.range;
        writer_.append("                const auto stored = ");
        writer_.reg(root.first);
        writer_.append(".writePreparedInteger(*entries, ");
        writer_.reg(program.callArgument(write.argumentOffset));
        writer_.append(", ");
        writer_.reg(program.callArgument(write.argumentOffset + 1));
        writer_.append(
            ");\n                if (!stored || !state.memory.valid())\n                {\n                    return ");
        writer_.failure("stored ? DiagnosticCode::InternalFailure : stored.error()");
        writer_.append(";\n                }\n");
        for (auto id = program.block(latchId).firstInstruction; id != program.block(latchId).lastInstruction;
             id = program.instruction(id).next)
        {
            scalar(id);
        }
        scalar(program.block(headerId).firstInstruction);
        writer_.append("                if (!");
        writer_.reg(header[0]->result);
        writer_.append(")\n                {\n                    break;\n                }\n");
        for (auto id = block.firstInstruction; id != rootId; id = program.instruction(id).next)
        {
            scalar(id);
        }
        writer_.append("            }\n");
        writer_.emitProjectionEntry(header[1]->target);
        writer_.append("            goto ");
        writer_.blockLabel(header[1]->target);
        writer_.append(";\n        }\n    }\n");
        writer_.instruction_ = receiver;
    }

    void emitSequenceLoop(IrBlockId body, bool atEntry)
    {
        using Op = IrOpcode;
        const auto& program = writer_.program_;
        if (program.integerOverflowMode() != IntegerOverflowMode::Wrapping)
        {
            return;
        }
        constexpr std::array pushOps{Op::AddI32Checked, Op::MakeReference, Op::ContainerCall, Op::EndValueLifetime,
                                     Op::Jump};
        constexpr std::array popOps{Op::MakeReference, Op::ContainerCall, Op::EndValueLifetime, Op::AddI32Checked,
                                    Op::Move, Op::Jump};
        const auto push = matchBlock(body, pushOps);
        const auto pop = matchBlock(body, popOps);
        if (!push[0] && !pop[0])
        {
            return;
        }
        const bool inserting = push[0] != nullptr;
        const auto& root = *(inserting ? push[1] : pop[0]);
        const auto& call = *(inserting ? push[2] : pop[1]);
        const auto& end = *(inserting ? push[3] : pop[2]);
        const auto& add = *(inserting ? push[0] : pop[3]);
        const auto operation = static_cast<ContainerOperation>(call.unsignedImmediate);
        if (root.global != kInvalidIrGlobalId || root.first == kInvalidIrRegister ||
            program.registerType(root.first) != ValueType::Container || call.first != root.result ||
            end.first != root.result)
        {
            return;
        }
        const auto& type = program.containerType(call.containerType);
        if ((type.kind != ContainerKind::Queue && type.kind != ContainerKind::Deque) ||
            type.value.type != ValueType::I32 || type.value.enumType != kInvalidIrEnumId)
        {
            return;
        }
        constexpr std::array latchOps{Op::Move, Op::LoadI32, Op::AddI32Checked, Op::Move, Op::Jump};
        const auto latch = matchBlock((inserting ? push.back() : pop.back())->target, latchOps);
        if (!latch[0])
        {
            return;
        }
        const auto index = latch[0]->first;
        constexpr std::array headerOps{Op::LessI32, Op::JumpIfFalse, Op::Jump};
        const auto header = matchBlock(latch.back()->target, headerOps);
        if (!header[0] || header[0]->first != index || header[1]->first != header[0]->result ||
            header[2]->target != body || latch[1]->immediate != 1 || latch[2]->first != index ||
            latch[2]->second != latch[1]->result || latch[3]->result != index || latch[3]->first != latch[2]->result)
        {
            return;
        }
        const auto bound = header[0]->second;
        const auto scalar = inserting ? (add.first == index ? add.second : add.first) : pop[4]->result;
        if (inserting)
        {
            if ((operation != ContainerOperation::PushBack && operation != ContainerOperation::PushFront) ||
                call.argumentCount != 1 || program.callArgument(call.argumentOffset) != add.result ||
                (add.first != index && add.second != index) || call.result != kInvalidIrRegister)
            {
                return;
            }
        }
        else if ((operation != ContainerOperation::PopFront && operation != ContainerOperation::PopBack) ||
                 call.argumentCount != 0 || add.first != scalar || add.second != call.result ||
                 pop[4]->first != add.result)
        {
            return;
        }
        std::array registers{index, bound, scalar, add.result, latch[0]->result, latch[1]->result, latch[2]->result};
        std::ranges::sort(registers);
        if (std::ranges::adjacent_find(registers) != registers.end() ||
            !std::ranges::all_of(registers, [&](IrRegister reg) {
                return program.registerType(reg) == ValueType::I32 && program.registerEnumType(reg) == kInvalidIrEnumId;
            }) || (!inserting && std::ranges::binary_search(registers, call.result)))
        {
            return;
        }
        if (atEntry)
        {
            if (!writer_.staticReferences_.immediateContainerReceiver(program, root.result))
            {
                return;
            }
            writer_.append("    if constexpr (!Metered)\n    {\n        ");
            if (inserting)
            {
                writer_.append("auto built = ");
                writer_.reg(root.first);
                writer_.append(operation == ContainerOperation::PushFront ? ".template tryBuildLinear<true>("
                                                                         : ".template tryBuildLinear<false>(");
                writer_.append("state.memory, ");
                writer_.reg(index);
                writer_.append(", ");
                writer_.reg(bound);
                writer_.append(", ");
                writer_.reg(scalar);
                writer_.append(");\n        if (!built)\n        {\n            return ");
                writer_.range_ = call.range;
                writer_.failure("built.error()");
                writer_.append(";\n        }\n        if (*built)\n        {\n            ");
                writer_.reg(add.result);
                writer_.append(" = runtime::wrappingAdd(");
                writer_.reg(scalar);
                writer_.append(", ");
                writer_.reg(bound);
                writer_.append(" - 1);\n");
            }
            else
            {
                writer_.append("if (");
                writer_.reg(root.first);
                writer_.append(operation == ContainerOperation::PopBack ? ".template tryDrainSum<true>("
                                                                        : ".template tryDrainSum<false>(");
                writer_.append("state.memory, ");
                writer_.reg(index);
                writer_.append(", ");
                writer_.reg(bound);
                writer_.append(", ");
                writer_.reg(scalar);
                writer_.append(", ");
                writer_.reg(call.result);
                writer_.append("))\n        {\n            ");
                writer_.reg(add.result);
                writer_.append(" = ");
                writer_.reg(scalar);
                writer_.append(";\n");
            }
            // Allocation or final-owner destruction may have crossed the
            // upstream boundary. Preserve the original lifetime-end check.
            writer_.range_ = end.range;
            writer_.append("            if (!state.memory.valid())\n            {\n                return ");
            writer_.failure("DiagnosticCode::InternalFailure");
            writer_.append(";\n            }\n            ");
            writer_.reg(index);
            writer_.append(" = ");
            writer_.reg(bound);
            writer_.append(" - 1;\n");
            const auto target = (inserting ? push.back() : pop.back())->target;
            writer_.emitProjectionEntry(target);
            writer_.append("            goto ");
            writer_.blockLabel(target);
            writer_.append(";\n        }\n    }\n");
            return;
        }
        writer_.append("    if constexpr (!Metered)\n    {\n        ");
        if (inserting)
        {
            writer_.append("auto batch = ");
        }
        writer_.reg(root.first);
        writer_.append(inserting ? ".template pushLinearMiddle<" : ".template popSumMiddle<");
        writer_.append(operation == ContainerOperation::PushFront || operation == ContainerOperation::PopBack
                           ? "true>(state.memory, "
                           : "false>(state.memory, ");
        writer_.reg(index);
        writer_.append(", ");
        writer_.reg(bound);
        writer_.append(", ");
        writer_.reg(scalar);
        writer_.append(");\n");
        if (inserting)
        {
            writer_.range_ = call.range;
            writer_.append("        if (!batch)\n        {\n            return ");
            writer_.failure("batch.error()");
            writer_.append(";\n        }\n");
        }
        writer_.append("    }\n");
    }

    void emitSnapshotSum(IrBlockId header)
    {
        const auto& program = writer_.program_;
        const auto nextId = program.block(header).firstInstruction;
        if (nextId == kInvalidIrInstructionId || program.instruction(nextId).opcode != IrOpcode::ContainerCursorNext ||
            program.integerOverflowMode() != IntegerOverflowMode::Wrapping)
        {
            return;
        }
        const auto& next = program.instruction(nextId);
        const auto& container = program.containerType(program.registerContainerType(next.first));
        const bool map = container.kind == ContainerKind::FlatMap && container.key.type == ValueType::I32 &&
                         container.key.enumType == kInvalidIrEnumId && container.value.enumType == kInvalidIrEnumId;
        if ((!map && container.kind != ContainerKind::Matrix) || container.value.type != ValueType::I32)
        {
            return;
        }
        const auto* branch = successor(next, IrOpcode::JumpIfFalse);
        const auto* enter = branch ? successor(*branch, IrOpcode::Jump) : nullptr;
        if (!enter || enter->next != kInvalidIrInstructionId || branch->first != next.result ||
            branch->target == enter->target)
        {
            return;
        }
        const auto readId = program.block(enter->target).firstInstruction;
        if (readId == kInvalidIrInstructionId)
        {
            return;
        }
        const auto& read = program.instruction(readId);
        const auto* mapped = map ? successor(read, IrOpcode::ContainerCursorRead) : nullptr;
        const auto* pair = mapped ? successor(*mapped, IrOpcode::AddI32Checked) : nullptr;
        if (map && (!pair || mapped->first != next.first || mapped->immediate != 1 ||
                    pair->first != read.result || pair->second != mapped->result))
        {
            return;
        }
        const auto* add = successor(map ? *pair : read, IrOpcode::AddI32Checked);
        const auto* move = add ? successor(*add, IrOpcode::Move) : nullptr;
        const auto* step = move ? successor(*move, IrOpcode::Jump) : nullptr;
        if (!step || step->next != kInvalidIrInstructionId || read.opcode != IrOpcode::ContainerCursorRead ||
            read.first != next.first || read.immediate != 0 || program.registerType(read.result) != ValueType::I32 ||
            add->second != (map ? pair->result : read.result) || move->result != add->first || move->first != add->result ||
            move->result == read.result)
        {
            return;
        }
        if (map)
        {
            std::array values{read.result, mapped->result, pair->result, add->first, add->result};
            std::ranges::sort(values);
            if (std::ranges::adjacent_find(values) != values.end())
            {
                return;
            }
        }
        const auto& latch = program.block(step->target);
        if (latch.firstInstruction == kInvalidIrInstructionId || latch.firstInstruction != latch.lastInstruction)
        {
            return;
        }
        const auto& back = program.instruction(latch.firstInstruction);
        if (back.opcode == IrOpcode::Jump && back.target == header)
        {
            writer_.append("    if constexpr (!Metered)\n    {\n        if (");
            writer_.reg(next.first);
            writer_.append(".tryCompleteSnapshotSum(");
            writer_.reg(move->result);
            writer_.append(", ");
            writer_.reg(read.result);
            if (map)
            {
                writer_.append(", ");
                writer_.reg(mapped->result);
                writer_.append(", ");
                writer_.reg(pair->result);
            }
            writer_.append(", ");
            writer_.reg(add->result);
            writer_.append("))\n        {\n            ");
            writer_.reg(next.result);
            writer_.append(" = false;\n");
            const auto begin = writer_.output_.size();
            writer_.emitProjectionEntry(branch->target);
            writer_.indentOutput(begin, true, 2);
            writer_.append("            goto ");
            writer_.blockLabel(branch->target);
            writer_.append(";\n        }\n    }\n");
        }
    }

    void emit(const IrInstruction& instruction, IrInstructionId previous = kInvalidIrInstructionId)
    {
        switch (instruction.opcode)
        {
        case IrOpcode::MakeContainer:
            make(instruction);
            break;
        case IrOpcode::ContainerCall:
            call(instruction, previous);
            break;
        case IrOpcode::ReferenceContainerElement:
            reference(instruction);
            break;
        case IrOpcode::ContainerCursorBegin:
            begin(instruction);
            break;
        case IrOpcode::ContainerCursorNext:
            writer_.append("    {\n        auto value = ");
            writer_.reg(instruction.first);
            writer_.append(".next()");
            writer_.finishValue(instruction.result);
            break;
        case IrOpcode::ContainerCursorRead:
            writer_.append("    {\n        auto value = cpp_runtime::readContainerCursor<");
            writer_.append(instruction.immediate == 1 ? "true>(\n            " : "false>(\n            ");
            writer_.reg(instruction.first);
            writer_.append(",\n            ");
            writer_.reg(instruction.result);
            writer_.append(")");
            writer_.finishStatus();
            break;
        case IrOpcode::ContainerCursorReference:
            writer_.append("    {\n        auto value = ");
            writer_.reg(instruction.result);
            writer_.append(".cursorRoot(\n            ");
            writer_.reg(instruction.first);
            writer_.append(")");
            writer_.finishStatus();
            break;
        case IrOpcode::ContainerCursorEnd:
            writer_.append("    ");
            writer_.reg(instruction.first);
            writer_.append(" = {};\n");
            break;
        default:
            writer_.fail(CppEmissionErrorKind::InternalFailure, "unexpected container instruction");
            break;
        }
    }

private:
    Writer& writer_;

    template <std::size_t N>
    [[nodiscard]] std::array<const IrInstruction*, N> matchBlock(IrBlockId block,
                                                                 const std::array<IrOpcode, N>& opcodes) const noexcept
    {
        std::array<const IrInstruction*, N> result{};
        auto id = writer_.program_.block(block).firstInstruction;
        for (std::size_t i = 0; i < N; ++i)
        {
            if (id == kInvalidIrInstructionId || writer_.program_.instruction(id).opcode != opcodes[i])
            {
                return {};
            }
            result[i] = &writer_.program_.instruction(id);
            id = result[i]->next;
        }
        return id == kInvalidIrInstructionId ? result : std::array<const IrInstruction*, N>{};
    }

    [[nodiscard]] const IrInstruction* successor(const IrInstruction& instruction, IrOpcode opcode) const noexcept
    {
        if (instruction.next == kInvalidIrInstructionId)
        {
            return nullptr;
        }
        const auto& value = writer_.program_.instruction(instruction.next);
        return value.opcode == opcode ? &value : nullptr;
    }

    void make(const IrInstruction& instruction)
    {
        if (writer_.localScalarMaps_.temporary(instruction.result))
        {
            return;
        }
        const auto kind = writer_.program_.containerType(instruction.containerType).kind;
        writer_.append("    {\n        ");
        writer_.registerType(instruction.result);
        writer_.append(" initialized;\n");
        for (std::uint32_t index = 0; index < instruction.argumentCount; index += 2)
        {
            writer_.append(isMultiContainerKind(kind)
                               ? "        {\n            const auto entryStatus = initialized.add("
                               : "        {\n            const auto entryStatus = initialized.set(");
            writer_.append("\n                state.memory,\n                ");
            writer_.reg(writer_.program_.callArgument(instruction.argumentOffset + index));
            writer_.append(",\n                ");
            writer_.reg(writer_.program_.callArgument(instruction.argumentOffset + index + 1));
            writer_.append(");\n            if (!entryStatus)\n            {\n                return ");
            writer_.failure("entryStatus.error()", "                    ");
            writer_.append(";\n            }\n        }\n");
        }
        writer_.append("        ");
        writer_.reg(instruction.result);
        writer_.append(" = std::move(initialized);\n    }\n");
    }

    [[nodiscard]] static bool mutates(ContainerOperation operation) noexcept
    {
        switch (operation)
        {
        case ContainerOperation::Write:
        case ContainerOperation::Clear:
        case ContainerOperation::PushFront:
        case ContainerOperation::PushBack:
        case ContainerOperation::PopFront:
        case ContainerOperation::PopBack:
        case ContainerOperation::TryPopFront:
        case ContainerOperation::TryPopBack:
        case ContainerOperation::TryAdd:
        case ContainerOperation::Add:
        case ContainerOperation::Remove:
        case ContainerOperation::TryRemove:
        case ContainerOperation::RemoveFirst:
        case ContainerOperation::TryRemoveFirst:
        case ContainerOperation::RemoveAll:
        case ContainerOperation::Resize:
            return true;
        default:
            return false;
        }
    }

    void operationName(ContainerOperation operation)
    {
        constexpr std::array names{"Invalid",
                                   "Length",
                                   "Rows",
                                   "Columns",
                                   "Read",
                                   "Write",
                                   "Clear",
                                   "PushFront",
                                   "PushBack",
                                   "PopFront",
                                   "PopBack",
                                   "TryFront",
                                   "TryBack",
                                   "TryPopFront",
                                   "TryPopBack",
                                   "Peek",
                                   "TryPeek",
                                   "Contains",
                                   "TryGet",
                                   "TryAdd",
                                   "Add",
                                   "Remove",
                                   "TryRemove",
                                   "Count",
                                   "GetFirst",
                                   "TryGetFirst",
                                   "GetAll",
                                   "RemoveFirst",
                                   "TryRemoveFirst",
                                   "RemoveAll",
                                   "Resize"};
        writer_.append("litrity::ContainerOperation::");
        writer_.append(names[static_cast<std::size_t>(operation)]);
    }

    void receiverStart(IrRegister receiver, bool writable)
    {
        if (writer_.pathReference(receiver))
        {
            writer_.append(writable
                               ? "cpp_runtime::withReferenceWrite(\n                state.memory,\n                "
                               : "cpp_runtime::withReferenceRead(\n                ");
            writer_.reg(receiver);
            writer_.append(writable ? ",\n                [&](auto& container) noexcept\n"
                                      "                {\n                    return\n                        "
                                    : ",\n                [&](const auto& container) noexcept\n"
                                      "                {\n                    return\n                        ");
        }
    }

    void argumentLine(IrRegister receiver)
    {
        writer_.append(writer_.pathReference(receiver) ? "\n                            " : "\n                ");
    }

    void receiverValue(IrRegister receiver)
    {
        if (writer_.pathReference(receiver))
        {
            writer_.append("container");
        }
        else
        {
            if (writer_.program_.registerType(receiver) == ValueType::Reference)
            {
                writer_.append("*");
            }
            writer_.reg(receiver);
        }
    }

    void receiverEnd(IrRegister receiver)
    {
        if (writer_.pathReference(receiver))
        {
            writer_.append(";\n                })");
        }
    }

    void call(const IrInstruction& instruction, IrInstructionId previous)
    {
        const auto operation = static_cast<ContainerOperation>(instruction.unsignedImmediate);
        if (const auto owner = writer_.localScalarMaps_.writeOwner(instruction.first); owner != kInvalidIrRegister)
        {
            writer_.append("    {\n        auto value = ");
            writer_.reg(owner);
            writer_.append(writer_.scalarAppendLoops_.batchesMapWrite(writer_.instruction_)
                               ? ".template setAfterDeclinedBuild<Metered>(\n            "
                               : ".set(\n            ");
            writer_.reg(writer_.program_.callArgument(instruction.argumentOffset));
            writer_.append(",\n            ");
            writer_.reg(writer_.program_.callArgument(instruction.argumentOffset + 1));
            writer_.append(")");
            writer_.finishStatus();
            return;
        }
        const auto kind = writer_.program_.containerType(instruction.containerType).kind;
        const bool readsValue = operation == ContainerOperation::Read || operation == ContainerOperation::GetFirst ||
                                operation == ContainerOperation::Peek || operation == ContainerOperation::PopFront ||
                                operation == ContainerOperation::PopBack ||
                                (operation == ContainerOperation::RemoveFirst && isMapContainerKind(kind));
        const bool output = instruction.argumentCount != 0 &&
                            writer_.program_.registerType(writer_.program_.callArgument(
                                instruction.argumentOffset + instruction.argumentCount - 1)) == ValueType::Reference;
        auto receiver = instruction.first;
        if (previous != kInvalidIrInstructionId)
        {
            const auto& root = writer_.program_.instruction(previous);
            if (root.next == writer_.instruction_ && root.opcode == IrOpcode::MakeReference &&
                root.result == receiver && root.global == kInvalidIrGlobalId && root.first != kInvalidIrRegister &&
                writer_.program_.registerType(root.first) == ValueType::Container)
            {
                // No intervening instruction can redirect this local root.
                // The operation still performs its normal COW and borrow checks.
                receiver = root.first;
            }
        }
        writer_.append("    {\n        auto value =\n            ");
        receiverStart(receiver, mutates(operation));
        writer_.append(readsValue ? "cpp_runtime::readContainer<"
                       : output   ? "cpp_runtime::tryContainer<"
                                  : "cpp_runtime::callContainer<");
        operationName(operation);
        writer_.append(">(");
        argumentLine(receiver);
        writer_.append("state.memory,");
        argumentLine(receiver);
        receiverValue(receiver);
        if (writer_.frameBody_ && writer_.localMatrixFrame(writer_.function_) && kind == ContainerKind::Matrix &&
            operation == ContainerOperation::Resize &&
            writer_.program_.containerType(instruction.containerType).value.type == ValueType::I32 &&
            writer_.program_.containerType(instruction.containerType).value.enumType == kInvalidIrEnumId)
        {
            writer_.append(", localMatrix");
        }
        if (readsValue || output)
        {
            writer_.append(",");
            argumentLine(receiver);
            writer_.reg(
                readsValue ? instruction.result
                           : writer_.program_.callArgument(instruction.argumentOffset + instruction.argumentCount - 1));
        }
        const std::uint32_t count = instruction.argumentCount - (output ? 1U : 0U);
        for (std::uint32_t index = 0; index < count; ++index)
        {
            writer_.append(",");
            argumentLine(receiver);
            writer_.reg(writer_.program_.callArgument(instruction.argumentOffset + index));
        }
        writer_.append(")");
        receiverEnd(receiver);
        if (readsValue || instruction.result == kInvalidIrRegister)
        {
            writer_.finishStatus();
        }
        else
        {
            writer_.finishValue(instruction.result);
        }
    }

    void begin(const IrInstruction& instruction)
    {
        const auto mode = static_cast<ContainerIterationMode>(instruction.immediate);
        writer_.append("    {\n        auto value =\n            ");
        receiverStart(instruction.first, mode == ContainerIterationMode::MutableBorrow);
        writer_.append("cpp_runtime::beginContainerCursor<litrity::ContainerIterationMode::");
        writer_.append(mode == ContainerIterationMode::Snapshot      ? "Snapshot"
                       : mode == ContainerIterationMode::ConstBorrow ? "ConstBorrow"
                                                                     : "MutableBorrow");
        writer_.append(">(");
        argumentLine(instruction.first);
        writer_.append("state.memory,");
        argumentLine(instruction.first);
        receiverValue(instruction.first);
        writer_.append(")");
        receiverEnd(instruction.first);
        writer_.finishValue(instruction.result);
    }

    void reference(const IrInstruction& instruction)
    {
        const auto projection = static_cast<ContainerProjection>(instruction.immediate);
        if (projection == ContainerProjection::MappedOwner)
        {
            writer_.append("    {\n        const auto value = ");
            writer_.reg(instruction.result);
            writer_.append(".mapped(\n            state.memory,\n            ");
            writer_.reg(instruction.first);
            writer_.append(",\n            ");
            writer_.reg(instruction.second);
            writer_.append(")");
            writer_.finishStatus();
            return;
        }
        writer_.append("    {\n");
        if (projection == ContainerProjection::Front || projection == ContainerProjection::Back)
        {
            writer_.append("        const auto owner = ");
            writer_.reg(instruction.first);
            writer_.append(
                ".readPointer();\n        if (!owner || (*owner)->size() == 0)\n        {\n            return ");
            writer_.failure("owner ? DiagnosticCode::BoundsViolation : owner.error()");
            writer_.append(";\n        }\n");
        }
        writer_.append("        const auto value = ");
        writer_.reg(instruction.result);
        writer_.append(projection == ContainerProjection::Matrix ? ".matrix(\n            "
                                                                 : ".element(\n            ");
        writer_.reg(instruction.first);
        writer_.append(",\n            ");
        if (projection == ContainerProjection::Front || projection == ContainerProjection::Back)
        {
            writer_.append(projection == ContainerProjection::Front ? "0U" : "(*owner)->size() - 1U");
        }
        else
        {
            writer_.reg(instruction.second);
            if (projection == ContainerProjection::Matrix)
            {
                writer_.append(",\n            ");
                writer_.reg(instruction.third);
            }
        }
        writer_.append(")");
        writer_.finishStatus();
    }
};

} // namespace litrity::cpp_detail
