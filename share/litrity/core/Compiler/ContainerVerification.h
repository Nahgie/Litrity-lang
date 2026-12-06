#pragma once

#include "Compiler/TypedIR.h"
#include "Runtime/ContainerOperation.h"

#include <array>
#include <span>
#include <cstdint>
#include <limits>

namespace litrity::detail
{
enum class ContainerArgument : std::uint8_t
{
    None,
    Key,
    Element,
    Index,
    Output,
};

enum class ContainerResult : std::uint8_t
{
    Void,
    Bool,
    Length,
    Element,
    Array,
};

struct ContainerCallShape
{
    bool valid = false;
    bool mutates = false;
    bool copiesElement = false;
    ContainerResult result = ContainerResult::Void;
    std::array<ContainerArgument, 3> arguments{};
    std::uint8_t count = 0;
};

template <class Visit, class Metadata, class Reference>
[[nodiscard]] const char* containerCursorDeclarationError(
    std::span<std::uint8_t> modes, IrRegister firstRegister, Visit&& visit, Metadata&& metadata, Reference&& reference)
{
    const char* error = nullptr;
    if (!visit(
            [&](const auto& instruction)
            {
                using Op = decltype(instruction.opcode);
                if (instruction.opcode == Op::ContainerCursorBegin)
                {
                    auto& mode = modes[instruction.result - firstRegister];
                    if (mode != (+std::numeric_limits<std::uint8_t>::max()))
                    {
                        error = "private cursor register has more than one creation instruction";
                        return false;
                    }
                    mode = static_cast<std::uint8_t>(instruction.immediate);
                }
                return true;
            }))
    {
        return error;
    }
    visit(
        [&](const auto& instruction)
        {
            using Op = decltype(instruction.opcode);
            if (instruction.opcode == Op::ContainerCursorReference)
            {
                const auto mode = modes[instruction.first - firstRegister];
                if (mode == (+std::numeric_limits<std::uint8_t>::max()) ||
                    mode == static_cast<std::uint8_t>(ContainerIterationMode::Snapshot) ||
                    (mode == static_cast<std::uint8_t>(ContainerIterationMode::ConstBorrow) &&
                     !reference(metadata(instruction.result).referenceType).readOnly))
                {
                    error = "cursor reference is incompatible with its creation borrow mode";
                    return false;
                }
            }
            return true;
        });
    return error;
}

[[nodiscard]] inline ContainerCallShape containerCallShape(ContainerKind kind, ContainerOperation operation) noexcept
{
    using A = ContainerArgument;
    using R = ContainerResult;
    const bool map = isMapContainerKind(kind);
    const bool set = isSetContainerKind(kind);
    const bool multi = isMultiContainerKind(kind);
    const bool ends = kind == ContainerKind::List || kind == ContainerKind::Deque;
    const bool queue = kind == ContainerKind::Queue;
    const bool matrix = kind == ContainerKind::Matrix;
    const auto shape =
        [](bool valid, bool mutates, bool copies, R result, A first = A::None, A second = A::None, A third = A::None)
    {
        return ContainerCallShape{
            valid,
            mutates,
            copies,
            result,
            {first, second, third},
            static_cast<std::uint8_t>((first != A::None) + (second != A::None) + (third != A::None))};
    };
    switch (operation)
    {
    case ContainerOperation::Length:
        return shape(isValidContainerKind(kind), false, false, R::Length);
    case ContainerOperation::Rows:
    case ContainerOperation::Columns:
        return shape(matrix, false, false, R::Length);
    case ContainerOperation::Clear:
        return shape(isValidContainerKind(kind), true, false, R::Void);
    case ContainerOperation::Read:
        return matrix ? shape(true, false, true, R::Element, A::Index, A::Index)
                      : shape(ends || (map && !multi), false, true, R::Element, map ? A::Key : A::Index);
    case ContainerOperation::Write:
        return matrix ? shape(true, true, false, R::Void, A::Index, A::Index, A::Element)
                      : shape(ends || (map && !multi), true, false, R::Void, map ? A::Key : A::Index, A::Element);
    case ContainerOperation::PushFront:
        return shape(ends, true, false, R::Void, A::Element);
    case ContainerOperation::PushBack:
        return shape(ends || queue, true, false, R::Void, A::Element);
    case ContainerOperation::PopFront:
        return shape(ends || queue, true, false, R::Element);
    case ContainerOperation::PopBack:
        return shape(ends, true, false, R::Element);
    case ContainerOperation::TryFront:
    case ContainerOperation::TryBack:
        return shape(ends, false, true, R::Bool, A::Output);
    case ContainerOperation::TryPopFront:
        return shape(ends || queue, true, false, R::Bool, A::Output);
    case ContainerOperation::TryPopBack:
        return shape(ends, true, false, R::Bool, A::Output);
    case ContainerOperation::Peek:
        return shape(queue, false, true, R::Element);
    case ContainerOperation::TryPeek:
        return shape(queue, false, true, R::Bool, A::Output);
    case ContainerOperation::Contains:
        return shape(map || set, false, false, R::Bool, A::Key);
    case ContainerOperation::TryGet:
        return matrix ? shape(true, false, true, R::Bool, A::Index, A::Index, A::Output)
                      : shape(map && !multi, false, true, R::Bool, A::Key, A::Output);
    case ContainerOperation::TryAdd:
        return shape(map && !multi, true, false, R::Bool, A::Key, A::Element);
    case ContainerOperation::Add:
        return map ? shape(multi, true, false, R::Void, A::Key, A::Element)
                   : shape(set, true, false, multi ? R::Void : R::Bool, A::Key);
    case ContainerOperation::Remove:
        return shape((map || set) && !multi, true, false, R::Void, A::Key);
    case ContainerOperation::TryRemove:
        return map ? shape(!multi, true, false, R::Bool, A::Key, A::Output)
                   : shape(set && !multi, true, false, R::Bool, A::Key);
    case ContainerOperation::Count:
        return shape((map || set) && multi, false, false, R::Length, A::Key);
    case ContainerOperation::GetFirst:
        return shape(map && multi, false, true, R::Element, A::Key);
    case ContainerOperation::TryGetFirst:
        return shape(map && multi, false, true, R::Bool, A::Key, A::Output);
    case ContainerOperation::GetAll:
        return shape(map && multi, false, true, R::Array, A::Key);
    case ContainerOperation::RemoveFirst:
        return shape((map || set) && multi, true, false, map ? R::Element : R::Void, A::Key);
    case ContainerOperation::TryRemoveFirst:
        return map ? shape(multi, true, false, R::Bool, A::Key, A::Output)
                   : shape(set && multi, true, false, R::Bool, A::Key);
    case ContainerOperation::RemoveAll:
        return shape((map || set) && multi, true, false, R::Length, A::Key);
    case ContainerOperation::Resize:
        return shape(matrix, true, true, R::Void, A::Index, A::Index, A::Element);
    default:
        return {};
    }
}

// Table bounds, complete register metadata and argument slice bounds are checked
// independently by each caller before this allocation-free shape check.
template <class Instruction, class Metadata, class Reference, class Array, class Argument, class Poll>
[[nodiscard]] const char* containerInstructionError(const Instruction& instruction,
                                                    const IrContainerType& container,
                                                    Metadata&& metadata,
                                                    Reference&& reference,
                                                    Array&& array,
                                                    Argument&& argument,
                                                    Poll&& poll)
{
    using Op = decltype(instruction.opcode);
    const IrTypeMetadata owner{.type = ValueType::Container, .containerType = instruction.containerType};
    const IrTypeMetadata cursor{.type = ValueType::ContainerCursor, .containerType = instruction.containerType};
    const auto result = metadata(instruction.result);
    const auto first = metadata(instruction.first);
    const auto receiver = [&](bool mutates)
    {
        return first == owner ||
               (first.type == ValueType::Reference && reference(first.referenceType).target == owner &&
                (!mutates || !reference(first.referenceType).readOnly));
    };
    const auto index = [](IrTypeMetadata type)
    {
        return isIntegerType(type.type) && type.enumType == kInvalidIrEnumId;
    };
    const auto projectedResult = [&](bool readOnly)
    {
        return result.type == ValueType::Reference && result.referenceType == instruction.referenceType &&
               reference(result.referenceType).target == container.value &&
               (!readOnly || reference(result.referenceType).readOnly);
    };
    switch (instruction.opcode)
    {
    case Op::MakeContainer:
        if (result != owner || (!isMapContainerKind(container.kind) && instruction.argumentCount != 0) ||
            instruction.argumentCount % 2U != 0)
        {
            return "container constructor has invalid result or arity";
        }
        for (std::uint32_t i = 0; i < instruction.argumentCount; ++i)
        {
            if (poll())
            {
                return "container validation was cancelled";
            }
            if (metadata(argument(instruction.argumentOffset + i)) != (i % 2U == 0 ? container.key : container.value))
            {
                return "container constructor argument metadata differs";
            }
        }
        return nullptr;
    case Op::ContainerCall:
    {
        if (!isValidContainerOperation(instruction.unsignedImmediate))
        {
            return "container operation discriminant is invalid";
        }
        const auto shape =
            containerCallShape(container.kind, static_cast<ContainerOperation>(instruction.unsignedImmediate));
        if (!shape.valid || !receiver(shape.mutates) || instruction.argumentCount != shape.count)
        {
            return "container call family, receiver or arity differs";
        }
        for (std::uint32_t i = 0; i < shape.count; ++i)
        {
            const auto type = metadata(argument(instruction.argumentOffset + i));
            bool valid = false;
            switch (shape.arguments[i])
            {
            case ContainerArgument::Key:
                valid = type == (isMapContainerKind(container.kind) ? container.key : container.value);
                break;
            case ContainerArgument::Element:
                valid = type == container.value;
                break;
            case ContainerArgument::Index:
                valid = index(type);
                break;
            case ContainerArgument::Output:
                valid = type.type == ValueType::Reference && !reference(type.referenceType).readOnly &&
                        reference(type.referenceType).target == container.value;
                break;
            default:
                break;
            }
            if (!valid)
            {
                return "container call argument metadata differs";
            }
        }
        bool valid = false;
        switch (shape.result)
        {
        case ContainerResult::Void:
            valid = instruction.result == kInvalidIrRegister;
            break;
        case ContainerResult::Bool:
            valid = result == IrTypeMetadata{.type = ValueType::Bool};
            break;
        case ContainerResult::Length:
            valid = result == IrTypeMetadata{.type = ValueType::U64};
            break;
        case ContainerResult::Element:
            valid = result == container.value;
            break;
        case ContainerResult::Array:
            valid = result.type == ValueType::DynamicArray && array(result.arrayType).dynamic &&
                    array(result.arrayType).element == container.value;
            break;
        }
        return valid ? nullptr : "container call result metadata differs";
    }
    case Op::ReferenceContainerElement:
    {
        if (first.type != ValueType::Reference || reference(first.referenceType).target != owner ||
            !projectedResult(reference(first.referenceType).readOnly) || instruction.immediate < 0 ||
            instruction.immediate > static_cast<std::int64_t>(ContainerProjection::MappedOwner))
        {
            return "container projection requires an exact owner and element reference";
        }
        const auto projection = static_cast<ContainerProjection>(instruction.immediate);
        if (projection == ContainerProjection::MappedOwner)
        {
            return isMapContainerKind(container.kind) && !isMultiContainerKind(container.kind) &&
                           metadata(instruction.second) == container.key && instruction.third == kInvalidIrRegister
                       ? nullptr
                       : "mapped-owner projection requires a unique map and its exact key";
        }
        const bool ends = container.kind == ContainerKind::List || container.kind == ContainerKind::Deque;
        const bool valid =
            projection == ContainerProjection::Matrix
                ? container.kind == ContainerKind::Matrix && index(metadata(instruction.second)) &&
                      index(metadata(instruction.third))
                : ends && instruction.third == kInvalidIrRegister &&
                      (projection == ContainerProjection::Index ? index(metadata(instruction.second))
                                                                : instruction.second == kInvalidIrRegister);
        return valid ? nullptr : "container projection family or coordinates differ";
    }
    case Op::ContainerCursorBegin:
    {
        if (result != cursor || !receiver(false) || container.kind == ContainerKind::Queue ||
            instruction.immediate < 0 ||
            instruction.immediate > static_cast<std::int64_t>(ContainerIterationMode::MutableBorrow))
        {
            return "container cursor creation metadata or mode differs";
        }
        const auto mode = static_cast<ContainerIterationMode>(instruction.immediate);
        if ((isMapContainerKind(container.kind) && mode != ContainerIterationMode::Snapshot) ||
            (isSetContainerKind(container.kind) && mode == ContainerIterationMode::MutableBorrow) ||
            (mode != ContainerIterationMode::Snapshot && first.type != ValueType::Reference) ||
            (mode == ContainerIterationMode::MutableBorrow && !receiver(true)))
        {
            return "container family does not permit the requested iteration borrow";
        }
        return nullptr;
    }
    case Op::ContainerCursorNext:
        return first == cursor && result == IrTypeMetadata{.type = ValueType::Bool}
                   ? nullptr
                   : "container cursor next metadata differs";
    case Op::ContainerCursorRead:
        if (first != cursor || instruction.immediate < 0 || instruction.immediate > 1 ||
            (instruction.immediate == 1 && !isMapContainerKind(container.kind)))
        {
            return "container cursor read selector or metadata differs";
        }
        return result == (isMapContainerKind(container.kind) && instruction.immediate == 0 ? container.key
                                                                                           : container.value)
                   ? nullptr
                   : "container cursor read result differs";
    case Op::ContainerCursorReference:
        return first == cursor && instruction.immediate == 0 && !isMapContainerKind(container.kind) &&
                       container.kind != ContainerKind::Queue && projectedResult(isSetContainerKind(container.kind))
                   ? nullptr
                   : "container cursor reference is not permitted";
    case Op::ContainerCursorEnd:
        return first == cursor && instruction.result == kInvalidIrRegister ? nullptr
                                                                           : "container cursor end metadata differs";
    default:
        return "instruction is not a container operation";
    }
}
}
