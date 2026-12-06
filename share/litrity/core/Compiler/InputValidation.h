#pragma once

#include "Compiler/ClosedTextValidation.h"

namespace litrity::detail
{
[[nodiscard]] inline std::optional<ClosedTextDescriptor> inputDescriptor(runtime::LibraryOperation operation)
{
    using runtime::LibraryOperation;
    const ClosedTextType input{.type = ValueType::Struct, .structure = runtime::LibraryStructKind::IoInput};
    auto mutableInput = input;
    mutableInput.reference = true;
    ClosedTextDescriptor descriptor{.result = {.type = ValueType::Bool}, .arguments = {mutableInput}};
    switch (operation)
    {
    case LibraryOperation::IoStandardInput:
        descriptor.result = input;
        break;
    case LibraryOperation::FileInput:
        descriptor.result = input;
        descriptor.arguments[0] = {.type = ValueType::Struct,
                                   .structure = runtime::LibraryStructKind::FileStream,
                                   .reference = true,
                                   .readOnly = true};
        descriptor.count = 1;
        break;
    case LibraryOperation::IoPushByte:
        descriptor.result = {.type = ValueType::Void};
        descriptor.arguments[1] = {.type = ValueType::U8};
        descriptor.count = 2;
        break;
    case LibraryOperation::IoInputReadByte:
        descriptor.arguments[1] = {.type = ValueType::U8, .reference = true};
        descriptor.count = 2;
        break;
    case LibraryOperation::IoInputReadChar:
        descriptor.arguments[1] = {.type = ValueType::Char, .reference = true};
        descriptor.count = 2;
        break;
    case LibraryOperation::IoInputReadChunk:
        descriptor.arguments[1] = {.type = ValueType::U64};
        descriptor.arguments[2] = {.type = ValueType::DynamicArray, .element = ValueType::U8, .reference = true};
        descriptor.count = 3;
        break;
    case LibraryOperation::IoInputReadLine:
    case LibraryOperation::IoInputReadToken:
        descriptor.arguments[1] = {.type = ValueType::String, .reference = true};
        descriptor.count = 2;
        break;
    default:
        return std::nullopt;
    }
    return descriptor;
}
}
