#pragma once

#include "Cpp/ScalarAggregatePlan.h"
#include "Cpp/StaticReferencePlan.h"

#include <array>
#include <memory_resource>
#include <stop_token>
#include <vector>

namespace litrity::cpp_detail
{

// A bounded, single-block scalar region owns all uses of its projected
// references. It may retain an element pointer only until that region ends.
// The first store still performs the original COW operation at its own range.
class ScalarReferenceRegionPlan
{
public:
    static constexpr std::size_t kMaximumInstructions = 128;
    static constexpr std::size_t kMaximumReferences = 32;
    static constexpr std::size_t kMaximumEpochs = 8;

    explicit ScalarReferenceRegionPlan(std::pmr::memory_resource* resource)
        : entries_(std::size_t{0}, resource)
        , visited_(std::size_t{0}, resource)
        , pending_(std::size_t{0}, resource)
    {
    }

    [[nodiscard]] bool prepare(const TypedProgram& program,
                               IrFunctionId functionId,
                               const StaticReferencePlan& paths,
                               const std::stop_token& stop,
                               bool enabled)
    {
        entries_.clear();
        epochCount_ = 0;
        const auto& function = program.function(functionId);
        first_ = function.firstRegister;
        if (stop.stop_requested())
        {
            return false;
        }
        if (!enabled)
        {
            return true;
        }
        bool found = false;
        for (std::uint32_t offset = 0; offset < function.blockCount && !found; ++offset)
        {
            for (auto id = program.block(function.firstBlock + offset).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                if (eligible(program, paths, program.instruction(id)))
                {
                    found = true;
                    break;
                }
            }
        }
        if (!found)
        {
            return true;
        }
        entries_.resize(function.registerCount);
        for (std::uint32_t offset = 0; offset < function.parameterCount; ++offset)
        {
            define(program.parameterRegister(function.parameterOffset + offset));
        }
        // Count all blocks, operands, terminators and argument-table uses.
        // Ignored operand metadata may conservatively exclude a candidate; it
        // can never hide an actual escape. No reference definition is assumed SSA.
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            for (auto id = program.block(function.firstBlock + offset).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& value = program.instruction(id);
                define(value.result);
                if (value.opcode == IrOpcode::GeneratorNext)
                {
                    define(value.first);
                }
                use(value.first);
                use(value.second);
                use(value.third);
                switch (value.opcode)
                {
                case IrOpcode::Call:
                case IrOpcode::NativeCall:
                case IrOpcode::HostCall:
                case IrOpcode::CreateOperation:
                case IrOpcode::SpawnOperation:
                case IrOpcode::GeneratorCreate:
                case IrOpcode::ContainerCall:
                case IrOpcode::MakeStruct:
                case IrOpcode::MakeArray:
                case IrOpcode::MakeMap:
                case IrOpcode::MakeContainer:
                case IrOpcode::ConcatStrings:
                case IrOpcode::LibraryCall:
                case IrOpcode::FloatApproxEqual:
                    for (std::uint32_t argument = 0; argument < value.argumentCount; ++argument)
                    {
                        use(program.callArgument(value.argumentOffset + argument));
                    }
                    break;
                default:
                    break;
                }
            }
        }
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            const auto& block = program.block(function.firstBlock + offset);
            if (!block.reachable)
            {
                continue;
            }
            for (auto id = block.firstInstruction; id != kInvalidIrInstructionId; id = program.instruction(id).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto end = select(program, paths, id);
                if (end != kInvalidIrInstructionId)
                {
                    id = end;
                }
            }
        }
        std::array<IrRegister, kMaximumEpochs> considered{};
        std::size_t consideredCount = 0;
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            for (auto id = program.block(function.firstBlock + offset).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& value = program.instruction(id);
                const auto last = end(value.result, id);
                if (last == kInvalidIrInstructionId || program.registerType(value.first) != ValueType::Reference ||
                    consideredCount == considered.size())
                {
                    continue;
                }
                bool seen = false;
                for (std::size_t index = 0; index < consideredCount; ++index)
                {
                    seen |= considered[index] == value.first;
                }
                bool stores = false;
                for (auto cursor = value.next; cursor != kInvalidIrInstructionId;
                     cursor = program.instruction(cursor).next)
                {
                    stores |= program.instruction(cursor).opcode == IrOpcode::StoreReference;
                    if (cursor == last)
                    {
                        break;
                    }
                }
                if (seen || !stores)
                {
                    continue;
                }
                considered[consideredCount++] = value.first;
                const auto path = paths.path(program, value.first);
                if (path.root != kInvalidIrRegister && path.size == 0 &&
                    !program.referenceType(program.registerReferenceType(value.first)).readOnly &&
                    proveEpoch(program, function, value.first, path.root, stop))
                {
                    epochs_[epochCount_++] = value.first;
                }
            }
        }
        return !stop.stop_requested();
    }

    [[nodiscard]] bool omitted(IrRegister value) const noexcept
    {
        return contains(value) && entries_[value - first_].region != kInvalidIrInstructionId;
    }

    [[nodiscard]] IrInstructionId end(IrRegister value, IrInstructionId definition) const noexcept
    {
        return omitted(value) && entries_[value - first_].region == definition ? entries_[value - first_].end
                                                                               : kInvalidIrInstructionId;
    }

    [[nodiscard]] bool epoch(IrRegister reference) const noexcept
    {
        for (std::size_t index = 0; index < epochCount_; ++index)
        {
            if (epochs_[index] == reference)
            {
                return true;
            }
        }
        return false;
    }

private:
    struct Entry
    {
        std::uint64_t definitions = 0;
        std::uint64_t uses = 0;
        IrInstructionId region = kInvalidIrInstructionId;
        IrInstructionId end = kInvalidIrInstructionId;
    };

    struct Reference
    {
        IrRegister value = kInvalidIrRegister;
        std::uint64_t uses = 0;
        bool ended = false;
    };

    struct Flow
    {
        IrBlockId block;
        bool active;
    };

    [[nodiscard]] static bool scalarRegister(const TypedProgram& program, IrRegister value) noexcept
    {
        return value == kInvalidIrRegister || ScalarAggregatePlan::scalar(program.registerType(value));
    }

    [[nodiscard]] static bool scalarControl(IrOpcode opcode) noexcept
    {
        switch (opcode)
        {
        case IrOpcode::EqualI32:
        case IrOpcode::NotEqualI32:
        case IrOpcode::LessI32:
        case IrOpcode::LessEqualI32:
        case IrOpcode::GreaterI32:
        case IrOpcode::GreaterEqualI32:
        case IrOpcode::EqualFloat:
        case IrOpcode::LessFloat:
        case IrOpcode::LessEqualFloat:
        case IrOpcode::GreaterFloat:
        case IrOpcode::GreaterEqualFloat:
        case IrOpcode::EqualBool:
        case IrOpcode::NotEqualBool:
        case IrOpcode::NotBool:
        case IrOpcode::Jump:
        case IrOpcode::JumpIfFalse:
        case IrOpcode::Assert:
            return true;
        default:
            return pureScalar(opcode);
        }
    }

    [[nodiscard]] bool proveEpoch(const TypedProgram& program,
                                  const IrFunction& function,
                                  IrRegister reference,
                                  IrRegister owner,
                                  const std::stop_token& stop)
    {
        if (!contains(reference) || entries_[reference - first_].definitions != 1 ||
            program.registerType(owner) != ValueType::DynamicArray)
        {
            return false;
        }
        IrInstructionId definition = kInvalidIrInstructionId;
        // An alias created before the epoch could remain live within it. Reject
        // every other reference formation from this owner, in all blocks.
        for (std::uint32_t offset = 0; offset < function.blockCount; ++offset)
        {
            for (auto id = program.block(function.firstBlock + offset).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& value = program.instruction(id);
                if (value.result == reference)
                {
                    if (value.opcode != IrOpcode::MakeReference || value.first != owner ||
                        value.global != kInvalidIrGlobalId)
                    {
                        return false;
                    }
                    definition = id;
                }
                else if (value.first == owner && value.result != kInvalidIrRegister &&
                         program.registerType(value.result) == ValueType::Reference)
                {
                    return false;
                }
            }
        }
        if (definition == kInvalidIrInstructionId)
        {
            return false;
        }
        visited_.assign(function.blockCount, 0);
        pending_.clear();
        const auto enqueue = [&](IrBlockId block, bool active)
        {
            const auto bit = static_cast<std::uint8_t>(active ? 2 : 1);
            auto& seen = visited_[block - function.firstBlock];
            if ((seen & bit) == 0)
            {
                seen |= bit;
                pending_.push_back({block, active});
            }
        };
        enqueue(function.entryBlock, false);
        // Each block is visited at most twice, once per may-live state. No
        // syntactic-loop, dominance, final-use or optimistic alias assumption.
        for (std::size_t next = 0; next < pending_.size(); ++next)
        {
            const auto flow = pending_[next];
            auto active = flow.active;
            for (auto id = program.block(flow.block).firstInstruction; id != kInvalidIrInstructionId;
                 id = program.instruction(id).next)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto& value = program.instruction(id);
                if (id == definition)
                {
                    if (active)
                    {
                        return false;
                    }
                    active = true;
                }
                else if (value.opcode == IrOpcode::EndValueLifetime && value.first == reference)
                {
                    active = false;
                }
                else if (value.first == reference)
                {
                    const auto last = end(value.result, id);
                    if (!active)
                    {
                        return false;
                    }
                    if (value.opcode == IrOpcode::ReferenceArrayElement && last != kInvalidIrInstructionId)
                    {
                        id = last;
                        continue;
                    }
                    if (value.opcode != IrOpcode::ArrayLength || !scalarRegister(program, value.result) ||
                        value.second != kInvalidIrRegister || value.third != kInvalidIrRegister)
                    {
                        return false;
                    }
                }
                else if (active && (!scalarControl(value.opcode) || !scalarRegister(program, value.result) ||
                                    !scalarRegister(program, value.first) || !scalarRegister(program, value.second) ||
                                    !scalarRegister(program, value.third)))
                {
                    return false;
                }
                if (value.opcode == IrOpcode::Jump || value.opcode == IrOpcode::JumpIfFalse)
                {
                    enqueue(value.target, active);
                    if (value.opcode == IrOpcode::Jump)
                    {
                        break;
                    }
                }
            }
        }
        return true;
    }

    [[nodiscard]] bool contains(IrRegister value) const noexcept
    {
        return value >= first_ && value - first_ < entries_.size();
    }

    void define(IrRegister value) noexcept
    {
        if (contains(value))
        {
            ++entries_[value - first_].definitions;
        }
    }

    void use(IrRegister value) noexcept
    {
        if (contains(value))
        {
            ++entries_[value - first_].uses;
        }
    }

    [[nodiscard]] static bool pureScalar(IrOpcode opcode) noexcept
    {
        switch (opcode)
        {
        case IrOpcode::LoadI32:
        case IrOpcode::LoadBool:
        case IrOpcode::LoadChar:
        case IrOpcode::LoadFloat:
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
        case IrOpcode::ConvertNumericChecked:
        case IrOpcode::ConvertCharChecked:
        case IrOpcode::ValidateEnum:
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

    [[nodiscard]] static bool
    eligible(const TypedProgram& program, const StaticReferencePlan& paths, const IrInstruction& projection) noexcept
    {
        if (projection.opcode != IrOpcode::ReferenceArrayElement)
        {
            return false;
        }
        const auto path = paths.path(program, projection.result);
        if (path.root == kInvalidIrRegister || path.size != 1 ||
            program.registerType(path.root) != ValueType::DynamicArray)
        {
            return false;
        }
        const auto& target = program.referenceType(program.registerReferenceType(projection.result)).target;
        if (target.type != ValueType::Struct)
        {
            return false;
        }
        const auto& structure = program.structType(target.structType);
        if (structure.hostObject.kind != interop::HostObjectKind::None || structure.fieldCount > 32)
        {
            return false;
        }
        for (std::uint32_t field = 0; field < structure.fieldCount; ++field)
        {
            if (!ScalarAggregatePlan::scalar(program.structFieldType(structure.fieldOffset + field).type))
            {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] IrInstructionId
    select(const TypedProgram& program, const StaticReferencePlan& paths, IrInstructionId start)
    {
        const auto& projection = program.instruction(start);
        if (!contains(projection.result) || !eligible(program, paths, projection))
        {
            return kInvalidIrInstructionId;
        }
        std::array<Reference, kMaximumReferences> references{};
        references[0].value = projection.result;
        std::size_t count = 1;
        const auto find = [&](IrRegister value) -> Reference*
        {
            for (std::size_t index = 0; index < count; ++index)
            {
                if (references[index].value == value)
                {
                    return &references[index];
                }
            }
            return nullptr;
        };
        std::size_t visited = 0;
        for (auto id = projection.next; id != kInvalidIrInstructionId && visited++ < kMaximumInstructions;
             id = program.instruction(id).next)
        {
            const auto& value = program.instruction(id);
            auto* reference = find(value.first);
            switch (value.opcode)
            {
            case IrOpcode::ReferenceStructField:
                if (value.first != projection.result || count == references.size() || !contains(value.result) ||
                    find(value.result) != nullptr)
                {
                    return kInvalidIrInstructionId;
                }
                references[count++].value = value.result;
                break;
            case IrOpcode::LoadReference:
            case IrOpcode::StoreReference:
                if (reference == nullptr || reference == &references[0] ||
                    !ScalarAggregatePlan::scalar(
                        program.registerType(value.opcode == IrOpcode::LoadReference ? value.result : value.second)))
                {
                    return kInvalidIrInstructionId;
                }
                break;
            case IrOpcode::LoadReferenceFieldPath:
                if (value.first != projection.result || value.argumentCount != 1 ||
                    !ScalarAggregatePlan::scalar(program.registerType(value.result)))
                {
                    return kInvalidIrInstructionId;
                }
                break;
            case IrOpcode::EndValueLifetime:
                if (reference == nullptr || reference->ended)
                {
                    return kInvalidIrInstructionId;
                }
                reference->ended = true;
                break;
            default:
                if (!pureScalar(value.opcode) || !ScalarAggregatePlan::scalar(program.registerType(value.result)))
                {
                    return kInvalidIrInstructionId;
                }
                break;
            }
            const std::array operands{value.first, value.second, value.third};
            for (std::size_t position = 0; position < operands.size(); ++position)
            {
                const auto operand = operands[position];
                if (auto* used = find(operand))
                {
                    if ((used->ended && value.opcode != IrOpcode::EndValueLifetime) || position != 0)
                    {
                        return kInvalidIrInstructionId;
                    }
                    ++used->uses;
                }
                else if (operand != kInvalidIrRegister && program.registerType(operand) == ValueType::Reference)
                {
                    // Even another apparently disjoint alias is a barrier in
                    // this first slice. Do not extend a cached pointer's epoch.
                    return kInvalidIrInstructionId;
                }
            }
            if (value.opcode != IrOpcode::EndValueLifetime || value.first != projection.result)
            {
                continue;
            }
            for (std::size_t index = 0; index < count; ++index)
            {
                const auto& used = references[index];
                const auto& total = entries_[used.value - first_];
                if (!used.ended || total.definitions != 1 || total.uses != used.uses)
                {
                    return kInvalidIrInstructionId;
                }
            }
            for (std::size_t index = 0; index < count; ++index)
            {
                auto& selected = entries_[references[index].value - first_];
                selected.region = start;
                selected.end = id;
            }
            return id;
        }
        return kInvalidIrInstructionId;
    }

    IrRegister first_ = kInvalidIrRegister;
    std::pmr::vector<Entry> entries_;
    std::pmr::vector<std::uint8_t> visited_;
    std::pmr::vector<Flow> pending_;
    std::array<IrRegister, kMaximumEpochs> epochs_{};
    std::size_t epochCount_ = 0;
};

}
