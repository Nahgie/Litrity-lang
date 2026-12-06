#pragma once

#include "Cpp/ScalarAppendPlan.h"
#include "Cpp/ScalarReferenceRegionPlan.h"

#include <cstdint>
#include <bitset>
#include <optional>

namespace litrity::cpp_detail
{

// One bounded scalar-struct array is built to its fixed capacity exactly once.
// All subsequent references follow its unchanged local root; snapshots cannot
// reach a later write. Generated sizeof gates separately bound physical storage.
class LocalInlineArrayPlan
{
public:
    static constexpr std::size_t kMaximumBlocks = 128;
    static constexpr std::size_t kMaximumInstructions = 1024;
    static constexpr std::size_t kMaximumRegisters = 64;
    static constexpr std::size_t kMaximumLocalBytes = 256;

    [[nodiscard]] bool prepare(const TypedProgram& program,
                               IrFunctionId id,
                               const ScalarAppendPlan& appends,
                               const StaticReferencePlan& paths,
                               const ScalarReferenceRegionPlan& regions,
                               const std::stop_token& stop,
                               bool enabled) noexcept
    {
        capacity_ = 0;
        array_ = kInvalidIrArrayId;
        count_ = 0;
        const auto& function = program.function(id);
        if (!enabled || program.integerOverflowMode() != IntegerOverflowMode::Wrapping ||
            function.kind != FunctionKind::Ordinary || function.blockCount == 0 ||
            function.blockCount > kMaximumBlocks || function.registerCount > kMaximumRegisters ||
            (function.returnType != ValueType::Void && !scalar(function.returnType)))
        {
            return !stop.stop_requested();
        }
        first_ = function.firstRegister;
        registers_ = function.registerCount;
        for (std::uint32_t index = 0; index < function.registerCount; ++index)
        {
            const std::uint32_t value = function.firstRegister + index;
            if (owner(program, value))
            {
                const auto type = program.registerArrayType(value);
                const auto& element = program.arrayType(type).element;
                if (element.type != ValueType::Struct || !plainStructure(program, element.structType) ||
                    (array_ != kInvalidIrArrayId && array_ != type))
                {
                    return reject(stop);
                }
                array_ = type;
            }
            else if (program.registerType(value) == ValueType::Struct)
            {
                if (!plainStructure(program, program.registerStructType(value)))
                {
                    return reject(stop);
                }
            }
            else if (!scalar(program.registerType(value)) && program.registerType(value) != ValueType::Reference)
            {
                return reject(stop);
            }
        }
        if (array_ == kInvalidIrArrayId)
        {
            return !stop.stop_requested();
        }
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            if (!scalar(program.registerType(program.parameterRegister(function.parameterOffset + index))))
            {
                return reject(stop);
            }
        }
        const Node* origin = nullptr;
        const Node* reserve = nullptr;
        const Node* push = nullptr;
        const ScalarAppendPlan::Region* construction = nullptr;
        std::array<std::bitset<kMaximumBlocks>, kMaximumBlocks> edges{};
        std::array<const Node*, kMaximumRegisters> definitions{};
        for (std::uint32_t block = 0; block < function.blockCount; ++block)
        {
            if (!program.block(function.firstBlock + block).reachable)
            {
                return reject(stop);
            }
            std::uint32_t position = 0;
            for (auto instruction = program.block(function.firstBlock + block).firstInstruction;
                 instruction != kInvalidIrInstructionId;
                 instruction = program.instruction(instruction).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& value = program.instruction(instruction);
                if (count_ == nodes_.size() || !admitted(program, value))
                {
                    return reject(stop);
                }
                const auto* node = &nodes_[count_];
                nodes_[count_++] = {instruction, block, position++};
                if (owner(program, value.result))
                {
                    auto& definition = definitions[value.result - first_];
                    if (definition != nullptr)
                    {
                        return reject(stop);
                    }
                    definition = node;
                }
                switch (value.opcode)
                {
                case IrOpcode::MakeArray:
                    if (origin != nullptr)
                    {
                        return reject(stop);
                    }
                    origin = node;
                    break;
                case IrOpcode::ArrayReserve:
                    if (reserve != nullptr)
                    {
                        return reject(stop);
                    }
                    reserve = node;
                    break;
                case IrOpcode::ArrayPush:
                    if (push != nullptr)
                    {
                        return reject(stop);
                    }
                    push = node;
                    break;
                case IrOpcode::MakeStruct:
                    if (construction != nullptr || (construction = appends.region(instruction)) == nullptr)
                    {
                        return reject(stop);
                    }
                    break;
                case IrOpcode::Jump:
                case IrOpcode::JumpIfFalse:
                    if (value.target < function.firstBlock || value.target - function.firstBlock >= function.blockCount)
                    {
                        return reject(stop);
                    }
                    edges[block].set(value.target - function.firstBlock);
                    break;
                default:
                    break;
                }
            }
        }
        if (origin == nullptr || reserve == nullptr || push == nullptr || construction == nullptr ||
            construction->instructions[3] != push->instruction)
        {
            return reject(stop);
        }
        const auto root = program.instruction(reserve->instruction).first;
        const auto extent = constant(program, function, program.instruction(reserve->instruction).second);
        if (root != construction->array || !extent || *extent == 0 || *extent > 32)
        {
            return reject(stop);
        }
        auto reach = edges;
        for (std::uint32_t via = 0; via < function.blockCount; ++via)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            for (std::uint32_t from = 0; from < function.blockCount; ++from)
            {
                if (reach[from].test(via))
                {
                    reach[from] |= reach[via];
                }
            }
        }
        std::array<std::bitset<kMaximumBlocks>, kMaximumBlocks> dominators{};
        const std::uint32_t entry = function.entryBlock - function.firstBlock;
        if (entry >= function.blockCount)
        {
            return reject(stop);
        }
        for (std::uint32_t block = 0; block < function.blockCount; ++block)
        {
            dominators[block].set();
        }
        dominators[entry].reset();
        dominators[entry].set(entry);
        for (std::uint32_t pass = 0; pass < function.blockCount; ++pass)
        {
            bool changed = false;
            for (std::uint32_t block = 0; block < function.blockCount; ++block)
            {
                if (block == entry)
                {
                    continue;
                }
                std::bitset<kMaximumBlocks> result;
                result.set();
                bool incoming = false;
                for (std::uint32_t from = 0; from < function.blockCount; ++from)
                {
                    if (edges[from].test(block))
                    {
                        incoming = true;
                        result &= dominators[from];
                    }
                }
                if (!incoming)
                {
                    return reject(stop);
                }
                result.set(block);
                changed |= result != dominators[block];
                dominators[block] = result;
            }
            if (!changed)
            {
                break;
            }
        }
        const auto dominates = [&](const Node& first, const Node& second)
        {
            return first.block == second.block ? first.position <= second.position
                                               : dominators[second.block].test(first.block);
        };
        const auto follows = [&](const Node& first, const Node& second)
        {
            return (first.block == second.block && first.position < second.position) ||
                   reach[first.block].test(second.block);
        };
        const auto loop = buildLoop(program, function, *push, *construction, *extent);
        if (loop.header == kInvalidIrBlockId)
        {
            return reject(stop);
        }
        const Node header{kInvalidIrInstructionId, loop.header - function.firstBlock, 0};
        const std::uint32_t exit = loop.exit - function.firstBlock;
        if (!dominates(*origin, *reserve) || !dominates(*reserve, header) || reach[origin->block].test(origin->block) ||
            reach[reserve->block].test(reserve->block) || reach[exit].test(header.block))
        {
            return reject(stop);
        }
        const Node* initial = nullptr;
        for (std::size_t index = 0; index < count_; ++index)
        {
            const auto& node = nodes_[index];
            const auto& value = program.instruction(node.instruction);
            if (value.result == loop.counter && node.instruction != loop.increment)
            {
                if (initial != nullptr || !zero(program, function, value))
                {
                    return reject(stop);
                }
                initial = &node;
            }
        }
        if (initial == nullptr || !dominates(*initial, header) || reach[initial->block].test(initial->block))
        {
            return reject(stop);
        }
        for (std::uint32_t offset = 0; offset < function.registerCount; ++offset)
        {
            const std::uint32_t value = first_ + offset;
            if (owner(program, value))
            {
                auto current = value;
                bool connected = false;
                for (std::uint32_t depth = 0; depth < function.registerCount; ++depth)
                {
                    const auto* definition = definitions[current - first_];
                    if (definition == nullptr || reach[definition->block].test(definition->block))
                    {
                        return reject(stop);
                    }
                    if (definition == origin)
                    {
                        connected = true;
                        break;
                    }
                    const auto& move = program.instruction(definition->instruction);
                    if (move.opcode != IrOpcode::Move || !owner(program, move.first))
                    {
                        return reject(stop);
                    }
                    current = move.first;
                }
                if (!connected)
                {
                    return reject(stop);
                }
            }
            if (program.registerType(value) == ValueType::Reference)
            {
                const auto path = paths.path(program, value);
                if (path.root != root || (path.size != 0 && !regions.omitted(value)))
                {
                    return reject(stop);
                }
            }
        }
        for (std::size_t index = 0; index < count_; ++index)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            const auto& node = nodes_[index];
            const auto& value = program.instruction(node.instruction);
            const auto ownerMove = value.opcode == IrOpcode::Move && owner(program, value.first);
            const auto ownerEnd = value.opcode == IrOpcode::EndValueLifetime && owner(program, value.first);
            if ((ownerMove || ownerEnd) && !dominates(node, *reserve))
            {
                if (!dominators[node.block].test(exit) || (ownerMove && value.result == root))
                {
                    return reject(stop);
                }
                for (std::size_t later = 0; later < count_; ++later)
                {
                    const auto& target = nodes_[later];
                    const auto& operation = program.instruction(target.instruction);
                    if ((operation.opcode == IrOpcode::ArrayPush || operation.opcode == IrOpcode::StoreReference) &&
                        follows(node, target))
                    {
                        // A snapshot or retired owner must never precede a write.
                        return reject(stop);
                    }
                    if (ownerEnd && value.first == root && usesReference(program, operation) && follows(node, target))
                    {
                        return reject(stop);
                    }
                }
            }
            if (value.opcode == IrOpcode::MakeReference || value.opcode == IrOpcode::ReferenceArrayElement ||
                value.opcode == IrOpcode::ReferenceStructField || value.opcode == IrOpcode::LoadArrayElement ||
                value.opcode == IrOpcode::ArrayLength || value.opcode == IrOpcode::ArrayCapacity ||
                value.opcode == IrOpcode::StoreReference || value.opcode == IrOpcode::LoadReference ||
                value.opcode == IrOpcode::LoadReferenceFieldPath)
            {
                if (!dominators[node.block].test(exit))
                {
                    return reject(stop);
                }
            }
            if (value.opcode == IrOpcode::MakeReference && (value.first != root || value.global != kInvalidIrGlobalId))
            {
                return reject(stop);
            }
            if ((value.opcode == IrOpcode::LoadReference || value.opcode == IrOpcode::StoreReference ||
                 value.opcode == IrOpcode::LoadReferenceFieldPath) &&
                !regions.omitted(value.first))
            {
                return reject(stop);
            }
        }
        capacity_ = *extent;
        return !stop.stop_requested();
    }

    [[nodiscard]] std::uint64_t capacity(const TypedProgram& program, IrRegister value) const noexcept
    {
        return capacity_ != 0 && value >= first_ && value - first_ < registers_ && owner(program, value) ? capacity_
                                                                                                         : 0;
    }

    [[nodiscard]] std::uint64_t capacity() const noexcept
    {
        return capacity_;
    }

    [[nodiscard]] IrArrayId arrayType() const noexcept
    {
        return array_;
    }

private:
    struct Node
    {
        IrInstructionId instruction;
        std::uint32_t block;
        std::uint32_t position;
    };

    struct Loop
    {
        IrBlockId header = kInvalidIrBlockId;
        IrBlockId exit = kInvalidIrBlockId;
        IrRegister counter = kInvalidIrRegister;
        IrInstructionId increment = kInvalidIrInstructionId;
    };

    std::array<Node, kMaximumInstructions> nodes_;
    std::size_t count_ = 0;
    std::uint64_t capacity_ = 0;
    IrArrayId array_ = kInvalidIrArrayId;
    IrRegister first_ = 0;
    std::uint32_t registers_ = 0;

    [[nodiscard]] bool reject(const std::stop_token& stop) noexcept
    {
        capacity_ = 0;
        return !stop.stop_requested();
    }

    [[nodiscard]] static bool scalar(ValueType type) noexcept
    {
        return isIntegerType(type) || type == ValueType::Bool || type == ValueType::Char;
    }

    [[nodiscard]] static bool integer(const TypedProgram& program, IrRegister value) noexcept
    {
        return value != kInvalidIrRegister && isIntegerType(program.registerType(value)) &&
               program.registerEnumType(value) == kInvalidIrEnumId;
    }

    [[nodiscard]] static bool owner(const TypedProgram& program, IrRegister value) noexcept
    {
        return value != kInvalidIrRegister && program.registerType(value) == ValueType::DynamicArray;
    }

    [[nodiscard]] static bool reference(const TypedProgram& program, IrRegister value) noexcept
    {
        return value != kInvalidIrRegister && program.registerType(value) == ValueType::Reference;
    }

    [[nodiscard]] static bool usesReference(const TypedProgram& program, const IrInstruction& value) noexcept
    {
        return reference(program, value.first) || reference(program, value.second) || reference(program, value.third) ||
               reference(program, value.result);
    }

    [[nodiscard]] static bool plainStructure(const TypedProgram& program, IrStructId id) noexcept
    {
        const auto& structure = program.structType(id);
        if (structure.hostObject.kind != interop::HostObjectKind::None || structure.fieldCount == 0 ||
            structure.fieldCount > 32)
        {
            return false;
        }
        for (std::uint32_t index = 0; index < structure.fieldCount; ++index)
        {
            const auto& field = program.structFieldType(structure.fieldOffset + index);
            if (!isIntegerType(field.type) || field.enumType != kInvalidIrEnumId)
            {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] std::optional<std::uint64_t> constant(const TypedProgram& program,
                                                        const IrFunction& function,
                                                        IrRegister value,
                                                        std::uint32_t depth = 0) const noexcept
    {
        if (depth == 8 || !integer(program, value))
        {
            return {};
        }
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            if (program.parameterRegister(function.parameterOffset + index) == value)
            {
                return {};
            }
        }
        const IrInstruction* definition = nullptr;
        for (std::size_t index = 0; index < count_; ++index)
        {
            const auto& current = program.instruction(nodes_[index].instruction);
            if (current.result == value)
            {
                if (definition != nullptr)
                {
                    return {};
                }
                definition = &current;
            }
        }
        if (definition == nullptr)
        {
            return {};
        }
        if (definition->opcode == IrOpcode::Move)
        {
            return constant(program, function, definition->first, depth + 1);
        }
        if (definition->opcode != IrOpcode::LoadI32 ||
            (isSignedIntegerType(program.registerType(value)) && definition->immediate < 0))
        {
            return {};
        }
        return isSignedIntegerType(program.registerType(value)) ? static_cast<std::uint64_t>(definition->immediate)
                                                                : definition->unsignedImmediate;
    }

    [[nodiscard]] bool
    zero(const TypedProgram& program, const IrFunction& function, const IrInstruction& value) const noexcept
    {
        if (value.opcode == IrOpcode::Move)
        {
            return constant(program, function, value.first) == std::optional<std::uint64_t>{0};
        }
        return value.opcode == IrOpcode::LoadI32 &&
               (isSignedIntegerType(program.registerType(value.result)) ? value.immediate == 0
                                                                        : value.unsignedImmediate == 0);
    }

    template <std::size_t Size>
    [[nodiscard]] static std::size_t
    instructions(const TypedProgram& program, IrBlockId block, std::array<IrInstructionId, Size>& output) noexcept
    {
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

    [[nodiscard]] Loop buildLoop(const TypedProgram& program,
                                 const IrFunction& function,
                                 const Node& push,
                                 const ScalarAppendPlan::Region& construction,
                                 std::uint64_t extent) const noexcept
    {
        const auto contains = [&](IrBlockId block)
        {
            return block >= function.firstBlock && block - function.firstBlock < function.blockCount;
        };
        const std::uint32_t body = function.firstBlock + push.block;
        std::array<IrInstructionId, 64> bodyIds{};
        const auto bodyCount = instructions(program, body, bodyIds);
        if (bodyCount < 6 || program.instruction(bodyIds[bodyCount - 1]).opcode != IrOpcode::Jump)
        {
            return {};
        }
        const auto latch = program.instruction(bodyIds[bodyCount - 1]).target;
        if (!contains(latch) || latch == body)
        {
            return {};
        }
        std::array<IrInstructionId, 5> latchIds{};
        const auto latchCount = instructions(program, latch, latchIds);
        if (latchCount != 4 && latchCount != 5)
        {
            return {};
        }
        const auto& step = program.instruction(latchIds[latchCount - 4]);
        const auto& add = program.instruction(latchIds[latchCount - 3]);
        const auto& move = program.instruction(latchIds[latchCount - 2]);
        const auto& back = program.instruction(latchIds[latchCount - 1]);
        if (back.opcode != IrOpcode::Jump || !contains(back.target) || back.target == body || back.target == latch)
        {
            return {};
        }
        const auto header = back.target;
        std::array<IrInstructionId, 4> headIds{};
        const auto headCount = instructions(program, header, headIds);
        if (headCount != 3 && headCount != 4)
        {
            return {};
        }
        const auto& compare = program.instruction(headIds[headCount - 3]);
        const auto& branch = program.instruction(headIds[headCount - 2]);
        const auto& enter = program.instruction(headIds[headCount - 1]);
        if (compare.opcode != IrOpcode::LessI32 || !integer(program, compare.first) ||
            !integer(program, compare.second) ||
            program.registerType(compare.first) != program.registerType(compare.second) ||
            branch.opcode != IrOpcode::JumpIfFalse || branch.first != compare.result ||
            enter.opcode != IrOpcode::Jump || enter.target != body || !contains(branch.target) ||
            branch.target == header || branch.target == body || branch.target == latch ||
            constant(program, function, compare.second) != std::optional<std::uint64_t>{extent})
        {
            return {};
        }
        if (headCount == 4 && (program.instruction(headIds[0]).opcode != IrOpcode::LoadI32 ||
                               program.instruction(headIds[0]).result != compare.second))
        {
            return {};
        }
        const auto type = program.registerType(compare.first);
        if (step.opcode != IrOpcode::LoadI32 || !integer(program, step.result) ||
            program.registerType(step.result) != type ||
            !(isSignedIntegerType(type) ? step.immediate == 1 : step.unsignedImmediate == 1) ||
            add.opcode != IrOpcode::AddI32Checked || add.first != compare.first || add.second != step.result ||
            !integer(program, add.result) || program.registerType(add.result) != type ||
            move.opcode != IrOpcode::Move || move.first != add.result || move.result != compare.first)
        {
            return {};
        }
        const std::array controls{compare.first, compare.second, compare.result, step.result, add.result};
        for (std::size_t left = 0; left < controls.size(); ++left)
        {
            for (std::size_t right = left + 1; right < controls.size(); ++right)
            {
                if (controls[left] == controls[right])
                {
                    return {};
                }
            }
        }
        if (latchCount == 5)
        {
            const auto& old = program.instruction(latchIds[0]);
            if (old.opcode != IrOpcode::Move || old.first != compare.first || !integer(program, old.result))
            {
                return {};
            }
            for (const auto control : controls)
            {
                if (old.result == control)
                {
                    return {};
                }
            }
        }
        bool sawConstruction = false;
        for (std::size_t index = 0; index + 1 < bodyCount; ++index)
        {
            if (bodyIds[index] == construction.instructions[0])
            {
                if (index + construction.instructions.size() >= bodyCount)
                {
                    return {};
                }
                for (std::size_t part = 0; part < construction.instructions.size(); ++part)
                {
                    if (bodyIds[index + part] != construction.instructions[part])
                    {
                        return {};
                    }
                }
                sawConstruction = true;
                index += construction.instructions.size() - 1;
                continue;
            }
            const auto& value = program.instruction(bodyIds[index]);
            if (!scalarOperation(value.opcode) || !scalar(program.registerType(value.result)))
            {
                return {};
            }
            for (const auto control : controls)
            {
                if (value.result == control)
                {
                    return {};
                }
            }
        }
        if (!sawConstruction || function.entryBlock == body || function.entryBlock == latch)
        {
            return {};
        }
        for (std::size_t index = 0; index < count_; ++index)
        {
            const auto& node = nodes_[index];
            const auto& value = program.instruction(node.instruction);
            if ((value.opcode == IrOpcode::Jump || value.opcode == IrOpcode::JumpIfFalse) &&
                ((value.target == body && node.block + function.firstBlock != header) ||
                 (value.target == latch && node.block + function.firstBlock != body)))
            {
                return {};
            }
        }
        return {header, branch.target, compare.first, latchIds[latchCount - 2]};
    }

    [[nodiscard]] static bool scalarOperation(IrOpcode opcode) noexcept
    {
        switch (opcode)
        {
        case IrOpcode::LoadI32:
        case IrOpcode::LoadBool:
        case IrOpcode::LoadChar:
        case IrOpcode::Move:
        case IrOpcode::AddI32Checked:
        case IrOpcode::SubtractI32Checked:
        case IrOpcode::MultiplyI32Checked:
        case IrOpcode::DivideI32Checked:
        case IrOpcode::RemainderI32Checked:
        case IrOpcode::NegateI32Checked:
        case IrOpcode::BitwiseAndI32:
        case IrOpcode::BitwiseOrI32:
        case IrOpcode::BitwiseXorI32:
        case IrOpcode::BitwiseNotI32:
        case IrOpcode::ShiftLeftChecked:
        case IrOpcode::ShiftRightChecked:
        case IrOpcode::ConvertIntegerChecked:
        case IrOpcode::ConvertCharChecked:
        case IrOpcode::ValidateEnum:
        case IrOpcode::EqualI32:
        case IrOpcode::NotEqualI32:
        case IrOpcode::LessI32:
        case IrOpcode::LessEqualI32:
        case IrOpcode::GreaterI32:
        case IrOpcode::GreaterEqualI32:
        case IrOpcode::EqualChar:
        case IrOpcode::NotEqualChar:
        case IrOpcode::LessChar:
        case IrOpcode::LessEqualChar:
        case IrOpcode::GreaterChar:
        case IrOpcode::GreaterEqualChar:
        case IrOpcode::EqualBool:
        case IrOpcode::NotEqualBool:
        case IrOpcode::NotBool:
            return true;
        default:
            return false;
        }
    }

    [[nodiscard]] static bool admitted(const TypedProgram& program, const IrInstruction& value) noexcept
    {
        const auto scalarValue = [&](IrRegister reg)
        {
            return reg == kInvalidIrRegister || scalar(program.registerType(reg));
        };
        if (value.global != kInvalidIrGlobalId || (value.argumentCount != 0 && value.opcode != IrOpcode::MakeStruct &&
                                                   value.opcode != IrOpcode::LoadReferenceFieldPath))
        {
            return false;
        }
        switch (value.opcode)
        {
        case IrOpcode::MakeArray:
            return owner(program, value.result) && value.argumentCount == 0;
        case IrOpcode::MakeStruct:
            return program.registerType(value.result) == ValueType::Struct && value.argumentCount <= 32;
        case IrOpcode::Move:
            return program.registerType(value.first) == program.registerType(value.result) &&
                   !reference(program, value.first);
        case IrOpcode::EndValueLifetime:
            return value.result == kInvalidIrRegister;
        case IrOpcode::ArrayReserve:
            return owner(program, value.first) && integer(program, value.second);
        case IrOpcode::ArrayPush:
            return owner(program, value.first) && program.registerType(value.second) == ValueType::Struct;
        case IrOpcode::LoadArrayElement:
            return owner(program, value.first) && program.registerType(value.result) == ValueType::Struct;
        case IrOpcode::ArrayLength:
        case IrOpcode::ArrayCapacity:
            return (owner(program, value.first) || reference(program, value.first)) && scalarValue(value.result);
        case IrOpcode::LoadStructField:
            return program.registerType(value.first) == ValueType::Struct && scalarValue(value.result);
        case IrOpcode::MakeReference:
            return owner(program, value.first) && reference(program, value.result);
        case IrOpcode::ReferenceArrayElement:
            return (owner(program, value.first) || reference(program, value.first)) && integer(program, value.second) &&
                   reference(program, value.result);
        case IrOpcode::ReferenceStructField:
            return reference(program, value.first) && reference(program, value.result);
        case IrOpcode::LoadReference:
        case IrOpcode::LoadReferenceFieldPath:
            return reference(program, value.first) && scalarValue(value.result);
        case IrOpcode::StoreReference:
            return reference(program, value.first) && scalarValue(value.second);
        case IrOpcode::Jump:
        case IrOpcode::JumpIfFalse:
        case IrOpcode::Assert:
        case IrOpcode::Return:
            return scalarValue(value.result) && scalarValue(value.first) && scalarValue(value.second) &&
                   scalarValue(value.third);
        default:
            return scalarOperation(value.opcode) && scalarValue(value.result) && scalarValue(value.first) &&
                   scalarValue(value.second) && scalarValue(value.third);
        }
    }
};

}
