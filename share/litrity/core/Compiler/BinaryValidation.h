#pragma once

#include "Compiler/ClosedTextValidation.h"
#include "Runtime/StandardLibrary/Binary.h"

namespace litrity::detail
{
[[nodiscard]] inline std::optional<ClosedTextDescriptor> binaryDescriptor(runtime::LibraryOperation operation)
{
    using runtime::stdlib::BinaryAction;
    const auto action = runtime::stdlib::binaryAction(operation);
    if (action == BinaryAction::Invalid)
    {
        return {};
    }
    constexpr std::array types{ValueType::I8,
                               ValueType::I16,
                               ValueType::I32,
                               ValueType::I64,
                               ValueType::U8,
                               ValueType::U16,
                               ValueType::U32,
                               ValueType::U64,
                               ValueType::F32,
                               ValueType::F64};
    const auto type = types[runtime::stdlib::binaryTypeIndex(operation)];
    const ClosedTextType bytes{.type = ValueType::DynamicArray,
                               .element = ValueType::U8,
                               .reference = true,
                               .readOnly = action == BinaryAction::Read};
    const ClosedTextType order{.type = ValueType::U32, .enumeration = runtime::LibraryEnumKind::BinaryOrder};
    ClosedTextDescriptor descriptor;
    if (action == BinaryAction::Append)
    {
        descriptor.result.type = ValueType::U64;
        descriptor.arguments = {bytes, ClosedTextType{.type = type}, order};
        descriptor.count = 3;
    }
    else
    {
        descriptor.result.type = ValueType::Bool;
        descriptor.arguments = {bytes,
                                ClosedTextType{.type = ValueType::U64},
                                order,
                                ClosedTextType{.type = type, .reference = action == BinaryAction::Read}};
        descriptor.count = 4;
    }
    return descriptor;
}

template <class Argument, class Reference, class Array, class StructKind, class EnumKind>
[[nodiscard]] bool binarySignatureMatches(runtime::LibraryOperation operation,
                                          std::uint32_t count,
                                          const IrTypeMetadata& result,
                                          Argument argument,
                                          Reference reference,
                                          Array array,
                                          StructKind structKind,
                                          EnumKind enumKind)
{
    const auto descriptor = binaryDescriptor(operation);
    if (!descriptor || descriptor->count != count ||
        !closedTextTypeMatches(result, descriptor->result, reference, array, structKind, enumKind))
    {
        return false;
    }
    for (std::uint32_t index = 0; index < count; ++index)
    {
        if (!closedTextTypeMatches(
                argument(index), descriptor->arguments[index], reference, array, structKind, enumKind))
        {
            return false;
        }
    }
    return true;
}
}
