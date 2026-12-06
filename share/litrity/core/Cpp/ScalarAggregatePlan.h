#pragma once

#include "Compiler/TypedIR.h"
#include "Cpp/FixedReadOnlyParameterPlan.h"
#include "Cpp/FixedSnapshotPlan.h"
#include "Runtime/LibraryOperation.h"

#include <memory_resource>
#include <stop_token>
#include <vector>

namespace litrity::cpp_detail
{

class ScalarAggregatePlan
{
public:
    static constexpr std::size_t kMaximumLocalBytes = 2048;

    struct Projection
    {
        IrInstructionId lastField = kInvalidIrInstructionId;
        IrInstructionId end = kInvalidIrInstructionId;
        std::uint32_t fields = 0;
    };

    explicit ScalarAggregatePlan(std::pmr::memory_resource* resource)
        : entries_(std::size_t{0}, resource)
    {
    }

    [[nodiscard]] static bool scalar(ValueType type) noexcept
    {
        return isIntegerType(type) || isFloatingType(type) || type == ValueType::Bool || type == ValueType::Char;
    }

    [[nodiscard]] static bool flat(const TypedProgram& program, IrRegister value) noexcept
    {
        if (program.registerType(value) != ValueType::Struct)
        {
            return false;
        }
        const auto& structure = program.structType(program.registerStructType(value));
        if (structure.hostObject.kind != interop::HostObjectKind::None || structure.fieldCount > 32)
        {
            return false;
        }
        for (std::uint32_t field = 0; field < structure.fieldCount; ++field)
        {
            if (!scalar(program.structFieldType(structure.fieldOffset + field).type))
            {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] static bool fixedScalars(const TypedProgram& program, IrRegister value) noexcept
    {
        if (program.registerType(value) != ValueType::FixedArray)
        {
            return false;
        }
        const auto& array = program.arrayType(program.registerArrayType(value));
        // This is only an early shape bound. The generated selection checks the
        // actual complete holder's sizeof(expected), including padding, against
        // kMaximumLocalBytes; execution planning separately bounds call depth.
        return !array.dynamic && array.length <= 256 && scalar(array.element.type);
    }

    [[nodiscard]] static Projection projectedRead(const TypedProgram& program, const IrInstruction& load) noexcept
    {
        if (load.opcode != IrOpcode::LoadArrayElement || !flat(program, load.result) ||
            program.registerType(load.first) == ValueType::Reference)
        {
            return {};
        }
        Projection result;
        auto current = load.next;
        std::uint32_t visited = 0;
        while (current != kInvalidIrInstructionId && visited++ < 64)
        {
            const auto& field = program.instruction(current);
            if (field.opcode != IrOpcode::LoadStructField || field.first != load.result ||
                !scalar(program.registerType(field.result)))
            {
                break;
            }
            result.lastField = current;
            ++result.fields;
            current = field.next;
        }
        if (result.fields == 0)
        {
            return {};
        }
        for (; current != kInvalidIrInstructionId && visited++ < 64; current = program.instruction(current).next)
        {
            const auto& value = program.instruction(current);
            if (value.opcode == IrOpcode::EndValueLifetime && value.first == load.result)
            {
                result.end = current;
                return result;
            }
            if (!pureScalar(value.opcode) || !scalar(program.registerType(value.result)) ||
                value.first == load.result || value.second == load.result || value.third == load.result)
            {
                break;
            }
        }
        return {};
    }

    [[nodiscard]] bool
    prepare(const TypedProgram& program, IrFunctionId functionId, const std::stop_token& stop, bool enabled)
    {
        entries_.clear();
        first_ = program.function(functionId).firstRegister;
        if (!snapshots_.prepare(program, functionId, stop, enabled))
        {
            return false;
        }
        if (!enabled)
        {
            return true;
        }
        const auto& function = program.function(functionId);
        bool fixedForwarding = true;
        std::uint32_t firstScalar = 0;
        for (; firstScalar < function.registerCount; ++firstScalar)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            fixedForwarding &= program.registerType(first_ + firstScalar) != ValueType::Reference;
            if (flat(program, first_ + firstScalar) || fixedScalars(program, first_ + firstScalar))
            {
                break;
            }
        }
        if (firstScalar == function.registerCount)
        {
            return true;
        }
        entries_.resize(function.registerCount);
        for (std::uint32_t index = firstScalar; index < function.registerCount; ++index)
        {
            entries_[index].local = flat(program, first_ + index) || fixedScalars(program, first_ + index);
            fixedForwarding &= program.registerType(first_ + index) != ValueType::Reference;
        }
        for (std::uint32_t index = 0; index < function.parameterCount; ++index)
        {
            exclude(program.parameterRegister(function.parameterOffset + index));
        }
        for (std::uint32_t blockIndex = 0; blockIndex < function.blockCount; ++blockIndex)
        {
            const auto& block = program.block(function.firstBlock + blockIndex);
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
                const auto& value = program.instruction(id);
                const bool complexCall = value.opcode == IrOpcode::LibraryCall && complexValueCall(value);
                if (auto* result = entry(value.result))
                {
                    ++result->definitions;
                    if (value.opcode == IrOpcode::LoadArrayElement)
                    {
                        result->projection = projectedRead(program, value);
                    }
                    else if (fixedForwarding && value.opcode == IrOpcode::MakeArray &&
                             fixedScalars(program, value.result))
                    {
                        selectConstruction(program, value, *result);
                    }
                    else if (value.opcode != IrOpcode::MakeStruct && value.opcode != IrOpcode::Move && !complexCall &&
                             !(value.opcode == IrOpcode::MakeArray && fixedScalars(program, value.result)))
                    {
                        result->local = false;
                    }
                }
                if (auto* used = entry(value.first))
                {
                    if (value.opcode == IrOpcode::LoadStructField || id == used->constructionMove)
                    {
                        ++used->reads;
                    }
                    else if (value.opcode == IrOpcode::EndValueLifetime)
                    {
                        ++used->ends;
                    }
                    else
                    {
                        used->otherUse = true;
                        const bool fixedReadOrWrite =
                            fixedScalars(program, value.first) &&
                            (value.opcode == IrOpcode::LoadArrayElement ||
                             value.opcode == IrOpcode::StoreArrayElement || value.opcode == IrOpcode::ArrayLength);
                        // A closed complex return transfers its two scalar slots
                        // into the caller's independent output. No local address
                        // survives the copy; reference-producing uses still veto
                        // this register elsewhere in the same analysis.
                        const bool complexReturn = value.opcode == IrOpcode::Return && complex(program, value.first);
                        if (value.opcode != IrOpcode::StoreStructField && value.opcode != IrOpcode::Move &&
                            !fixedReadOrWrite && !complexReturn)
                        {
                            used->local = false;
                        }
                    }
                }
                if (value.opcode == IrOpcode::ArrayPush)
                {
                    // ArrayPush copies its value into independently owned array
                    // storage; it never retains the source object's address.
                    // Only the already-eligible flat scalar source stays local.
                    // This remains a real use, so projected materialization must
                    // not omit the physical source needed by the copy.
                    if (auto* copied = entry(value.second))
                    {
                        copied->otherUse = true;
                    }
                }
                else
                {
                    exclude(value.second);
                }
                exclude(value.third);
                // Only these opcodes use the call-argument table. Other
                // argumentOffset/count fields may describe field paths or tasks.
                switch (value.opcode)
                {
                case IrOpcode::Call:
                {
                    bool hasFixedArgument = false;
                    for (std::uint32_t index = 0; index < value.argumentCount; ++index)
                    {
                        const auto argument = program.callArgument(value.argumentOffset + index);
                        hasFixedArgument |= local(argument) && fixedScalars(program, argument);
                    }
                    FixedReadOnlyParameterPlan leaf;
                    if (hasFixedArgument && !leaf.prepare(program, value.callee, stop, true))
                    {
                        return false;
                    }
                    for (std::uint32_t index = 0; index < value.argumentCount; ++index)
                    {
                        const auto argument = program.callArgument(value.argumentOffset + index);
                        if (leaf.selected() && index == leaf.parameterIndex())
                        {
                            // The closed synchronous leaf only observes this
                            // owner and cannot publish its address. Keep its
                            // actual value while allowing bounded local storage.
                            if (auto* used = entry(argument))
                            {
                                used->otherUse = true;
                            }
                        }
                        else
                        {
                            exclude(argument);
                        }
                    }
                    break;
                }
                case IrOpcode::LibraryCall:
                    for (std::uint32_t index = 0; index < value.argumentCount; ++index)
                    {
                        const auto argument = program.callArgument(value.argumentOffset + index);
                        if (complexCall)
                        {
                            // Ordinary complex kernels consume checked scalar
                            // snapshots synchronously. They never retain input
                            // addresses or publish an alias. Keep the physical
                            // source, but permit the existing bounded holder.
                            if (auto* used = entry(argument))
                            {
                                used->otherUse = true;
                            }
                        }
                        else
                        {
                            exclude(argument);
                        }
                    }
                    break;
                case IrOpcode::MakeStruct:
                case IrOpcode::MakeArray:
                case IrOpcode::MakeMap:
                case IrOpcode::NativeCall:
                case IrOpcode::HostCall:
                case IrOpcode::ConcatStrings:
                case IrOpcode::FloatApproxEqual:
                case IrOpcode::MakeContainer:
                case IrOpcode::ContainerCall:
                case IrOpcode::GeneratorCreate:
                case IrOpcode::CreateOperation:
                case IrOpcode::SpawnOperation:
                    for (std::uint32_t index = 0; index < value.argumentCount; ++index)
                    {
                        exclude(program.callArgument(value.argumentOffset + index));
                    }
                    break;
                default:
                    break;
                }
            }
        }
        return true;
    }

    [[nodiscard]] bool local(IrRegister value) const noexcept
    {
        return contains(value) && entries_[value - first_].local;
    }

    [[nodiscard]] bool omitted(IrRegister value) const noexcept
    {
        if (snapshotSource(value) != kInvalidIrRegister)
        {
            return true;
        }
        if (!contains(value))
        {
            return false;
        }
        const auto& item = entries_[value - first_];
        return item.local && item.definitions == 1 && !item.otherUse && item.ends == 1 &&
               ((item.projection.end != kInvalidIrInstructionId && item.reads == item.projection.fields) ||
                (item.constructionDestination != kInvalidIrRegister && item.reads == 1));
    }

    [[nodiscard]] IrRegister constructionDestination(IrRegister value) const noexcept
    {
        return omitted(value) ? entries_[value - first_].constructionDestination : kInvalidIrRegister;
    }

    [[nodiscard]] IrRegister snapshotSource(IrRegister value) const noexcept
    {
        const auto source = snapshots_.source(value);
        return local(value) && local(source) ? source : kInvalidIrRegister;
    }

private:
    [[nodiscard]] static bool complex(const TypedProgram& program, IrRegister value) noexcept
    {
        if (!flat(program, value))
        {
            return false;
        }
        const auto kind = program.structType(program.registerStructType(value)).libraryKind;
        return kind == runtime::LibraryStructKind::Complex32 || kind == runtime::LibraryStructKind::Complex64;
    }

    [[nodiscard]] static bool complexValueCall(const IrInstruction& instruction) noexcept
    {
        const auto* signature = runtime::librarySignature(instruction.fieldIndex);
        // The mandatory IR verifier establishes exact closed operand/result
        // types. Try forms have mutable output references and retain the
        // original conservative reference/storage proof.
        return signature != nullptr && signature->arguments == runtime::LibraryArguments::Complex &&
               signature->result != runtime::LibraryResult::Bool;
    }

    struct Entry
    {
        Projection projection;
        IrInstructionId constructionMove = kInvalidIrInstructionId;
        IrRegister constructionDestination = kInvalidIrRegister;
        std::uint32_t definitions = 0;
        std::uint32_t reads = 0;
        std::uint32_t ends = 0;
        bool local = false;
        bool otherUse = false;
    };

    static void selectConstruction(const TypedProgram& program, const IrInstruction& make, Entry& selected) noexcept
    {
        if (make.next == kInvalidIrInstructionId)
        {
            return;
        }
        const auto& move = program.instruction(make.next);
        if (move.opcode != IrOpcode::Move || move.first != make.result || move.result == make.result ||
            program.registerType(move.result) != ValueType::FixedArray ||
            program.registerArrayType(move.result) != program.registerArrayType(make.result) ||
            move.next == kInvalidIrInstructionId)
        {
            return;
        }
        const auto& end = program.instruction(move.next);
        if (end.opcode != IrOpcode::EndValueLifetime || end.first != make.result)
        {
            return;
        }
        // The verifier already checked the exact constructor arity and scalar
        // argument types. They were evaluated into independent registers before
        // MakeArray. Filling their final destination cannot allocate, retain,
        // call out or fail; there is no reference register that could observe an
        // earlier destination write. The source's End/domain check is retained.
        selected.constructionMove = make.next;
        selected.constructionDestination = move.result;
    }

    [[nodiscard]] bool contains(IrRegister value) const noexcept
    {
        return value >= first_ && value - first_ < entries_.size();
    }

    [[nodiscard]] Entry* entry(IrRegister value) noexcept
    {
        return contains(value) ? &entries_[value - first_] : nullptr;
    }

    void exclude(IrRegister value) noexcept
    {
        if (auto* item = entry(value))
        {
            item->local = false;
            item->otherUse = true;
        }
    }

    [[nodiscard]] static bool pureScalar(IrOpcode opcode) noexcept
    {
        switch (opcode)
        {
        case IrOpcode::Move:
        case IrOpcode::AddI32Checked:
        case IrOpcode::SubtractI32Checked:
        case IrOpcode::MultiplyI32Checked:
        case IrOpcode::DivideI32Checked:
        case IrOpcode::RemainderI32Checked:
        case IrOpcode::AddFloat:
        case IrOpcode::SubtractFloat:
        case IrOpcode::MultiplyFloat:
        case IrOpcode::DivideFloat:
            return true;
        default:
            return false;
        }
    }

    IrRegister first_ = kInvalidIrRegister;
    std::pmr::vector<Entry> entries_;
    FixedSnapshotPlan snapshots_;
};

}
