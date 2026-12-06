#include "Compiler/SemanticAnalyzer.h"
#include "Compiler/LibraryNominalCatalog.h"

#include <algorithm>
#include <array>
#include <type_traits>
#include <utility>

namespace litrity
{
namespace
{
enum class NominalScope : std::uint16_t
{
    None = 0,
    Ascii = 1 << 0,
    Binary = 1 << 1,
    Collation = 1 << 2,
    Complex = 1 << 3,
    Csv = 1 << 4,
    File = 1 << 5,
    Io = 1 << 6,
    Json = 1 << 7,
    Random = 1 << 8,
    Regex = 1 << 9,
    Text = 1 << 10,
    Time = 1 << 11,
    Unicode = 1 << 12,
};

constexpr NominalScope nominalScope(std::string_view name) noexcept
{
    switch (name.size())
    {
    case 2:
        return name == "io" ? NominalScope::Io : NominalScope::None;
    case 3:
        return name == "csv" ? NominalScope::Csv : NominalScope::None;
    case 4:
        if (name == "file")
        {
            return NominalScope::File;
        }
        if (name == "json")
        {
            return NominalScope::Json;
        }
        if (name == "text")
        {
            return NominalScope::Text;
        }
        return name == "time" ? NominalScope::Time : NominalScope::None;
    case 5:
        if (name == "ascii")
        {
            return NominalScope::Ascii;
        }
        return name == "regex" ? NominalScope::Regex : NominalScope::None;
    case 6:
        if (name == "binary")
        {
            return NominalScope::Binary;
        }
        return name == "random" ? NominalScope::Random : NominalScope::None;
    case 7:
        if (name == "complex")
        {
            return NominalScope::Complex;
        }
        return name == "unicode" ? NominalScope::Unicode : NominalScope::None;
    case 9:
        return name == "collation" ? NominalScope::Collation : NominalScope::None;
    default:
        return NominalScope::None;
    }
}

template <class Descriptor, std::size_t N> consteval auto declarationMasks(const Descriptor (&catalog)[N])
{
    std::array<std::uint16_t, N> masks{};
    for (std::size_t i = 0; i < N; ++i)
    {
        const auto scope = nominalScope(libraryNominalScope(catalog[i].name));
        masks[i] = std::to_underlying(scope);
        if (scope == NominalScope::Io)
        {
            masks[i] |= std::to_underlying(NominalScope::File);
        }
        if constexpr (std::is_same_v<Descriptor, LibraryEnumDescriptor>)
        {
            if (scope == NominalScope::Unicode)
            {
                masks[i] |= std::to_underlying(NominalScope::Ascii);
            }
        }
    }
    return masks;
}

constexpr auto kEnumMasks = declarationMasks(kLibraryEnums);
constexpr auto kStructMasks = declarationMasks(kLibraryStructs);
static_assert(!std::ranges::contains(kEnumMasks, 0) && !std::ranges::contains(kStructMasks, 0));
} // namespace

SemanticAnalyzer::LibraryScopeMask SemanticAnalyzer::usedLibraryScopes() const noexcept
{
    LibraryScopeMask scopes = 0;
    const auto include = [&](std::string_view name)
    {
        const auto updated = static_cast<LibraryScopeMask>(scopes | std::to_underlying(nominalScope(name)));
        if (updated == scopes)
        {
            return false;
        }
        scopes = updated;
        const auto selected = [scopes](LibraryScopeMask mask)
        {
            return (scopes & mask) != 0;
        };
        return std::ranges::all_of(kEnumMasks, selected) && std::ranges::all_of(kStructMasks, selected);
    };
    for (const TypeSyntax& type : ast_.types())
    {
        if (include(type.moduleAccess))
        {
            return scopes;
        }
    }
    for (const Expr& expression : ast_.expressions())
    {
        if (expression.kind == ExprKind::Name && include(expression.text))
        {
            break;
        }
        if (expression.kind == ExprKind::Call && expression.argumentCount >= 2)
        {
            const auto& member = ast_.expr(expression.first);
            if (member.kind == ExprKind::Member && (member.text == "print" || member.text == "println"))
            {
                const auto& receiver = ast_.expr(member.first);
                if (receiver.kind == ExprKind::Name && receiver.text == "io" && include("text"))
                {
                    break;
                }
            }
        }
    }
    return scopes;
}

bool SemanticAnalyzer::libraryScopeAvailable(std::string_view scope) const
{
    if (findIncludedModule(scope) != kInvalidModuleId || findStruct(scope) != nullptr || findEnum(scope) != nullptr)
    {
        return false;
    }
    return !std::ranges::any_of(symbols_,
                                [&](const Symbol& symbol)
                                {
                                    return symbol.name == scope;
                                }) &&
           !std::ranges::any_of(globals_,
                                [&](const GlobalSymbol& global)
                                {
                                    return global.module == currentModule_ && global.name == scope;
                                });
}

IrStructId SemanticAnalyzer::libraryStruct(runtime::LibraryStructKind kind) const
{
    for (const auto& structure : structs_)
    {
        if (structure.libraryKind == kind)
        {
            return structure.irStruct;
        }
    }
    return kInvalidIrStructId;
}

IrEnumId SemanticAnalyzer::libraryEnum(runtime::LibraryEnumKind kind) const
{
    for (const auto& enumeration : enums_)
    {
        if (enumeration.libraryKind == kind)
        {
            return enumeration.irEnum;
        }
    }
    return kInvalidIrEnumId;
}

void SemanticAnalyzer::declareLibraryEnums(LibraryScopeMask scopes)
{
    for (std::size_t i = 0; i < kEnumMasks.size(); ++i)
    {
        if ((scopes & kEnumMasks[i]) == 0)
        {
            continue;
        }
        const auto& descriptor = kLibraryEnums[i];
        EnumSymbol enumeration{.name = descriptor.name,
                               .underlyingType = ValueType::U32,
                               .module = kInvalidModuleId,
                               .isGlobal = true,
                               .used = true,
                               .libraryKind = descriptor.kind};
        std::vector<std::uint64_t> values;
        for (std::size_t index = 0; index < descriptor.members.size(); ++index)
        {
            enumeration.members.push_back({.name = descriptor.members[index], .value = index});
            values.push_back(index);
        }
        enumeration.irEnum = program_.addEnumType(descriptor.name, ValueType::U32, false, values, 0, descriptor.kind);
        enums_.push_back(std::move(enumeration));
    }
}

void SemanticAnalyzer::declareLibraryStructs(LibraryScopeMask scopes)
{
    for (std::size_t i = 0; i < kStructMasks.size(); ++i)
    {
        if ((scopes & kStructMasks[i]) == 0)
        {
            continue;
        }
        const auto& descriptor = kLibraryStructs[i];
        StructSymbol structure{.irStruct = static_cast<IrStructId>(structs_.size()),
                               .name = descriptor.name,
                               .module = kInvalidModuleId,
                               .isGlobal = true,
                               .used = true,
                               .libraryKind = descriptor.kind};
        structure.reserveFields(descriptor.fields.size());
        for (const auto& field : descriptor.fields)
        {
            IrArrayId array = kInvalidIrArrayId;
            if (field.element != ValueType::Invalid)
            {
                const IrTypeMetadata element{.type = field.element};
                array = program_.addArrayType(element, 0, true);
                arrays_.push_back(
                    {.irArray = array, .type = ValueType::DynamicArray, .element = element, .dynamic = true});
            }
            structure.appendField(
                {.name = field.name,
                 .type = field.type,
                 .enumType = field.enumeration == runtime::LibraryEnumKind::None ? kInvalidIrEnumId
                                                                                 : libraryEnum(field.enumeration),
                 .structType = field.structure == runtime::LibraryStructKind::None ? kInvalidIrStructId
                                                                                   : libraryStruct(field.structure),
                 .arrayType = array});
        }
        structs_.push_back(std::move(structure));
    }
}
}
