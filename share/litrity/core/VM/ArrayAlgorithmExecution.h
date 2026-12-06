#pragma once

#include "Runtime/ArrayAlgorithms.h"
#include "Runtime/ArrayAlgorithmOperation.h"
#include "Runtime/ArrayIndexIterator.h"
#include "Runtime/FloatingArithmetic.h"
#include "VM/IntegerArithmetic.h"
#include "VM/Value.h"

#include <array>
#include <memory>
#include <span>

namespace litrity::detail
{
namespace array_algorithm_detail
{
[[nodiscard]] inline bool equal(const VmValue& left, const VmValue& right)
{
    if (left.type == ValueType::String)
    {
        return *left.stringValue() == *right.stringValue();
    }
    if (isFloatingType(left.type))
    {
        return left.scalar.floating() == right.scalar.floating();
    }
    return left.scalar.unsignedInteger() == right.scalar.unsignedInteger();
}

[[nodiscard]] inline bool less(const VmValue& left, const VmValue& right)
{
    if (left.type == ValueType::String)
    {
        return *left.stringValue() < *right.stringValue();
    }
    if (isFloatingType(left.type))
    {
        return runtime::ArrayLess{}(left.scalar.floating(), right.scalar.floating());
    }
    if (isSignedIntegerType(left.type))
    {
        return left.scalar.signedInteger() < right.scalar.signedInteger();
    }
    return left.scalar.unsignedInteger() < right.scalar.unsignedInteger();
}

[[nodiscard]] inline std::expected<VmScalarPayload, DiagnosticCode>
arithmetic(ValueType type, VmScalarPayload left, VmScalarPayload right, bool multiply)
{
    VmScalarPayload output;
    if (isFloatingType(type))
    {
        const auto calculate = [&]<typename Float>()
        {
            Float value{};
            if (multiply)
            {
                runtime::calculateFloating<runtime::FloatingOperation::Multiply>(
                    static_cast<Float>(left.floating()), static_cast<Float>(right.floating()), value);
            }
            else
            {
                runtime::calculateFloating<runtime::FloatingOperation::Add>(
                    static_cast<Float>(left.floating()), static_cast<Float>(right.floating()), value);
            }
            output.setFloating(value);
        };
        if (type == ValueType::F32)
        {
            calculate.template operator()<float>();
        }
        else
        {
            calculate.template operator()<double>();
        }
    }
    else
    {
        const auto opcode = multiply ? BytecodeOpcode::MultiplyI32Checked : BytecodeOpcode::AddI32Checked;
        if (isSignedIntegerType(type))
        {
            const auto value = checkedSignedInteger(opcode, left.signedInteger(), right.signedInteger(), type, {});
            if (!value)
            {
                return std::unexpected(value.error().kind == RuntimeTrapKind::IntegerUnderflow
                                           ? DiagnosticCode::IntegerUnderflow
                                           : DiagnosticCode::IntegerOverflow);
            }
            output.setSignedInteger(*value);
        }
        else
        {
            const auto value =
                checkedUnsignedInteger(opcode, left.unsignedInteger(), right.unsignedInteger(), type, {});
            if (!value)
            {
                return std::unexpected(DiagnosticCode::IntegerOverflow);
            }
            output.setUnsignedInteger(*value);
        }
    }
    return output;
}

[[nodiscard]] inline runtime::ResourceVector<VmValue>* values(VmValue& value, bool mutate)
{
    if (value.type == ValueType::DynamicArray)
    {
        if (!value.dynamicArray())
        {
            return nullptr;
        }
        if (mutate && value.dynamicArray().use_count() != 1)
        {
            value.dynamicArray() =
                std::allocate_shared<VmArrayStorage>(std::pmr::polymorphic_allocator<VmArrayStorage>(
                                                         value.dynamicArray()->values.get_allocator().resource()),
                                                     *value.dynamicArray());
        }
        return &value.dynamicArray()->values;
    }
    return value.type == ValueType::FixedArray ? value.managed.findFields() : nullptr;
}
}

template <class Read, class Write, class Resolve, class Trap, class Checkpoint>
[[nodiscard]] std::expected<void, RuntimeTrap> executeArrayAlgorithm(const BytecodeProgram& program,
                                                                     const BytecodeInstruction& instruction,
                                                                     std::pmr::memory_resource* memory,
                                                                     Read&& read,
                                                                     Write&& write,
                                                                     Resolve&& resolve,
                                                                     Trap&& trap,
                                                                     Checkpoint checkpoint)
{
    using runtime::LibraryOperation;
    const auto operation = static_cast<LibraryOperation>(instruction.fieldIndex);
    const auto failure = [&](DiagnosticCode code)
    {
        const auto kind = code == DiagnosticCode::IntegerOverflow    ? RuntimeTrapKind::IntegerOverflow
                          : code == DiagnosticCode::IntegerUnderflow ? RuntimeTrapKind::IntegerUnderflow
                                                                     : RuntimeTrapKind::InvalidArgument;
        return std::unexpected(trap(kind, instruction.range, "array algorithm argument or arithmetic is invalid"));
    };
    std::array<const VmValue*, 3> arguments{};
    for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
    {
        const auto reg = program.callArguments[instruction.argumentOffset + index];
        const auto value = read(reg, program.registerTypes[reg]);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        arguments[index] = *value;
    }
    const auto mutationMinimum = runtime::arrayAlgorithmMutationMinimum(operation);
    const auto receiver = resolve(*arguments[0], mutationMinimum != 0);
    if (!receiver)
    {
        return std::unexpected(receiver.error());
    }
    const auto boolean = [&](bool value) -> std::expected<void, RuntimeTrap>
    {
        const auto destination = write(instruction.result, ValueType::Bool);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        (*destination)->scalar.setBoolean(value);
        return {};
    };
    const auto count = [&](std::uint64_t value) -> std::expected<void, RuntimeTrap>
    {
        const auto destination = write(instruction.result, ValueType::U64);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        (*destination)->scalar.setUnsignedInteger(value);
        return {};
    };
    if (mutationMinimum != 0 && (*receiver)->type == ValueType::DynamicArray)
    {
        const auto& owner = std::as_const(**receiver).dynamicArray();
        if (owner && owner->values.size() < mutationMinimum)
        {
            return operation == LibraryOperation::ArrayUniqueAdjacent ? count(0) : std::expected<void, RuntimeTrap>{};
        }
    }
    auto* storage = array_algorithm_detail::values(**receiver, mutationMinimum != 0);
    if (!storage)
    {
        return std::unexpected(
            trap(RuntimeTrapKind::InvalidBytecode, instruction.range, "array algorithm has no receiver storage"));
    }
    auto access = [&](std::ptrdiff_t index) -> VmValue&
    {
        checkpoint(1);
        return (*storage)[static_cast<std::size_t>(index)];
    };
    const runtime::ArrayIndexIterator first(access, 0);
    const runtime::ArrayIndexIterator last(access, static_cast<std::ptrdiff_t>(storage->size()));
    const auto publish = [&](const VmValue& value) -> std::expected<void, RuntimeTrap>
    {
        const auto destination = resolve(*arguments[runtime::arrayAlgorithmOutput(operation)], true);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        **destination = value;
        return boolean(true);
    };
    switch (operation)
    {
    case LibraryOperation::ArrayContains:
        return boolean(runtime::arrayContains(first, last, *arguments[1], array_algorithm_detail::equal));
    case LibraryOperation::ArrayCount:
        return count(runtime::arrayCount(first, last, *arguments[1], array_algorithm_detail::equal));
    case LibraryOperation::ArrayTryIndexOf:
    case LibraryOperation::ArrayTryBinarySearch:
    {
        std::uint64_t index = 0;
        const auto found =
            operation == LibraryOperation::ArrayTryIndexOf
                ? std::expected<bool, DiagnosticCode>(
                      runtime::arrayTryIndexOf(first, last, *arguments[1], index, array_algorithm_detail::equal))
                : runtime::arrayTryBinarySearch(first, last, *arguments[1], index, array_algorithm_detail::less);
        if (!found)
        {
            return failure(found.error());
        }
        if (!*found)
        {
            return boolean(false);
        }
        VmValue output;
        output.type = ValueType::U64;
        output.initialized = true;
        output.scalar.setUnsignedInteger(index);
        return publish(output);
    }
    case LibraryOperation::ArrayLowerBound:
    case LibraryOperation::ArrayUpperBound:
    {
        const auto result = operation == LibraryOperation::ArrayLowerBound
                                ? runtime::arrayLowerBound(first, last, *arguments[1], array_algorithm_detail::less)
                                : runtime::arrayUpperBound(first, last, *arguments[1], array_algorithm_detail::less);
        return result ? count(*result) : std::expected<void, RuntimeTrap>(failure(result.error()));
    }
    case LibraryOperation::ArrayReverse:
        runtime::arrayReverse(first, last);
        return {};
    case LibraryOperation::ArrayFill:
        runtime::arrayFill(first, last, *arguments[1]);
        return {};
    case LibraryOperation::ArraySort:
    case LibraryOperation::ArraySortDescending:
    case LibraryOperation::ArrayStableSort:
    case LibraryOperation::ArrayStableSortDescending:
    case LibraryOperation::ArrayIsSorted:
    case LibraryOperation::ArrayIsSortedDescending:
    {
        const bool descending = operation == LibraryOperation::ArraySortDescending ||
                                operation == LibraryOperation::ArrayStableSortDescending ||
                                operation == LibraryOperation::ArrayIsSortedDescending;
        const auto less = [&](const VmValue& left, const VmValue& right)
        {
            checkpoint(1);
            return descending ? array_algorithm_detail::less(right, left) : array_algorithm_detail::less(left, right);
        };
        if (operation == LibraryOperation::ArrayIsSorted || operation == LibraryOperation::ArrayIsSortedDescending)
        {
            return boolean(runtime::arrayIsSorted(first, last, less));
        }
        if (operation == LibraryOperation::ArrayStableSort || operation == LibraryOperation::ArrayStableSortDescending)
        {
            runtime::arrayStableSort(first, last, memory, less);
        }
        else
        {
            runtime::arraySort(first, last, less);
        }
        return {};
    }
    case LibraryOperation::ArrayUniqueAdjacent:
    {
        const auto retained = runtime::arrayUniqueAdjacent(first, last, array_algorithm_detail::equal) - first;
        const auto removed = storage->size() - static_cast<std::size_t>(retained);
        storage->erase(storage->begin() + retained, storage->end());
        return count(removed);
    }
    case LibraryOperation::ArrayTryMin:
    case LibraryOperation::ArrayTryMax:
    {
        VmValue selected;
        const auto prefer = [&](const VmValue& candidate, const VmValue& current)
        {
            if (isFloatingType(candidate.type))
            {
                return operation == LibraryOperation::ArrayTryMax
                           ? runtime::ArrayPreferExtremum<true>{}(candidate.scalar.floating(),
                                                                  current.scalar.floating())
                           : runtime::ArrayPreferExtremum<false>{}(candidate.scalar.floating(),
                                                                   current.scalar.floating());
            }
            return operation == LibraryOperation::ArrayTryMax ? array_algorithm_detail::less(current, candidate)
                                                              : array_algorithm_detail::less(candidate, current);
        };
        return runtime::arrayTryExtremum(first, last, selected, prefer) ? publish(selected) : boolean(false);
    }
    default:
        break;
    }
    const auto type = program.arrayTypes[(*receiver)->arrayType].element.type;
    const auto add = [&](VmScalarPayload left, VmScalarPayload right)
    {
        return array_algorithm_detail::arithmetic(type, left, right, false);
    };
    const auto multiply = [&](VmScalarPayload left, VmScalarPayload right)
    {
        return array_algorithm_detail::arithmetic(type, left, right, true);
    };
    const auto project = [](const VmValue& value)
    {
        return value.scalar;
    };
    const auto store = [](VmValue& target, VmScalarPayload value)
    {
        target.scalar = value;
    };
    if (operation == LibraryOperation::ArrayIota)
    {
        auto value = arguments[1]->scalar;
        VmScalarPayload one;
        one.setUnsignedInteger(1);
        for (auto iterator = first; iterator != last;)
        {
            (*iterator).scalar = value;
            if (++iterator == last)
            {
                break;
            }
            const auto next = add(value, one);
            if (!next)
            {
                return failure(next.error());
            }
            value = *next;
        }
        return {};
    }
    if (operation == LibraryOperation::ArrayPrefixSum)
    {
        auto output =
            std::allocate_shared<VmArrayStorage>(std::pmr::polymorphic_allocator<VmArrayStorage>(memory), memory);
        output->values.resize(storage->size());
        for (auto& value : output->values)
        {
            checkpoint(1);
            value.type = type;
            value.initialized = true;
        }
        const auto result =
            runtime::arrayPrefixSum(first, last, output->values.begin(), arguments[1]->scalar, add, project, store);
        if (!result)
        {
            return failure(result.error());
        }
        const auto destination = write(instruction.result, ValueType::DynamicArray);
        if (!destination)
        {
            return std::unexpected(destination.error());
        }
        (*destination)->dynamicArray() = std::move(output);
        return {};
    }
    std::expected<VmScalarPayload, DiagnosticCode> result;
    if (operation == LibraryOperation::ArrayDot)
    {
        const auto other = resolve(*arguments[1], false);
        if (!other)
        {
            return std::unexpected(other.error());
        }
        const auto* otherValues = array_algorithm_detail::values(**other, false);
        if (!otherValues)
        {
            return failure(DiagnosticCode::RuntimeInvalidArgument);
        }
        result = runtime::arrayDot(first,
                                   last,
                                   otherValues->begin(),
                                   otherValues->end(),
                                   arguments[2]->scalar,
                                   add,
                                   multiply,
                                   project,
                                   project);
    }
    else
    {
        result = operation == LibraryOperation::ArraySum
                     ? runtime::arraySum(first, last, arguments[1]->scalar, add, project)
                     : runtime::arrayProduct(first, last, arguments[1]->scalar, multiply, project);
    }
    if (!result)
    {
        return failure(result.error());
    }
    const auto destination = write(instruction.result, type);
    if (!destination)
    {
        return std::unexpected(destination.error());
    }
    (*destination)->scalar = *result;
    return {};
}
}
