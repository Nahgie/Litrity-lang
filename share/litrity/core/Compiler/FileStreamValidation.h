#pragma once

#include "Compiler/ClosedTextValidation.h"

namespace litrity::detail
{
[[nodiscard]] inline std::optional<ClosedTextDescriptor> fileStreamDescriptor(runtime::LibraryOperation operation)
{
    using runtime::LibraryOperation;
    const ClosedTextType stream{.type = ValueType::Struct, .structure = runtime::LibraryStructKind::FileStream};
    const ClosedTextType position{.type = ValueType::U64};
    const auto ref = [](ClosedTextType type, bool readOnly = false)
    {
        type.reference = true;
        type.readOnly = readOnly;
        return type;
    };
    ClosedTextDescriptor descriptor{.result = {.type = ValueType::Bool}};
    switch (operation)
    {
    case LibraryOperation::FileClosedStream:
        descriptor.result = stream;
        break;
    case LibraryOperation::FileStreamOpen:
        descriptor.count = 3;
        descriptor.arguments = {
            ClosedTextType{.type = ValueType::String},
            ClosedTextType{.type = ValueType::U32, .enumeration = runtime::LibraryEnumKind::FileOpenMode},
            ref(stream)};
        break;
    case LibraryOperation::FileCreateNew:
        descriptor.count = 2;
        descriptor.arguments = {ClosedTextType{.type = ValueType::String}, ref(stream)};
        break;
    case LibraryOperation::FileStreamRead:
        descriptor.count = 3;
        descriptor.arguments = {
            ref(stream),
            position,
            ClosedTextType{.type = ValueType::DynamicArray, .element = ValueType::U8, .reference = true}};
        break;
    case LibraryOperation::FileStreamWrite:
        descriptor.count = 2;
        descriptor.arguments = {
            ref(stream),
            ClosedTextType{
                .type = ValueType::DynamicArray, .element = ValueType::U8, .reference = true, .readOnly = true}};
        break;
    case LibraryOperation::FileStreamSeek:
        descriptor.count = 2;
        descriptor.arguments = {ref(stream), position};
        break;
    case LibraryOperation::FileStreamReadLine:
    case LibraryOperation::FileStreamReadToken:
        descriptor.count = 2;
        descriptor.arguments = {ref(stream), ClosedTextType{.type = ValueType::String, .reference = true}};
        break;
    case LibraryOperation::FileStreamWriteText:
        descriptor.count = 2;
        descriptor.arguments = {ref(stream), ClosedTextType{.type = ValueType::String}};
        break;
    case LibraryOperation::FileStreamReadChar:
        descriptor.count = 2;
        descriptor.arguments = {ref(stream), ClosedTextType{.type = ValueType::Char, .reference = true}};
        break;
    case LibraryOperation::FileStreamSeekRelative:
    case LibraryOperation::FileStreamSeekEnd:
        descriptor.count = 2;
        descriptor.arguments = {ref(stream), ClosedTextType{.type = ValueType::I64}};
        break;
    case LibraryOperation::FileStreamTell:
    case LibraryOperation::FileStreamSize:
        descriptor.count = 2;
        descriptor.arguments = {ref(stream, true), ref(position)};
        break;
    case LibraryOperation::FileStreamIsOpen:
        descriptor.count = 1;
        descriptor.arguments = {ref(stream, true)};
        break;
    case LibraryOperation::FileStreamLastReadStatus:
        descriptor.result = {.type = ValueType::U32, .enumeration = runtime::LibraryEnumKind::FileReadStatus};
        descriptor.count = 1;
        descriptor.arguments = {ref(stream, true)};
        break;
    case LibraryOperation::FileStreamFlush:
    case LibraryOperation::FileStreamClose:
    case LibraryOperation::FileStreamTemporary:
        descriptor.count = 1;
        descriptor.arguments = {ref(stream)};
        break;
    case LibraryOperation::FileRemove:
        descriptor.count = 1;
        descriptor.arguments = {ClosedTextType{.type = ValueType::String}};
        break;
    case LibraryOperation::FileRename:
        descriptor.count = 2;
        descriptor.arguments = {ClosedTextType{.type = ValueType::String}, ClosedTextType{.type = ValueType::String}};
        break;
    default:
        return std::nullopt;
    }
    return descriptor;
}

template <class Argument, class Reference, class Array, class StructKind, class EnumKind>
[[nodiscard]] bool fileStreamSignatureMatches(runtime::LibraryOperation operation,
                                              std::uint32_t count,
                                              const IrTypeMetadata& result,
                                              Argument argument,
                                              Reference reference,
                                              Array array,
                                              StructKind structKind,
                                              EnumKind enumKind)
{
    const auto descriptor = fileStreamDescriptor(operation);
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
