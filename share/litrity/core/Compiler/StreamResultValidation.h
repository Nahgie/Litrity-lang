#pragma once

#include "Compiler/ClosedTextValidation.h"

namespace litrity::detail
{
[[nodiscard]] inline std::optional<ClosedTextDescriptor> streamResultDescriptor(runtime::LibraryOperation operation)
{
    using runtime::LibraryOperation;
    const ClosedTextType stream{
        .type = ValueType::Struct, .structure = runtime::LibraryStructKind::FileStream, .reference = true};
    const ClosedTextType bytes{
        .type = ValueType::DynamicArray, .element = ValueType::U8, .reference = true, .readOnly = true};
    const ClosedTextType text{.type = ValueType::String};
    ClosedTextDescriptor descriptor{
        .result = {.type = ValueType::Struct, .structure = runtime::LibraryStructKind::IoWriteResult}};
    switch (operation)
    {
    case LibraryOperation::IoTryWriteBuffered:
        descriptor.arguments[0] = text;
        descriptor.count = 1;
        descriptor.result = {.type = ValueType::Bool};
        break;
    case LibraryOperation::IoTryFlush:
        descriptor.result = {.type = ValueType::Bool};
        break;
    case LibraryOperation::FileReadTextStatus:
        descriptor.result = {.type = ValueType::U32, .enumeration = runtime::LibraryEnumKind::FileLoadStatus};
        descriptor.count = 2;
        descriptor.arguments = {text, ClosedTextType{.type = ValueType::String, .reference = true}};
        break;
    case LibraryOperation::FileWriteChunkResult:
    case LibraryOperation::FileWriteTextResult:
        descriptor.count = 2;
        descriptor.arguments = {stream, operation == LibraryOperation::FileWriteChunkResult ? bytes : text};
        break;
    case LibraryOperation::IoWriteChunkResult:
    case LibraryOperation::IoWriteTextResult:
    case LibraryOperation::IoWriteErrorResult:
        descriptor.count = 1;
        descriptor.arguments[0] = operation == LibraryOperation::IoWriteChunkResult ? bytes : text;
        break;
    default:
        return std::nullopt;
    }
    return descriptor;
}

template <class Argument, class Reference, class Array, class StructKind, class EnumKind>
[[nodiscard]] bool streamResultSignatureMatches(runtime::LibraryOperation operation,
                                                std::uint32_t count,
                                                const IrTypeMetadata& result,
                                                Argument argument,
                                                Reference reference,
                                                Array array,
                                                StructKind structKind,
                                                EnumKind enumKind)
{
    const auto descriptor = streamResultDescriptor(operation);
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
