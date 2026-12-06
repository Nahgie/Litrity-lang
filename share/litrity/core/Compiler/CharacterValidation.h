#pragma once

#include "Compiler/ClosedTextValidation.h"
#include "Runtime/CharacterFunctions.h"

namespace litrity::detail
{
[[nodiscard]] inline std::optional<ClosedTextDescriptor> characterDescriptor(runtime::LibraryOperation operation)
{
    const auto* signature = runtime::librarySignature(static_cast<std::uint32_t>(operation));
    if (!signature || signature->arguments != runtime::LibraryArguments::Character)
    {
        return std::nullopt;
    }
    ClosedTextDescriptor descriptor;
    descriptor.result = {.type = runtime::characterMapping(operation) ? ValueType::Char : ValueType::Bool};
    descriptor.arguments = {ClosedTextType{.type = ValueType::Char}};
    descriptor.count = 1;
    return descriptor;
}

template <class Argument, class Reference, class Array, class StructKind, class EnumKind>
[[nodiscard]] bool characterSignatureMatches(runtime::LibraryOperation operation,
                                             std::uint32_t count,
                                             const IrTypeMetadata& result,
                                             Argument argument,
                                             Reference reference,
                                             Array array,
                                             StructKind structKind,
                                             EnumKind enumKind)
{
    const auto descriptor = characterDescriptor(operation);
    return descriptor && count == 1 &&
           closedTextTypeMatches(result, descriptor->result, reference, array, structKind, enumKind) &&
           closedTextTypeMatches(argument(0), descriptor->arguments[0], reference, array, structKind, enumKind);
}
}
