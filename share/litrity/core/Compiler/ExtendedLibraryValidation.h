#pragma once

#include "Compiler/ScanValidation.h"
#include "Compiler/CharacterDescriptorValidation.h"
#include "Compiler/CollationValidation.h"
#include "Compiler/TimeZoneValidation.h"
#include "Compiler/FileBufferValidation.h"
#include "Compiler/InputValidation.h"
#include "Compiler/StreamResultValidation.h"
#include "Compiler/TextFormatValidation.h"
#include "Compiler/Utf8PrefixValidation.h"

namespace litrity::detail
{
[[nodiscard]] inline std::optional<ClosedTextDescriptor> extendedLibraryDescriptor(runtime::LibraryOperation operation)
{
    const auto* signature = runtime::librarySignature(static_cast<std::uint32_t>(operation));
    if (!signature)
    {
        return std::nullopt;
    }
    switch (signature->arguments)
    {
    case runtime::LibraryArguments::Utf8Prefix:
        return utf8PrefixDescriptor(operation);
    case runtime::LibraryArguments::CharacterDescriptor:
        return extendedCharacterDescriptor(operation);
    case runtime::LibraryArguments::TextFormat:
        return textFormatDescriptor(operation);
    case runtime::LibraryArguments::Scan:
        return scanDescriptor(operation);
    case runtime::LibraryArguments::Input:
        return inputDescriptor(operation);
    case runtime::LibraryArguments::StreamResult:
        return streamResultDescriptor(operation);
    case runtime::LibraryArguments::Collation:
        return collationDescriptor(operation);
    case runtime::LibraryArguments::TimeZone:
        return timeZoneDescriptor(operation);
    case runtime::LibraryArguments::FileBuffer:
        return fileBufferDescriptor(operation);
    default:
        return std::nullopt;
    }
}

template <class Argument, class Reference, class Array, class StructKind, class EnumKind>
[[nodiscard]] bool extendedLibrarySignatureMatches(runtime::LibraryOperation operation,
                                                   std::uint32_t count,
                                                   const IrTypeMetadata& result,
                                                   Argument argument,
                                                   Reference reference,
                                                   Array array,
                                                   StructKind structKind,
                                                   EnumKind enumKind)
{
    auto descriptor = extendedLibraryDescriptor(operation);
    if (!descriptor || descriptor->count != count ||
        !closedTextTypeMatches(result, descriptor->result, reference, array, structKind, enumKind))
    {
        return false;
    }
    // Both verifiers accept a compact zero-padding width for this one internal call shape.
    // The source-level text.formatInteger overload still requires its declared const ref NumberStyle.
    if (operation == runtime::LibraryOperation::TextFormatIntegerStyle &&
        argument(2) == IrTypeMetadata{.type = ValueType::U64})
    {
        descriptor->arguments[2] = {.type = ValueType::U64};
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
