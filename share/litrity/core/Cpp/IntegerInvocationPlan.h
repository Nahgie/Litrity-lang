#pragma once

#include "Compiler/TypedIR.h"
#include "Cpp/ExactScalarPlan.h"
#include "Cpp/LocalScalarMapPlan.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory_resource>
#include <span>
#include <stop_token>
#include <utility>
#include <vector>

namespace litrity::cpp_detail
{

// Private proof for selected adapters and their integer/byte-only closures.
// Unknown operations and unresolved type cycles retain the ordinary boundary. Integer calls
// and exact internal floating intermediates may be recursive: rejection
// propagates through the complete reverse call graph.
// emitCpp verifies the complete IR before constructing its emitter: register,
// type and callee indices below belong to that exact verified program. This plan
// is not an artifact validator or an alternative to verifyTypedProgram.
class IntegerInvocationPlan
{
public:
    explicit IntegerInvocationPlan(std::pmr::memory_resource* resource)
        : independentFunctions_(resource)
    {
    }

    [[nodiscard]] bool
    prepare(const TypedProgram& program, const std::stop_token& stop, bool enabled, bool scalarNativeCalls = false)
    {
        ready_ = false;
        independentFunctions_.clear();
        if (!enabled || stop.stop_requested())
        {
            return !stop.stop_requested();
        }
        auto* resource = independentFunctions_.get_allocator().resource();
        // Native scalar roots admit only integer, bool and char registers.
        // Their classification never consults aggregate or reference nodes.
        const auto structures = scalarNativeCalls ? 0 : program.structTypeCount();
        const auto arrays = scalarNativeCalls ? 0 : program.arrayTypeCount();
        const auto references = scalarNativeCalls ? 0 : program.referenceTypeCount();
        const auto maximum = std::numeric_limits<std::size_t>::max();
        if (structures > maximum - arrays || structures + arrays >= maximum - references ||
            program.functionCount() == maximum)
        {
            return true;
        }
        const auto arrayStart = structures;
        const auto referenceStart = structures + arrays;
        Dependencies types(referenceStart + references, resource);
        const auto typeNode = [&](IrTypeMetadata type) noexcept -> std::size_t
        {
            switch (type.type)
            {
            case ValueType::Struct:
                return type.structType;
            case ValueType::FixedArray:
            case ValueType::DynamicArray:
                return arrayStart + type.arrayType;
            case ValueType::Reference:
                return referenceStart + type.referenceType;
            default:
                return maximum;
            }
        };
        const auto depend = [&](std::size_t owner, IrTypeMetadata type)
        {
            if (independentLeaf(program, type))
            {
                return;
            }
            const auto node = typeNode(type);
            if (node == maximum)
            {
                types.allow[owner] = false;
            }
            else
            {
                types.add(owner, node);
            }
        };
        for (IrStructId id = 0; id < structures; ++id)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            const auto& structure = program.structType(id);
            types.allow[id] = structure.hostObject.kind == interop::HostObjectKind::None;
            for (std::uint32_t field = 0; field < structure.fieldCount; ++field)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                depend(id, program.structFieldType(structure.fieldOffset + field));
            }
        }
        for (IrArrayId id = 0; id < arrays; ++id)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            depend(arrayStart + id, program.arrayType(id).element);
        }
        for (IrReferenceId id = 0; id < references; ++id)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            depend(referenceStart + id, program.referenceType(id).target);
        }
        if (!types.resolveTypes(stop))
        {
            return false;
        }
        const auto independentType = [&](IrTypeMetadata type) noexcept
        {
            if (scalarNativeCalls)
            {
                return isIntegerType(type.type) || type.type == ValueType::Bool || type.type == ValueType::Char;
            }
            const auto node = typeNode(type);
            return independentLeaf(program, type) || (node != maximum && types.allow[node]);
        };
        Dependencies calls(program.functionCount(), resource);
        ExactScalarPlan exact(resource);
        for (IrFunctionId id = 0; id < program.functionCount(); ++id)
        {
            if (stop.stop_requested())
            {
                return false;
            }
            const auto& function = program.function(id);
            calls.allow[id] = function.kind == FunctionKind::Ordinary && !function.isInitializer &&
                              (function.returnType == ValueType::Void ||
                               independentType({.type = function.returnType,
                                                .enumType = function.returnEnumType,
                                                .structType = function.returnStructType,
                                                .arrayType = function.returnArrayType,
                                                .containerType = function.returnContainerType}));
            bool hasFloating = false;
            for (std::uint32_t index = 0; index < function.registerCount; ++index)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                const auto reg = function.firstRegister + index;
                const bool floating = isFloatingType(program.registerType(reg));
                hasFloating = hasFloating || floating;
                calls.allow[id] = calls.allow[id] != 0 &&
                                  ((floating && !scalarNativeCalls) || independentType(program.registerMetadata(reg)));
            }
            if (hasFloating)
            {
                // Internal exact floating intermediates may produce only an
                // integer result. No floating value crosses a call boundary or
                // enters aggregate/reference storage, where its zero sign could
                // become observable outside the proof.
                calls.allow[id] = calls.allow[id] != 0 && isIntegerType(function.returnType);
                for (std::uint32_t index = 0; index < function.parameterCount; ++index)
                {
                    if (stop.stop_requested())
                    {
                        return false;
                    }
                    calls.allow[id] =
                        calls.allow[id] != 0 && !isFloatingType(program.registerType(
                                                    program.parameterRegister(function.parameterOffset + index)));
                }
                if (calls.allow[id] && !exact.prepare(program, id, stop))
                {
                    return false;
                }
            }
            for (std::uint32_t block = 0; block < function.blockCount; ++block)
            {
                const auto& source = program.block(function.firstBlock + block);
                for (auto instruction = source.firstInstruction; instruction != kInvalidIrInstructionId;
                     instruction = program.instruction(instruction).next)
                {
                    if (stop.stop_requested())
                    {
                        return false;
                    }
                    const auto& value = program.instruction(instruction);
                    const auto floatingRegister = [&](IrRegister reg) noexcept
                    {
                        return reg != kInvalidIrRegister && isFloatingType(program.registerType(reg));
                    };
                    const bool floatingInstruction =
                        hasFloating && (floatingRegister(value.result) || floatingRegister(value.first) ||
                                        floatingRegister(value.second) || floatingRegister(value.third));
                    calls.allow[id] = calls.allow[id] != 0 && value.global == kInvalidIrGlobalId &&
                                      (floatingInstruction ? exact.environmentIndependent(program, value)
                                                           : allowed(program, value, stop, scalarNativeCalls));
                    if (value.opcode == IrOpcode::Call)
                    {
                        calls.add(id, value.callee);
                    }
                }
            }
            if (calls.allow[id])
            {
                calls.allow[id] = hasFloating ? kExactFloating : kInteger;
            }
        }
        if (!calls.rejectCallers(stop) || stop.stop_requested())
        {
            return false;
        }
        independentFunctions_ = std::move(calls.allow);
        ready_ = true;
        return true;
    }

    [[nodiscard]] bool environmentIndependent(IrFunctionId function) const noexcept
    {
        return ready_ && function < independentFunctions_.size() && independentFunctions_[function] != 0;
    }

    // The target, rather than this compiler's host, must use the declared
    // floating evaluation format. Unknown/excess precision retains the ordinary
    // boundary even when the internal binary32 lattice certificate succeeds.
    [[nodiscard]] bool requiresDeclaredPrecision(IrFunctionId function) const noexcept
    {
        return ready_ && function < independentFunctions_.size() && independentFunctions_[function] == kExactFloating;
    }

private:
    static constexpr std::uint8_t kExactFloating = 1;
    static constexpr std::uint8_t kInteger = 2;

    class Dependencies
    {
    public:
        Dependencies(std::size_t count, std::pmr::memory_resource* resource)
            : allow(count, std::uint8_t{1}, resource)
            , edges_(resource)
            , offsets_(resource)
            , parents_(resource)
            , queue_(resource)
        {
        }

        void add(std::size_t parent, std::size_t child)
        {
            edges_.push_back({parent, child});
        }

        [[nodiscard]] bool resolveTypes(const std::stop_token& stop)
        {
            if (edges_.empty())
            {
                return !stop.stop_requested();
            }
            std::pmr::vector<std::size_t> pending(allow.size(), std::size_t{0}, allow.get_allocator().resource());
            if (!index(stop, pending))
            {
                return false;
            }
            for (std::size_t node = 0; node < allow.size(); ++node)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                if (allow[node] && pending[node] == 0)
                {
                    queue_.push_back(node);
                }
            }
            for (std::size_t cursor = 0; cursor < queue_.size(); ++cursor)
            {
                const auto child = queue_[cursor];
                for (auto edge = offsets_[child]; edge < offsets_[child + 1]; ++edge)
                {
                    if (stop.stop_requested())
                    {
                        return false;
                    }
                    const auto parent = parents_[edge];
                    if (--pending[parent] == 0 && allow[parent])
                    {
                        queue_.push_back(parent);
                    }
                }
            }
            for (std::size_t node = 0; node < allow.size(); ++node)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                allow[node] = allow[node] != 0 && pending[node] == 0;
            }
            return true;
        }

        [[nodiscard]] bool rejectCallers(const std::stop_token& stop)
        {
            if (edges_.empty())
            {
                return !stop.stop_requested();
            }
            if (!index(stop))
            {
                return false;
            }
            for (std::size_t node = 0; node < allow.size(); ++node)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                if (allow[node] != kInteger)
                {
                    queue_.push_back(node);
                }
            }
            for (std::size_t cursor = 0; cursor < queue_.size(); ++cursor)
            {
                const auto child = queue_[cursor];
                for (auto edge = offsets_[child]; edge < offsets_[child + 1]; ++edge)
                {
                    if (stop.stop_requested())
                    {
                        return false;
                    }
                    const auto parent = parents_[edge];
                    if (allow[parent] > allow[child])
                    {
                        // Canonical (0) dominates exact floating (1), which
                        // dominates integer-only (2). Each node can descend at
                        // most twice, including recursive call components.
                        allow[parent] = allow[child];
                        queue_.push_back(parent);
                    }
                }
            }
            return true;
        }

        std::pmr::vector<std::uint8_t> allow;

    private:
        struct Edge
        {
            std::size_t parent;
            std::size_t child;
        };

        std::pmr::vector<Edge> edges_;
        std::pmr::vector<std::size_t> offsets_;
        std::pmr::vector<std::size_t> parents_;
        std::pmr::vector<std::size_t> queue_;

        [[nodiscard]] bool index(const std::stop_token& stop, std::span<std::size_t> pending = {})
        {
            offsets_.resize(allow.size() + 1);
            for (const auto& edge : edges_)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                ++offsets_[edge.child + 1];
                if (!pending.empty())
                {
                    ++pending[edge.parent];
                }
            }
            for (std::size_t node = 1; node < offsets_.size(); ++node)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                offsets_[node] += offsets_[node - 1];
            }
            std::pmr::vector<std::size_t> cursor(offsets_, offsets_.get_allocator().resource());
            parents_.resize(edges_.size());
            for (const auto& edge : edges_)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                parents_[cursor[edge.child]++] = edge.parent;
            }
            return true;
        }
    };

    std::pmr::vector<std::uint8_t> independentFunctions_;
    bool ready_ = false;

    [[nodiscard]] static bool independentLeaf(const TypedProgram& program, IrTypeMetadata metadata) noexcept
    {
        const auto type = metadata.type;
        return isIntegerType(type) || type == ValueType::Bool || type == ValueType::Char || type == ValueType::String ||
               type == ValueType::StringBytesView ||
               (type == ValueType::Container && plainIntegerMap(program, metadata.containerType));
    }

    [[nodiscard]] static bool allowed(const TypedProgram& program,
                                      const IrInstruction& instruction,
                                      const std::stop_token& stop,
                                      bool scalarNativeCalls) noexcept
    {
        const auto type = [&](IrRegister reg) noexcept
        {
            return reg == kInvalidIrRegister ? ValueType::Void : program.registerType(reg);
        };
        switch (instruction.opcode)
        {
        case IrOpcode::NativeCall:
        {
            if (!scalarNativeCalls)
            {
                return false;
            }
            // Only direct integral value carriers. In particular, a discarded
            // floating result or an adapter with ownership/borrows cannot qualify.
            const auto& binding = program.nativeBindings()[instruction.callee];
            if (binding.result > interop::NativeValueType::U64 || !binding.lengths.empty())
            {
                return false;
            }
            for (const auto parameter : binding.parameters)
            {
                if (stop.stop_requested() || parameter < interop::NativeValueType::Bool ||
                    parameter > interop::NativeValueType::U64)
                {
                    return false;
                }
            }
            return true;
        }
        case IrOpcode::MakeContainer:
            return instruction.argumentCount == 0 && plainIntegerMap(program, instruction.containerType);
        case IrOpcode::ContainerCall:
        {
            const auto operation = static_cast<ContainerOperation>(instruction.unsignedImmediate);
            return (operation == ContainerOperation::Read || operation == ContainerOperation::Write ||
                    operation == ContainerOperation::Length) &&
                   plainIntegerMap(program, instruction.containerType);
        }
        // These producers and views use only integer/byte operations. String
        // ownership uses the existing noncanonical integer-aggregate policy:
        // idle MemoryDomain still captures/restores the immediate caller around
        // every upstream allocation or cleanup callback and reports failures.
        // No allocator, validity, bounds, clone or lifetime check is removed.
        case IrOpcode::LoadString:
            return type(instruction.result) == ValueType::String;
        case IrOpcode::ScalarToString:
            return type(instruction.result) == ValueType::String && isIntegerType(type(instruction.first));
        case IrOpcode::ConcatString:
            return type(instruction.result) == ValueType::String && type(instruction.first) == ValueType::String &&
                   type(instruction.second) == ValueType::String;
        case IrOpcode::ConcatStrings:
            if (type(instruction.result) != ValueType::String)
            {
                return false;
            }
            for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
            {
                if (stop.stop_requested() ||
                    type(program.callArgument(instruction.argumentOffset + index)) != ValueType::String)
                {
                    return false;
                }
            }
            return true;
        case IrOpcode::MakeStringBytesView:
            return type(instruction.result) == ValueType::StringBytesView &&
                   type(instruction.first) == ValueType::String;
        case IrOpcode::StringViewLength:
            return type(instruction.first) == ValueType::StringBytesView && isIntegerType(type(instruction.result));
        case IrOpcode::StringViewIndex:
            return type(instruction.first) == ValueType::StringBytesView && isIntegerType(type(instruction.second)) &&
                   type(instruction.result) == ValueType::U8;
        case IrOpcode::StringSplit:
            return type(instruction.first) == ValueType::String && type(instruction.second) == ValueType::String &&
                   type(instruction.result) == ValueType::DynamicArray &&
                   program.arrayType(program.registerArrayType(instruction.result)).element.type == ValueType::String;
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
        case IrOpcode::MakeStruct:
        case IrOpcode::LoadStructField:
        case IrOpcode::StoreStructField:
        case IrOpcode::MakeArray:
        case IrOpcode::LoadArrayElement:
        case IrOpcode::StoreArrayElement:
        case IrOpcode::ConvertArray:
        case IrOpcode::ArrayLength:
        case IrOpcode::ArrayCapacity:
        case IrOpcode::ArrayPush:
        case IrOpcode::ArrayPop:
        case IrOpcode::ArrayRemove:
        case IrOpcode::ArrayResize:
        case IrOpcode::ArrayReserve:
        case IrOpcode::ArrayClear:
        case IrOpcode::MakeReference:
        case IrOpcode::LoadReference:
        case IrOpcode::StoreReference:
        case IrOpcode::ReferenceArrayElement:
        case IrOpcode::ReferenceStructField:
        case IrOpcode::LoadReferenceFieldPath:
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
        case IrOpcode::Jump:
        case IrOpcode::JumpIfFalse:
        case IrOpcode::Call:
        case IrOpcode::Assert:
        case IrOpcode::Return:
        case IrOpcode::EndValueLifetime:
            return true;
        default:
            return false;
        }
    }
};

}
