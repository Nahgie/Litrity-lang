#include "Cpp/LibraryNominals.h"
#include "Cpp/CppExports.h"
#include "Cpp/LibraryBuiltinNames.h"

#include <algorithm>
#include <charconv>
#include <span>
#include <stdexcept>

namespace litrity::cpp_detail
{
namespace
{
template <typename Output> void number(Output& output, std::uint64_t value)
{
    char buffer[32];
    const auto result = std::to_chars(std::begin(buffer), std::end(buffer), value);
    output.append(std::string_view(buffer, result.ptr));
}

template <typename Output> void hexadecimal(Output& output, std::string_view value)
{
    constexpr char kDigits[] = "0123456789abcdef";
    for (const std::uint8_t byte : value)
    {
        output += kDigits[byte >> 4];
        output += kDigits[byte & 15];
    }
}

LibraryType nominalType(const TypedProgram& program, IrTypeMetadata type) noexcept
{
    const bool array = type.type == ValueType::DynamicArray;
    if (array)
    {
        if (type != IrTypeMetadata{.type = ValueType::DynamicArray, .arrayType = type.arrayType} ||
            type.arrayType >= program.arrayTypeCount() || !program.arrayType(type.arrayType).dynamic)
        {
            return {};
        }
        type = program.arrayType(type.arrayType).element;
    }
    if (type.enumType >= program.enumTypeCount() ||
        type != IrTypeMetadata{.type = type.type, .enumType = type.enumType})
    {
        return {};
    }
    const auto underlying = program.enumType(type.enumType).underlyingType;
    if (type.type != underlying || !isIntegerType(underlying))
    {
        return {};
    }
    const auto scalar = libraryType(program, {.type = underlying});
    return {.name = scalar.name,
            .elementName = scalar.name,
            .element = underlying,
            .array = array,
            .enumeration = type.enumType};
}

std::string_view nextMember(std::string_view& members)
{
    const auto end = members.find('\0');
    if (end == std::string_view::npos || end == 0)
    {
        throw std::logic_error("C++ enum member identity is incomplete");
    }
    const auto result = members.substr(0, end);
    members.remove_prefix(end + 1);
    return result;
}

void memberName(LibraryText& output, std::string_view member)
{
    // Reserve the entire escape prefix so ordinary source identifiers cannot
    // collide with escaped C++ keywords or implementation-reserved spellings.
    if (isCppExportName(member) && !member.starts_with("litrityEncoded"))
    {
        output.append(member);
    }
    else
    {
        output.append("litrityEncoded");
        hexadecimal(output, member);
    }
}

constexpr std::string_view kContractHelper = R"CPP(
#pragma once
#include <cstddef>
namespace litrity_nominals::detail
{
template <std::size_t A, std::size_t B>
[[nodiscard]] consteval bool sameContract(const char (&first)[A], const char (&second)[B]) noexcept
{
    if constexpr (A != B)
    {
        return false;
    }
    else
    {
        for (std::size_t index = 0; index < A; ++index)
        {
            if (first[index] != second[index])
            {
                return false;
            }
        }
        return true;
    }
}
}

)CPP";
}

LibraryNominals::Entry::Entry(IrEnumId id, bool array, std::pmr::memory_resource* resource)
    : id(id)
    , array(array)
    , qualifiedName(resource)
    , arrayName(resource)
    , contract(resource)
{
}

LibraryNominals::LibraryNominals(std::pmr::memory_resource* resource)
    : requests_(resource)
    , entries_(resource)
{
}

LibraryType LibraryNominals::selectNominal(const TypedProgram& program, IrTypeMetadata metadata)
{
    const auto result = nominalType(program, metadata);
    if (result.enumeration != kInvalidIrEnumId)
    {
        // Repeated signatures commonly use one domain for result and inputs.
        // Coalesce adjacent requests before sorting so that case needs one cell,
        // independent of the number of arguments/functions using the domain.
        if (!requests_.empty() && requests_.back().id == result.enumeration)
        {
            requests_.back().array |= result.array;
        }
        else
        {
            requests_.push_back({result.enumeration, result.array});
        }
    }
    return result;
}

void LibraryNominals::requireMutableArray(IrEnumId id)
{
    requests_.push_back({id, true, true});
}

void LibraryNominals::finalize(const TypedProgram& program, const PublicInterface& interface)
{
    if (requests_.empty())
    {
        return;
    }
    std::ranges::sort(requests_, {}, &Request::id);
    std::size_t count = 0;
    for (std::size_t index = 0; index < requests_.size(); ++index)
    {
        if (count != 0 && requests_[count - 1].id == requests_[index].id)
        {
            requests_[count - 1].array |= requests_[index].array;
            requests_[count - 1].mutableArray |= requests_[index].mutableArray;
        }
        else
        {
            if (count != index)
            {
                requests_[count] = requests_[index];
            }
            ++count;
        }
    }
    entries_.reserve(count);
    for (const auto request : std::span(requests_).first(count))
    {
        entries_.emplace_back(request.id, request.array, entries_.get_allocator().resource());
        entries_.back().mutableArray = request.mutableArray;
    }
    requests_.clear();
    // A single traversal of the interface supplies selected identities; no
    // per-signature name formatting or per-nominal node allocation is needed.
    for (const auto& identity : interface.nominalTypes)
    {
        if (identity.kind == PublicNominalKind::Struct)
        {
            continue;
        }
        const auto found = std::ranges::lower_bound(entries_, identity.typeId, {}, &Entry::id);
        if (found != entries_.end() && found->id == identity.typeId)
        {
            if (found->identity != nullptr || !identity.hasMemberNames)
            {
                throw std::logic_error("C++ enum source identity is ambiguous or incomplete");
            }
            found->identity = &identity;
        }
    }
    for (auto& entry : entries_)
    {
        const auto& enumeration = program.enumType(entry.id);
        constexpr std::string_view kNamespace = "::litrity_nominals::";
        entry.qualifiedName = kNamespace;
        entry.qualifiedName += "Enum_";
        if (enumeration.libraryKind != runtime::LibraryEnumKind::None)
        {
            // Uppercase L cannot occur in the hexadecimal ordinary identity.
            entry.qualifiedName += "Library_";
            number(entry.qualifiedName, static_cast<std::uint32_t>(enumeration.libraryKind));
            entry.memberNames = libraryEnumMemberNames(enumeration.libraryKind);
        }
        else
        {
            if (!entry.identity)
            {
                throw std::logic_error("selected C++ enum has no public source identity");
            }
            const auto& identity = *entry.identity;
            hexadecimal(entry.qualifiedName, identity.provider);
            entry.qualifiedName += '_';
            hexadecimal(entry.qualifiedName, identity.module);
            entry.qualifiedName += '_';
            hexadecimal(entry.qualifiedName, identity.name);
            entry.memberNames = identity.memberNames;
        }
        // Entries were reserved before construction and are never relocated or
        // mutated after this phase. The short name borrows the same final bytes.
        entry.name = std::string_view(entry.qualifiedName).substr(kNamespace.size());
        if (entry.array)
        {
            entry.arrayName = "Array_";
            entry.arrayName.append(std::string_view(entry.name).substr(5));
        }
        entry.contract = enumeration.isFlags ? "flags;" : "enum;";
        number(entry.contract, static_cast<std::uint32_t>(enumeration.underlyingType));
        entry.contract += ';';
        number(entry.contract, enumeration.knownBits);
        entry.contract += ';';
        std::string_view members(entry.memberNames);
        for (std::uint32_t index = 0; index < enumeration.valueCount; ++index)
        {
            const auto name = nextMember(members);
            entry.contract.append(name);
            entry.contract += '=';
            number(entry.contract, program.enumValue(enumeration.valueOffset + index));
            entry.contract += ';';
        }
        if (!members.empty())
        {
            throw std::logic_error("C++ enum member/value count mismatch");
        }
    }
}

LibraryType LibraryNominals::nominal(const TypedProgram& program, IrTypeMetadata metadata) const noexcept
{
    auto result = nominalType(program, metadata);
    const auto found = std::ranges::lower_bound(entries_, result.enumeration, {}, &Entry::id);
    if (found == entries_.end() || found->id != result.enumeration)
    {
        return {};
    }
    if (result.array)
    {
        result.name = found->arrayName;
        result.elementName = found->qualifiedName;
    }
    else
    {
        result.name = found->qualifiedName;
    }
    return result;
}

bool LibraryNominals::empty() const noexcept
{
    return entries_.empty();
}

bool LibraryNominals::hasArrays() const noexcept
{
    return std::ranges::any_of(entries_, &Entry::array);
}

std::string_view LibraryNominals::memberNames(IrEnumId id) const
{
    const auto found = std::ranges::lower_bound(entries_, id, {}, &Entry::id);
    if (found == entries_.end() || found->id != id)
    {
        throw std::logic_error("unknown selected public enum");
    }

    return found->memberNames;
}

void LibraryNominals::emitHeader(const TypedProgram& program,
                                 std::pmr::string& header,
                                 const std::pmr::string& source,
                                 std::pmr::vector<LibraryPublicHeader>& publicHeaders,
                                 std::size_t& additionalBytes) const
{
    if (empty())
    {
        return;
    }
    publicHeaders.emplace_back(header.get_allocator().resource());
    publicHeaders.back().path = "litrity-public/nominal-contract.h";
    LibraryText(publicHeaders.back().content, source, header.size() + additionalBytes).append(kContractHelper);
    additionalBytes += publicHeaders.back().content.size();
    LibraryText(header, source, additionalBytes).append("#include <litrity-public/nominal-contract.h>\n");
    for (const auto& entry : entries_)
    {
        const auto& enumeration = program.enumType(entry.id);
        const auto scalar = libraryType(program, {.type = enumeration.underlyingType});
        publicHeaders.emplace_back(header.get_allocator().resource());
        auto& declaration = publicHeaders.back();
        declaration.path = libraryPublicHeaderPath(entry.name, header.get_allocator().resource());
        LibraryText item(declaration.content, source, header.size() + additionalBytes);
        item.append("#pragma once\n#include <cstdint>\nnamespace litrity_nominals\n{\n// ");
        if (entry.identity)
        {
            item.append(entry.identity->provider).append(" / ").append(entry.identity->module).append("::");
            item.append(entry.identity->name);
        }
        else
        {
            item.append("compiler-owned library enum ").append(runtime::libraryEnumToken(enumeration.libraryKind));
        }
        item.append("\nenum class ").append(entry.name).append(" : ");
        item.append(scalar.name).append("\n{\n");
        std::string_view members(entry.memberNames);
        for (std::uint32_t index = 0; index < enumeration.valueCount; ++index)
        {
            item.append("    ");
            memberName(item, nextMember(members));
            item.append(" = static_cast<").append(scalar.name).append(">(");
            number(item, program.enumValue(enumeration.valueOffset + index));
            item.append("ULL),\n");
        }
        item.append("};\nnamespace detail\n{\ninline constexpr char contract_").append(entry.name);
        item.append("[] =\n    \"").append(entry.contract).append("\";\n}\n}\n");
        additionalBytes += declaration.content.size();
        LibraryText check(header, source, additionalBytes);
        check.append("#include <").append(declaration.path).append(">\nstatic_assert(\n");
        check.append("    ::litrity_nominals::detail::sameContract(\n        ::litrity_nominals::detail::contract_");
        check.append(entry.name).append(",\n        \"").append(entry.contract);
        check.append("\"),\n    \"incompatible generated Litrity nominal contracts\");\n\n");
    }
}

void LibraryNominals::emitDefinitions(const TypedProgram& program,
                                      std::pmr::string& header,
                                      std::pmr::string& source) const
{
    LibraryText item(source, header);
    for (const auto& entry : entries_)
    {
        const auto& enumeration = program.enumType(entry.id);
        const auto scalar = libraryType(program, {.type = enumeration.underlyingType});
        item.append("namespace\n{\n[[nodiscard]] constexpr bool validEnum");
        number(item, entry.id);
        item.append("(").append(scalar.name).append(" value) noexcept\n{\n");
        if (enumeration.isFlags)
        {
            item.append("    return (static_cast<::std::uint64_t>(value) & ~::std::uint64_t{");
            number(item, enumeration.knownBits);
            item.append("ULL}) == 0;\n");
        }
        else
        {
            item.append("    switch (value)\n    {\n");
            for (std::uint32_t index = 0; index < enumeration.valueCount; ++index)
            {
                item.append("    case static_cast<").append(scalar.name).append(">(");
                number(item, program.enumValue(enumeration.valueOffset + index));
                item.append("ULL):\n");
            }
            if (enumeration.valueCount != 0)
            {
                item.append("        return true;\n");
            }
            item.append("    default:\n        return false;\n    }\n");
        }
        item.append("}\n}\n\n");
        if (entry.array)
        {
            emitLibraryArrayType(header,
                                 source,
                                 {.name = entry.arrayName,
                                  .elementName = entry.qualifiedName,
                                  .element = enumeration.underlyingType,
                                  .array = true,
                                  .enumeration = entry.id},
                                 entry.mutableArray);
        }
    }
}

}
