#pragma once

#include "Interop/HostSignature.h"

#include <cstdint>
#include <charconv>

namespace litrity::interop
{
// Allocation-free comparison with an already canonical nominal spelling.
inline bool hostNominalMatches(std::string_view token,
                               std::string_view provider,
                               std::string_view module,
                               std::string_view name) noexcept
{
    const auto consume = [&](std::string_view part)
    {
        if (!token.starts_with(part))
        {
            return false;
        }
        token.remove_prefix(part.size());
        return true;
    };
    const auto number = [&](std::size_t value)
    {
        char buffer[24];
        const auto converted = std::to_chars(buffer, buffer + sizeof(buffer), value);
        return converted.ec == std::errc{} && consume({buffer, converted.ptr});
    };
    std::size_t components = 1;
    for (const auto character : module)
    {
        if (character == '.')
        {
            ++components;
        }
    }
    if (!consume("nom_p") || !number(provider.size()) || !consume("_") || !consume(provider) || !consume("_m") ||
        !number(components))
    {
        return false;
    }
    for (;;)
    {
        const auto dot = module.find('.');
        const auto component = module.substr(0, dot);
        if (!consume("_n") || !number(component.size()) || !consume("_") || !consume(component))
        {
            return false;
        }
        if (dot == std::string_view::npos)
        {
            break;
        }
        module.remove_prefix(dot + 1);
    }
    return consume("_n") && number(name.size()) && consume("_") && consume(name) && token.empty();
}

inline bool hostTypeHasNoIds(const IrTypeMetadata& type) noexcept
{
    return type.enumType == kInvalidIrEnumId && type.structType == kInvalidIrStructId &&
           type.arrayType == kInvalidIrArrayId && type.containerType == kInvalidIrContainerId &&
           type.referenceType == kInvalidIrReferenceId;
}

// Private verifier adapter: both Typed IR and bytecode expose the same checked
// type-table view. No foreign code executes; recursion is bounded by the parser.
template <class Types, class NominalLookup>
bool hostTypeMatches(const ParsedHostSignature& signature,
                     HostTypeId id,
                     const IrTypeMetadata& type,
                     const Types& types,
                     const NominalLookup& nominal,
                     std::uint32_t depth = 0)
{
    if (depth > 128 || id >= signature.types.size())
    {
        return false;
    }
    const auto& node = signature.types[id];
    switch (node.kind)
    {
    case HostTypeKind::Scalar:
        return type.type == node.scalar && hostTypeHasNoIds(type);
    case HostTypeKind::Nominal:
        if (node.end < node.begin || node.end > signature.text.size())
        {
            return false;
        }
        return nominal(std::string_view(signature.text).substr(node.begin, node.end - node.begin), type);
    case HostTypeKind::FixedArray:
    case HostTypeKind::DynamicArray:
    {
        const bool dynamic = node.kind == HostTypeKind::DynamicArray;
        auto rest = type;
        rest.arrayType = kInvalidIrArrayId;
        if (type.type != (dynamic ? ValueType::DynamicArray : ValueType::FixedArray) || !hostTypeHasNoIds(rest) ||
            type.arrayType >= types.arrayTypeCount())
        {
            return false;
        }
        const auto& array = types.arrayType(type.arrayType);
        return array.dynamic == dynamic && array.length == node.length &&
               hostTypeMatches(signature, node.first, array.element, types, nominal, depth + 1);
    }
    case HostTypeKind::Map:
    {
        auto rest = type;
        rest.containerType = kInvalidIrContainerId;
        if (type.type != ValueType::Container || !hostTypeHasNoIds(rest) ||
            type.containerType >= types.containerTypeCount())
        {
            return false;
        }
        const auto& map = types.containerType(type.containerType);
        return map.kind == ContainerKind::FlatMap &&
               hostTypeMatches(signature, node.first, map.key, types, nominal, depth + 1) &&
               hostTypeMatches(signature, node.second, map.value, types, nominal, depth + 1);
    }
    }
    return false;
}

template <class Types, class NominalLookup>
bool hostBindingMatches(const ParsedHostSignature& signature,
                        const IrHostBinding& binding,
                        const Types& types,
                        const NominalLookup& nominal)
{
    if (signature.arguments.size() != binding.parameters.size() ||
        !hostTypeMatches(signature, signature.result, binding.result, types, nominal))
    {
        return false;
    }
    for (std::size_t index = 0; index < signature.arguments.size(); ++index)
    {
        const auto& argument = signature.arguments[index];
        auto type = binding.parameters[index];
        if (argument.mode != HostArgumentMode::Value)
        {
            auto rest = type;
            rest.referenceType = kInvalidIrReferenceId;
            if (type.type != ValueType::Reference || !hostTypeHasNoIds(rest) ||
                type.referenceType >= types.referenceTypeCount())
            {
                return false;
            }
            const auto& reference = types.referenceType(type.referenceType);
            if (reference.readOnly != (argument.mode == HostArgumentMode::ConstReference))
            {
                return false;
            }
            type = reference.target;
        }
        if (!hostTypeMatches(signature, argument.type, type, types, nominal))
        {
            return false;
        }
    }
    return true;
}
}
