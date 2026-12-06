#pragma once

#include "Compiler/ClosedTextValidation.h"

namespace litrity::detail
{
[[nodiscard]] inline std::optional<ClosedTextDescriptor> fileBufferDescriptor(runtime::LibraryOperation operation)
{
    using runtime::LibraryOperation;
    ClosedTextDescriptor descriptor;
    const ClosedTextType stream{
        .type = ValueType::Struct, .structure = runtime::LibraryStructKind::FileStream, .reference = true};
    if (operation == LibraryOperation::FileTrySetBufferCapacity)
    {
        descriptor.result = {.type = ValueType::Bool};
        descriptor.arguments = {stream, {.type = ValueType::U64}};
        descriptor.count = 2;
    }
    else if (operation == LibraryOperation::FileBufferCapacity)
    {
        descriptor.result = {.type = ValueType::U64};
        descriptor.arguments[0] = stream;
        descriptor.arguments[0].readOnly = true;
        descriptor.count = 1;
    }
    else
    {
        return std::nullopt;
    }
    return descriptor;
}

template <class Argument, class Reference, class Array, class StructKind, class EnumKind>
[[nodiscard]] bool fileBufferSignatureMatches(runtime::LibraryOperation operation,
                                              std::uint32_t count,
                                              const IrTypeMetadata& result,
                                              Argument argument,
                                              Reference reference,
                                              Array array,
                                              StructKind structKind,
                                              EnumKind enumKind)
{
    const auto descriptor = fileBufferDescriptor(operation);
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
} // namespace litrity::detail
