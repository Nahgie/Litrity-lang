#include "Cpp/LibraryAggregates.h"
#include "Cpp/CppExports.h"
#include "Cpp/LibraryBuiltinNames.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <limits>

namespace litrity::cpp_detail
{
namespace
{
template <typename Text> void number(Text& output, std::uint64_t value)
{
    char buffer[32];
    const auto converted = std::to_chars(std::begin(buffer), std::end(buffer), value);
    output.append(std::string_view(buffer, converted.ptr));
}

template <typename Text> void hex(Text& output, std::string_view value)
{
    constexpr char kDigits[] = "0123456789abcdef";
    for (const std::uint8_t byte : value)
    {
        output += kDigits[byte >> 4];
        output += kDigits[byte & 15];
    }
}

void member(LibraryText& output, std::string_view name)
{
    if (isCppExportName(name) && !name.starts_with("litrityEncoded"))
    {
        output.append(name);
    }
    else
    {
        output.append("litrityEncoded");
        hex(output, name);
    }
}

void contractLiteral(LibraryText& output, std::string_view value, std::string_view indentation)
{
    do
    {
        auto count = std::min<std::size_t>(value.size(), 100);
        // Adjacent literals preserve the exact contract bytes. Keep UTF-8 code
        // points together when an ordinary source member name crosses a line.
        while (count < value.size() && (static_cast<std::uint8_t>(value[count]) & 0xc0U) == 0x80U)
        {
            --count;
        }
        output.append(indentation).append("\"").append(value.substr(0, count)).append("\"");
        value.remove_prefix(count);
        if (!value.empty())
        {
            output.append("\n");
        }
    } while (!value.empty());
}

void qualifiedName(LibraryText& output, std::string_view name, std::string_view indentation)
{
    const auto separator = name.size() > 90 ? name.rfind("::") : std::string_view::npos;
    if (separator == std::string_view::npos)
    {
        output.append(name);
        return;
    }
    output.append(name.substr(0, separator + 2)).append("\n").append(indentation);
    output.append(name.substr(separator + 2));
}

bool aggregate(IrTypeMetadata type) noexcept
{
    return type.type == ValueType::Struct || type.type == ValueType::FixedArray || type.type == ValueType::DynamicArray;
}

constexpr std::string_view kSharedText = R"CPP(
#pragma once
#include <cstddef>
namespace litrity_public_values
{
struct StringView
{
    const char* data;
    std::size_t size;
};
namespace detail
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
}

)CPP";
}

LibraryAggregates::Entry::Entry(IrTypeMetadata metadata, std::pmr::memory_resource* memory)
    : metadata(metadata)
    , name(memory)
    , viewName(memory)
    , headerPath(memory)
    , canonical(memory)
    , contract(memory)
    , members(memory)
    , ownerName(memory)
{
}

LibraryAggregates::LibraryAggregates(std::pmr::memory_resource* memory)
    : entries_(memory)
    , order_(memory)
    , indices_(memory)
{
}

std::uint64_t LibraryAggregates::key(IrTypeMetadata type) noexcept
{
    if (type.enumType != kInvalidIrEnumId)
    {
        return (std::uint64_t{0x100} << 32) | type.enumType;
    }
    const auto id = type.type == ValueType::Struct ? type.structType : type.arrayType;
    return (static_cast<std::uint64_t>(type.type) << 32) | id;
}

std::size_t LibraryAggregates::index(IrTypeMetadata type) const
{
    const auto found = indices_.find(key(type));
    if (found == indices_.end())
    {
        throw std::logic_error("missing selected aggregate type");
    }
    return found->second;
}

bool LibraryAggregates::collect(const TypedProgram& program, LibraryNominals& nominals, IrTypeMetadata type)
{
    struct Pending
    {
        IrTypeMetadata type;
        std::size_t next = 0;
        std::size_t id = std::numeric_limits<std::size_t>::max();
    };

    std::pmr::vector<Pending> pending(entries_.get_allocator().resource());
    pending.push_back({type});
    while (!pending.empty())
    {
        auto& current = pending.back();
        if (current.id == std::numeric_limits<std::size_t>::max())
        {
            const auto found = indices_.find(key(current.type));
            if (found != indices_.end())
            {
                if (!entries_[found->second].complete)
                {
                    return false;
                }
                pending.pop_back();
                continue;
            }
            if (current.type.type == ValueType::Struct)
            {
                if (current.type.structType >= program.structTypeCount() ||
                    program.structType(current.type.structType).hostObject.kind != interop::HostObjectKind::None ||
                    runtime::opaqueLibraryStruct(program.structType(current.type.structType).libraryKind))
                {
                    return false;
                }
            }
            else if (current.type.type == ValueType::FixedArray || current.type.type == ValueType::DynamicArray)
            {
                if (current.type.arrayType >= program.arrayTypeCount())
                {
                    return false;
                }
            }
            else if (current.type.type == ValueType::Void || nominals.select(program, current.type).name.empty())
            {
                return false;
            }
            current.id = entries_.size();
            indices_.emplace(key(current.type), current.id);
            entries_.emplace_back(current.type, entries_.get_allocator().resource());
        }
        IrTypeMetadata child;
        if (current.type.type == ValueType::Struct)
        {
            const auto& structure = program.structType(current.type.structType);
            if (current.next < structure.fieldCount)
            {
                child = program.structFieldType(structure.fieldOffset + static_cast<std::uint32_t>(current.next++));
            }
        }
        else if ((current.type.type == ValueType::FixedArray || current.type.type == ValueType::DynamicArray) &&
                 current.next++ == 0)
        {
            child = program.arrayType(current.type.arrayType).element;
        }
        if (child.type != ValueType::Invalid)
        {
            pending.push_back({child});
        }
        else
        {
            entries_[current.id].complete = true;
            order_.push_back(current.id);
            pending.pop_back();
        }
    }
    return true;
}

LibraryType LibraryAggregates::select(const TypedProgram& program, LibraryNominals& nominals, IrTypeMetadata type)
{
    const auto existing = nominals.select(program, type);
    if (!existing.name.empty())
    {
        return existing;
    }
    if (!aggregate(type) || !collect(program, nominals, type))
    {
        return {};
    }
    const auto id = index(type);
    entries_[id].owner = true;
    return {.name = "aggregate", .aggregate = id};
}

bool LibraryAggregates::requireGraph(const TypedProgram& program,
                                     LibraryNominals& nominals,
                                     IrTypeMetadata type,
                                     bool mutableRoot)
{
    publication_ |= mutableRoot;
    borrowing_ |= !mutableRoot;
    if (!collect(program, nominals, type))
    {
        return false;
    }
    entries_[index(type)].mutableRoot |= mutableRoot;
    return true;
}

std::size_t LibraryAggregates::graphType(IrTypeMetadata type) const
{
    return index(type);
}

std::string_view LibraryAggregates::viewType(IrTypeMetadata type) const
{
    return entries_[index(type)].viewName;
}

void LibraryAggregates::finalize(const TypedProgram& program,
                                 const PublicInterface& interface,
                                 const LibraryNominals& nominals)
{
    for (const auto& identity : interface.nominalTypes)
    {
        if (identity.kind != PublicNominalKind::Struct)
        {
            continue;
        }
        const auto found = indices_.find(key({.type = ValueType::Struct, .structType = identity.typeId}));
        if (found != indices_.end())
        {
            entries_[found->second].identity = &identity;
        }
    }
    for (const auto id : order_)
    {
        auto& entry = entries_[id];
        const auto type = entry.metadata;
        const auto existing = nominals.type(program, type);
        if (existing.managed())
        {
            entry.ownerName = existing.name;
        }
        if (!aggregate(type))
        {
            entry.viewName = type.type == ValueType::String ? "::litrity_public_values::StringView"
                                                            : nominals.type(program, type).name;
            entry.canonical = entry.viewName;
            if (type.enumType != kInvalidIrEnumId)
            {
                constexpr std::string_view prefix = "::litrity_nominals::";
                entry.headerPath = libraryPublicHeaderPath(std::string_view(entry.viewName).substr(prefix.size()),
                                                           entry.name.get_allocator().resource());
            }
            continue;
        }
        if (type.type == ValueType::Struct)
        {
            const auto& structure = program.structType(type.structType);
            entry.name = "Struct_";
            std::string_view members;
            if (structure.libraryKind != runtime::LibraryStructKind::None)
            {
                entry.name += "Library_";
                number(entry.name, static_cast<std::uint32_t>(structure.libraryKind));
                members = libraryStructMemberNames(structure.libraryKind);
            }
            else
            {
                if (!entry.identity || !entry.identity->hasMemberNames)
                {
                    throw std::logic_error("selected public struct has no complete source identity");
                }
                const auto& identity = *entry.identity;
                hex(entry.name, identity.provider);
                entry.name += '_';
                hex(entry.name, identity.module);
                entry.name += '_';
                hex(entry.name, identity.name);
                members = identity.memberNames;
            }
            entry.canonical = entry.name;
            entry.viewName = "::litrity_nominals::";
            for (std::uint32_t field = 0; field < structure.fieldCount; ++field)
            {
                const auto end = members.find('\0');
                if (end == 0 || end == std::string_view::npos)
                {
                    throw std::logic_error("public struct member identity is incomplete");
                }
                entry.members.push_back(members.substr(0, end));
                members.remove_prefix(end + 1);
                const auto& child = entries_[index(program.structFieldType(structure.fieldOffset + field))];
                entry.depth = std::max<std::size_t>(entry.depth, child.depth + 1);
                entry.indirectMutable |= child.indirectMutable;
                entry.contract.append(entry.members.back());
                entry.contract += ':';
                entry.contract.append(child.canonical);
                entry.contract += ';';
            }
            if (!members.empty())
            {
                throw std::logic_error("public struct member count differs from its type");
            }
        }
        else
        {
            const auto& array = program.arrayType(type.arrayType);
            const auto& child = entries_[index(array.element)];
            entry.canonical = array.dynamic ? "dynamic:" : "fixed:";
            if (!array.dynamic)
            {
                number(entry.canonical, array.length);
                entry.canonical += ':';
            }
            entry.canonical += child.canonical;
            entry.name = "Array_";
            hex(entry.name, entry.canonical);
            entry.viewName = "::litrity_public_values::";
            entry.contract = entry.canonical;
            entry.depth = child.depth + 1;
            entry.indirectMutable = true;
        }
        entry.viewName += entry.name;
        entry.viewName += "View";
        entry.headerPath = libraryPublicHeaderPath(entry.name, entry.name.get_allocator().resource());
        if (entry.owner)
        {
            entry.ownerName = entry.name;
        }
    }
}

LibraryType LibraryAggregates::type(const TypedProgram& program,
                                    const LibraryNominals& nominals,
                                    IrTypeMetadata type) const noexcept
{
    const auto existing = nominals.type(program, type);
    if (!existing.name.empty())
    {
        return existing;
    }
    const auto found = indices_.find(key(type));
    if (found == indices_.end())
    {
        return {};
    }
    const auto& entry = entries_[found->second];
    return {.name = entry.name, .aggregate = found->second, .viewName = entry.viewName};
}

bool LibraryAggregates::empty() const noexcept
{
    return entries_.empty();
}

void LibraryAggregates::privateType(LibraryText& text, const TypedProgram& program, IrTypeMetadata type) const
{
    if (type.type == ValueType::Struct || type.type == ValueType::FixedArray || type.type == ValueType::DynamicArray)
    {
        text.append("::");
        text.append(privateNamespace_);
        text.append("::");
        text.append(type.type == ValueType::Struct ? "S" : "A");
        number(text, type.type == ValueType::Struct ? type.structType : type.arrayType);
    }
    else if (type.type == ValueType::String)
    {
        text.append("::litrity::cpp_runtime::String");
    }
    else
    {
        // Enum storage has the original exact-width integer representation.
        const auto scalar = libraryType(program, {.type = type.type});
        if (scalar.name.empty())
        {
            throw std::logic_error("unsupported private aggregate leaf");
        }
        text.append(scalar.name);
    }
}

void LibraryAggregates::emitHeader(const TypedProgram& program,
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
    publicHeaders.back().path = "litrity-public/aggregate-contract.h";
    LibraryText(publicHeaders.back().content, source, header.size() + additionalBytes).append(kSharedText);
    additionalBytes += publicHeaders.back().content.size();
    LibraryText(header, source, additionalBytes).append("#include <litrity-public/aggregate-contract.h>\n");
    for (const auto id : order_)
    {
        const auto& entry = entries_[id];
        if (!aggregate(entry.metadata))
        {
            continue;
        }
        const bool structure = entry.metadata.type == ValueType::Struct;
        publicHeaders.emplace_back(header.get_allocator().resource());
        auto& declaration = publicHeaders.back();
        declaration.path = entry.headerPath;
        LibraryText text(declaration.content, source, header.size() + additionalBytes);
        text.append("#pragma once\n#include <cstddef>\n#include <cstdint>\n");
        text.append("#include <litrity-public/aggregate-contract.h>\n");
        const auto includeType = [&](IrTypeMetadata metadata)
        {
            const auto& dependency = entries_[index(metadata)];
            if (!dependency.headerPath.empty())
            {
                text.append("#include <").append(dependency.headerPath).append(">\n");
            }
        };
        if (structure)
        {
            const auto& type = program.structType(entry.metadata.structType);
            for (std::uint32_t field = 0; field < type.fieldCount; ++field)
            {
                includeType(program.structFieldType(type.fieldOffset + field));
            }
        }
        else
        {
            includeType(program.arrayType(entry.metadata.arrayType).element);
        }
        text.append("namespace ");
        text.append(structure ? "litrity_nominals" : "litrity_public_values");
        text.append("\n{\nstruct ").append(entry.name).append("View\n{\n");
        if (structure)
        {
            const auto& type = program.structType(entry.metadata.structType);
            for (std::uint32_t field = 0; field < type.fieldCount; ++field)
            {
                text.append("    ");
                qualifiedName(
                    text, entries_[index(program.structFieldType(type.fieldOffset + field))].viewName, "    ");
                text.append(" ");
                member(text, entry.members[field]);
                text.append(";\n");
            }
        }
        else
        {
            const auto& array = program.arrayType(entry.metadata.arrayType);
            text.append("    const ");
            qualifiedName(text, entries_[index(array.element)].viewName, "    ");
            text.append("* data;\n    std::size_t size;\n");
        }
        text.append("};\nnamespace detail\n{\ninline constexpr char\ncontract_").append(entry.name);
        text.append("[] =\n");
        contractLiteral(text, entry.contract, "    ");
        text.append(";\n}\n}\n");
        additionalBytes += declaration.content.size();
        LibraryText check(header, source, additionalBytes);
        check.append("#include <").append(declaration.path).append(">\nstatic_assert(\n");
        check.append("    ::litrity_public_values::detail::sameContract(\n        ::");
        check.append(structure ? "litrity_nominals" : "litrity_public_values");
        check.append("::detail::\n        contract_").append(entry.name).append(",\n");
        contractLiteral(check, entry.contract, "        ");
        check.append("),\n    \"incompatible generated aggregate contracts\");\n\n");
    }
}

void LibraryAggregates::emitDefinitions(const TypedProgram& program,
                                        std::pmr::string& header,
                                        std::pmr::string& source) const
{
    LibraryText declaration(header, source);
    LibraryText definition(source, header);
    for (const auto& entry : entries_)
    {
        if (!aggregate(entry.metadata) || !entry.owner)
        {
            continue;
        }
        const auto name = std::string_view(entry.name);
        declaration.append("class ").append(name).append("\n{\npublic:\n    ").append(name);
        declaration.append("() noexcept = default;\n    ").append(name).append("(\n        const ").append(name);
        declaration.append("&) = delete;\n    ").append(name).append("&\n    operator=(\n        const ").append(name);
        declaration.append("&) = delete;\n    ").append(name).append("(\n        ").append(name);
        declaration.append("&& other) noexcept;\n    ").append(name).append("&\n    operator=(\n        ").append(name);
        declaration.append("&& other) noexcept;\n    ~").append(name).append("();\n\n    [[nodiscard]] const ");
        declaration.append(entry.viewName).append("&\n    view() const noexcept\n    {\n");
        declaration.append(
            "        return view_ ? *view_ : kEmpty;\n    }\n\n    [[nodiscard]] static Status copyFrom(\n        const ");
        declaration.append(entry.viewName)
            .append("& input,\n        ")
            .append(name)
            .append("& output) noexcept;\n\nprivate:\n");
        if (entry.mutableRoot)
        {
            declaration.append("    void* mutations_ = nullptr;\n    std::size_t capacity_ = 0;\n");
        }
        declaration.append("    friend class detail::Access;\n    inline static constexpr ").append(entry.viewName);
        declaration.append("\n        kEmpty{};\n    std::byte* storage_ = nullptr;\n    const ")
            .append(entry.viewName);
        declaration.append("*\n        view_ = nullptr;\n};\n\n");

        definition.append(name).append("::\n").append(name).append("(\n    ").append(name);
        definition.append("&& other) noexcept\n");
        if (entry.mutableRoot)
        {
            definition.append("    : mutations_(std::exchange(other.mutations_, nullptr))\n");
            definition.append("    , capacity_(std::exchange(other.capacity_, 0))\n    , ");
        }
        else
        {
            definition.append("    : ");
        }
        definition.append("storage_(std::exchange(other.storage_, nullptr))\n");
        definition.append("    , view_(std::exchange(other.view_, nullptr))\n{\n}\n\n");
        definition.append(name).append("&\n").append(name).append("::operator=(\n    ").append(name);
        definition.append("&& other) noexcept\n{\n    if (this != &other)\n    {\n");
        if (entry.mutableRoot)
        {
            definition.append(
                "        delete static_cast<::litrity::cpp_runtime::LibraryMutationStorage*>(mutations_);\n");
            definition.append("        mutations_ = std::exchange(other.mutations_, nullptr);\n");
            definition.append("        capacity_ = std::exchange(other.capacity_, 0);\n");
        }
        definition.append("        delete[] storage_;\n        storage_ = std::exchange(other.storage_, nullptr);\n");
        definition.append("        view_ = std::exchange(other.view_, nullptr);\n    }\n    return *this;\n}\n\n");
        definition.append(name).append("::\n~").append(name).append("()\n{\n");
        if (entry.mutableRoot)
        {
            definition.append("    delete static_cast<::litrity::cpp_runtime::LibraryMutationStorage*>(mutations_);\n");
        }
        definition.append("    delete[] storage_;\n}\n\n");
    }
    if (!empty())
    {
        emitGraph(program, definition);
        emitFactories(definition);
    }
}

void LibraryAggregates::emitGraph(const TypedProgram& program, LibraryText& text) const
{
    std::size_t depth = 1;
    for (const auto& entry : entries_)
    {
        depth = std::max(depth, entry.depth);
    }
    text.append("namespace\n{\nstruct PublicAggregateGraph\n{\n    static constexpr std::size_t kMaximumDepth = ");
    number(text, depth);
    text.append(";\n    using Node = ::litrity::cpp_runtime::LibraryGraphNode;\n");
    text.append("    using DiagnosticCode = ::litrity::DiagnosticCode;\n");
    text.append("    using Result = std::expected<std::optional<Node>, DiagnosticCode>;\n");
    for (const bool importing : {true, false})
    {
        text.append("    [[nodiscard]] static Result ").append(importing ? "importNext" : "exportNext");
        text.append("(\n        Node& node, [[maybe_unused]] ");
        text.append(importing ? "::litrity::cpp_runtime::MemoryDomain& memory"
                              : "::litrity::cpp_runtime::LibraryGraphArena& arena");
        text.append(") noexcept\n    {\n        switch (node.type)\n        {\n");
        for (std::size_t id = 0; id < entries_.size(); ++id)
        {
            emitStep(program, text, id, importing);
        }
        text.append("        default:\n            return std::unexpected(DiagnosticCode::InternalFailure);\n");
        text.append("        }\n    }\n");
    }
    text.append(
        "    [[nodiscard]] static Result\n    cloneNext(Node& node, [[maybe_unused]] ::litrity::cpp_runtime::LibraryGraphArena& arena) noexcept\n    {\n        switch (node.type)\n        {\n");
    for (std::size_t id = 0; id < entries_.size(); ++id)
    {
        emitCloneStep(program, text, id);
    }
    text.append(
        "        default:\n            return std::unexpected(DiagnosticCode::InternalFailure);\n        }\n    }\n");
    if (borrowing_)
    {
        text.append("    template <typename Borrows>\n    [[nodiscard]] static std::expected<void, DiagnosticCode>\n");
        text.append(
            "    borrowNode(const Node& node,\n               [[maybe_unused]] Borrows& borrows,\n               [[maybe_unused]] std::size_t group,\n               [[maybe_unused]] bool writable) noexcept\n    {\n");
        text.append(
            "        if (node.next != 0)\n        {\n            return {};\n        }\n        switch (node.type)\n        {\n");
        for (std::size_t id = 0; id < entries_.size(); ++id)
        {
            const auto& entry = entries_[id];
            if (entry.metadata.type != ValueType::String && entry.metadata.type != ValueType::FixedArray &&
                entry.metadata.type != ValueType::DynamicArray)
            {
                continue;
            }
            text.append("        case ");
            number(text, id);
            text.append(
                    ":\n        {\n            const auto& input =\n                *static_cast<const\n                    ")
                .append(entry.viewName);
            text.append(
                "*>(\n                    node.source);\n            const auto span = ::litrity::cpp_runtime::checkedLibrarySpan(input.data, input.size);\n");
            text.append(
                "            if (!span)\n            {\n                return std::unexpected(span.error());\n            }\n");
            text.append(
                "            const auto bytes = std::as_bytes(*span);\n            return borrows.add({bytes.data(), bytes.size(), writable}, group);\n        }\n");
        }
        text.append("        default:\n            return {};\n        }\n    }\n");
    }
    if (publication_)
    {
        emitPublication(program, text);
    }
    text.append("};\n}\n\n");
}

void LibraryAggregates::emitFactories(LibraryText& text) const
{
    for (std::size_t id = 0; id < entries_.size(); ++id)
    {
        const auto& entry = entries_[id];
        if (!entry.owner && !(entry.mutableRoot && !entry.ownerName.empty()))
        {
            continue;
        }
        text.append("Status ").append(entry.ownerName).append("::copyFrom(\n    const ");
        text.append(entry.owner ? entry.viewName : entry.ownerName);
        if (!entry.owner)
        {
            text.append("View");
        }
        text.append("& input,\n    ").append(entry.ownerName).append("& output) noexcept\n{\n");
        if (!entry.owner)
        {
            text.append("    const ").append(entry.viewName).append("\n        view{input.data, input.size};\n");
        }
        text.append("    auto copied = ::litrity::cpp_runtime::copyLibraryPublicValue<\n        ");
        text.append(entry.viewName).append(",\n        PublicAggregateGraph, ");
        number(text, id);
        text.append(">(").append(entry.owner ? "input" : "view").append(");\n");
        text.append("    if (!copied)\n    {\n        using Kind = ::litrity::cpp_runtime::LibraryFailureKind;\n");
        text.append("        const auto kind = copied.error() == ::litrity::DiagnosticCode::InternalFailure\n");
        text.append("                              ? Kind::Fatal : Kind::Boundary;\n");
        text.append("        return detail::Access::translate({kind, {copied.error(), {}, 0}});\n    }\n");
        text.append("    auto value = detail::Access::takeGraph<\n        ")
            .append(entry.ownerName)
            .append(">(*copied);\n");
        text.append("    output = std::move(value);\n    return {};\n}\n\n");
    }
}

void LibraryAggregates::emitCloneStep(const TypedProgram& program, LibraryText& text, std::size_t id) const
{
    const auto& entry = entries_[id];
    const auto type = entry.metadata;
    text.append("        case ");
    number(text, id);
    text.append(
        ":\n        {\n            [[maybe_unused]] const auto& input =\n                *static_cast<const\n                    ");
    qualifiedName(text, entry.viewName, "                    ");
    text.append(
        "*>(\n                    node.source);\n            [[maybe_unused]] auto* output =\n                static_cast<\n                    ");
    qualifiedName(text, entry.viewName, "                    ");
    text.append("*>(\n                    node.destination);\n");
    if (type.type == ValueType::Struct)
    {
        const auto& structure = program.structType(type.structType);
        text.append("            switch (node.next++)\n            {\n");
        for (std::uint32_t field = 0; field < structure.fieldCount; ++field)
        {
            text.append("            case ");
            number(text, field);
            text.append(":\n                return Node{&input.");
            member(text, entry.members[field]);
            text.append(", output ? &output->");
            member(text, entry.members[field]);
            text.append(" : nullptr, ");
            number(text, index(program.structFieldType(structure.fieldOffset + field)));
            text.append("};\n");
        }
        text.append("            default:\n                return std::optional<Node>{};\n            }\n");
    }
    else if (aggregate(type))
    {
        const auto& array = program.arrayType(type.arrayType);
        const auto child = index(array.element);
        text.append("            if (node.next == 0)\n            {\n");
        text.append(
            "                const auto checked = ::litrity::cpp_runtime::checkedLibrarySpan(input.data, input.size);\n");
        text.append("                if (!checked");
        if (!array.dynamic)
        {
            text.append(" || input.size != ");
            number(text, array.length);
            text.append("ULL");
        }
        text.append(
            ")\n                {\n                    return std::unexpected(DiagnosticCode::ApiInvalidArgument);\n                }\n");
        text.append("                const auto cells =\n                    arena.allocate<")
            .append(entries_[child].viewName);
        text.append(
            ">(input.size);\n                if (!cells)\n                {\n                    return std::unexpected(cells.error());\n                }\n");
        text.append(
            "                node.elements = *cells;\n                if (output)\n                {\n                    *output = {*cells, input.size};\n                }\n            }\n");
        text.append(
            "            if (node.next == input.size)\n            {\n                return std::optional<Node>{};\n            }\n");
        text.append(
            "            const auto position = node.next++;\n            return Node{input.data + position,\n                        node.elements\n                            ? static_cast<\n                    ");
        text.append(entries_[child].viewName)
            .append(
                "*>(\n                                  node.elements) + position\n                            : nullptr,\n                        ");
        number(text, child);
        text.append("};\n");
    }
    else if (type.type == ValueType::String)
    {
        text.append(
            "            const auto checked = ::litrity::cpp_runtime::checkedLibraryText(input.data, input.size);\n");
        text.append(
            "            if (!checked)\n            {\n                return std::unexpected(checked.error());\n            }\n");
        text.append(
            "            const auto bytes = arena.allocate<char>(input.size);\n            if (!bytes)\n            {\n                return std::unexpected(bytes.error());\n            }\n");
        text.append(
            "            if (output)\n            {\n                std::ranges::copy(*checked, *bytes);\n                *output = {*bytes, input.size};\n            }\n            return std::optional<Node>{};\n");
    }
    else
    {
        if (type.enumType != kInvalidIrEnumId)
        {
            text.append("            if (!validEnum");
            number(text, type.enumType);
            text.append("(static_cast<\n                    ");
            privateType(text, program, type);
            text.append(
                ">(input)))\n            {\n                return std::unexpected(DiagnosticCode::ApiInvalidArgument);\n            }\n");
        }
        else if (type.type == ValueType::Char)
        {
            text.append(
                "            if (input > 0x10ffffU || (input >= 0xd800U && input <= 0xdfffU))\n            {\n                return std::unexpected(DiagnosticCode::ApiInvalidArgument);\n            }\n");
        }
        text.append(
            "            if (output)\n            {\n                *output = input;\n            }\n            return std::optional<Node>{};\n");
    }
    text.append("        }\n");
}

void LibraryAggregates::emitPublication(const TypedProgram& program, LibraryText& text) const
{
    text.append("    [[nodiscard]] static constexpr bool indirectMutable(std::size_t type) noexcept\n    {\n");
    text.append("        switch (type)\n        {\n");
    bool hasIndirect = false;
    for (std::size_t id = 0; id < entries_.size(); ++id)
    {
        if (entries_[id].indirectMutable)
        {
            hasIndirect = true;
            text.append("        case ");
            number(text, id);
            text.append(":\n");
        }
    }
    if (hasIndirect)
    {
        text.append("            return true;\n");
    }
    text.append("        default:\n            return false;\n        }\n    }\n");
    text.append("    [[nodiscard]] static constexpr bool scalar(std::size_t type) noexcept\n    {\n");
    text.append("        switch (type)\n        {\n");
    bool hasScalars = false;
    for (std::size_t id = 0; id < entries_.size(); ++id)
    {
        if (!aggregate(entries_[id].metadata) && entries_[id].metadata.type != ValueType::String)
        {
            hasScalars = true;
            text.append("        case ");
            number(text, id);
            text.append(":\n");
        }
    }
    if (hasScalars)
    {
        text.append("            return true;\n");
    }
    text.append("        default:\n            return false;\n        }\n    }\n");
    text.append("    [[nodiscard]] static const void* privateIdentity(std::size_t type) noexcept\n    {\n");
    text.append("        switch (type)\n        {\n");
    for (std::size_t id = 0; id < entries_.size(); ++id)
    {
        text.append("        case ");
        number(text, id);
        text.append(":\n            return ::litrity::cpp_runtime::referencePublicationType<");
        privateType(text, program, entries_[id].metadata);
        text.append(">();\n");
    }
    text.append("        default:\n            return nullptr;\n        }\n    }\n");
    text.append("    [[nodiscard]] static std::expected<Node, DiagnosticCode>\n");
    text.append("    select(Node node, [[maybe_unused]] std::size_t index) noexcept\n    {\n");
    text.append("        switch (node.type)\n        {\n");
    for (std::size_t id = 0; id < entries_.size(); ++id)
    {
        const auto& entry = entries_[id];
        if (!aggregate(entry.metadata))
        {
            continue;
        }
        text.append("        case ");
        number(text, id);
        text.append(
            ":\n        {\n            [[maybe_unused]] auto& value =\n                *static_cast<\n                    ");
        qualifiedName(text, entry.viewName, "                    ");
        text.append("*>(\n                    node.destination);\n");
        if (entry.metadata.type == ValueType::Struct)
        {
            const auto& structure = program.structType(entry.metadata.structType);
            text.append("            switch (index)\n            {\n");
            for (std::uint32_t field = 0; field < structure.fieldCount; ++field)
            {
                text.append("            case ");
                number(text, field);
                text.append(":\n                return Node{nullptr, &value.");
                member(text, entry.members[field]);
                text.append(", ");
                number(text, this->index(program.structFieldType(structure.fieldOffset + field)));
                text.append("U};\n");
            }
            text.append(
                "            default:\n                return std::unexpected(DiagnosticCode::InvalidReferenceAccess);\n            }\n");
        }
        else
        {
            const auto child = index(program.arrayType(entry.metadata.arrayType).element);
            text.append("            if (index >= value.size)\n            {\n");
            text.append("                return std::unexpected(DiagnosticCode::InvalidArrayIndex);\n            }\n");
            text.append("            return Node{nullptr,\n                        const_cast<")
                .append(entries_[child].viewName);
            text.append("*>(value.data + index),\n                        ");
            number(text, child);
            text.append("U};\n");
        }
        text.append("        }\n");
    }
    text.append(
        "        default:\n            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);\n        }\n    }\n");
    text.append("    template <typename Context>\n");
    text.append(
        "    [[nodiscard]] static std::expected<::litrity::cpp_runtime::ReferencePublicationStage, DiagnosticCode>\n");
    text.append("    stage(Context& context, Node target, const void* candidate,\n");
    text.append("          std::span<const ::litrity::cpp_runtime::ReferencePathStep> path) noexcept\n    {\n");
    text.append("        switch (target.type)\n        {\n");
    for (std::size_t id = 0; id < entries_.size(); ++id)
    {
        text.append("        case ");
        number(text, id);
        text.append(":\n            return context.template stage<\n                ");
        privateType(text, program, entries_[id].metadata);
        text.append(",\n                ");
        qualifiedName(text, entries_[id].viewName, "                ");
        text.append(",\n                ");
        number(text, id);
        text.append("U>(target, candidate, path);\n");
    }
    text.append(
        "        default:\n            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);\n        }\n    }\n");
    text.append("    template <typename Context>\n");
    text.append(
        "    [[nodiscard]] static std::expected<::litrity::cpp_runtime::ReferencePublicationStage, DiagnosticCode>\n");
    text.append("    stageArray([[maybe_unused]] Context& context, [[maybe_unused]] Node target,\n"
                "          [[maybe_unused]] const void* candidate,\n");
    text.append("          [[maybe_unused]] std::span<const ::litrity::cpp_runtime::ReferencePathStep> path,\n");
    text.append("          [[maybe_unused]] const ::litrity::cpp_runtime::ReferenceArrayEdit& edit) noexcept\n    {\n");
    bool hasDynamicArray = false;
    for (std::size_t id = 0; id < entries_.size(); ++id)
    {
        const auto& entry = entries_[id];
        if (entry.metadata.type != ValueType::DynamicArray)
        {
            continue;
        }
        if (!hasDynamicArray)
        {
            text.append("        switch (target.type)\n        {\n");
            hasDynamicArray = true;
        }
        const auto child = index(program.arrayType(entry.metadata.arrayType).element);
        text.append("        case ");
        number(text, id);
        text.append(":\n            return context.template stageArray<\n                ");
        privateType(text, program, entry.metadata);
        text.append(",\n                ");
        qualifiedName(text, entry.viewName, "                ");
        text.append(",\n                ");
        number(text, id);
        text.append("U, ");
        number(text, child);
        text.append("U>(target, candidate, path, edit);\n");
    }
    if (hasDynamicArray)
    {
        text.append(
            "        default:\n            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);\n        }\n    }\n");
    }
    else
    {
        text.append("        return std::unexpected(DiagnosticCode::InvalidReferenceAccess);\n    }\n");
    }
    text.append("    [[nodiscard]] static std::expected<void, DiagnosticCode>\n");
    text.append("    publishBuffer(Node target, [[maybe_unused]] const void* candidate) noexcept\n    {\n");
    text.append("        switch (target.type)\n        {\n");
    for (std::size_t id = 0; id < entries_.size(); ++id)
    {
        const auto& entry = entries_[id];
        if (entry.metadata.type != ValueType::FixedArray && entry.metadata.type != ValueType::DynamicArray)
        {
            continue;
        }
        const auto child = index(program.arrayType(entry.metadata.arrayType).element);
        if (aggregate(entries_[child].metadata) || entries_[child].metadata.type == ValueType::String)
        {
            continue;
        }
        text.append("        case ");
        number(text, id);
        text.append(
            ":\n        {\n            const auto& input =\n                *static_cast<const\n                    ");
        privateType(text, program, entry.metadata);
        text.append("*>(candidate);\n            auto& output =\n                *static_cast<\n                    ")
            .append(entry.viewName);
        text.append(
            "*>(\n                    target.destination);\n            if (output.size != input.size())\n            {\n");
        text.append("                return std::unexpected(DiagnosticCode::InternalFailure);\n            }\n");
        text.append("            ::litrity::cpp_runtime::LibraryGraphArena arena;\n");
        text.append("            for (std::size_t index = 0; index < output.size; ++index)\n            {\n");
        text.append(
            "                const auto value = input.element(index);\n                if (!value)\n                {\n");
        text.append("                    return std::unexpected(value.error());\n                }\n");
        text.append("                Node child{*value, nullptr, ");
        number(text, child);
        text.append("U};\n                const auto checked = exportNext(child, arena);\n");
        text.append(
            "                if (!checked)\n                {\n                    return std::unexpected(checked.error());\n                }\n            }\n");
        text.append("            auto* data = const_cast<")
            .append(entries_[child].viewName)
            .append("*>(output.data);\n");
        text.append("            for (std::size_t index = 0; index < output.size; ++index)\n            {\n");
        text.append("                data[index] =\n                    static_cast<\n                    ")
            .append(entries_[child].viewName)
            .append(">(**input.element(index));\n");
        text.append("            }\n            return {};\n        }\n");
    }
    text.append(
        "        default:\n            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);\n        }\n    }\n");
}

void LibraryAggregates::emitStep(const TypedProgram& program, LibraryText& text, std::size_t id, bool importing) const
{
    const auto& entry = entries_[id];
    const auto type = entry.metadata;
    text.append("        case ");
    number(text, id);
    text.append(
        ":\n        {\n            [[maybe_unused]] const auto& input =\n                *static_cast<const\n                    ");
    if (importing)
    {
        qualifiedName(text, entry.viewName, "                    ");
    }
    else
    {
        privateType(text, program, type);
    }
    text.append(
        "*>(\n                    node.source);\n            [[maybe_unused]] auto* output =\n                static_cast<\n                    ");
    if (importing)
    {
        privateType(text, program, type);
    }
    else
    {
        qualifiedName(text, entry.viewName, "                    ");
    }
    text.append("*>(\n                    node.destination);\n");
    if (type.type == ValueType::Struct)
    {
        const auto& structure = program.structType(type.structType);
        text.append("            switch (node.next++)\n            {\n");
        for (std::uint32_t field = 0; field < structure.fieldCount; ++field)
        {
            text.append("            case ");
            number(text, field);
            text.append(":\n            {\n                const auto child = ");
            text.append(importing ? "output->template appendFieldConstruct<" : "input.template field<");
            number(text, field);
            text.append(">();\n                if (!child)\n                {\n");
            text.append("                    return std::unexpected(child.error());\n                }\n");
            text.append("                return Node{");
            if (importing)
            {
                text.append("&input.");
                member(text, entry.members[field]);
                text.append(", *child, ");
            }
            else
            {
                text.append("*child, output ? &output->");
                member(text, entry.members[field]);
                text.append(" : nullptr, ");
            }
            number(text, index(program.structFieldType(structure.fieldOffset + field)));
            text.append("};\n            }\n");
        }
        text.append("            default:\n                return std::optional<Node>{};\n            }\n");
    }
    else if (type.type == ValueType::FixedArray || type.type == ValueType::DynamicArray)
    {
        const auto& array = program.arrayType(type.arrayType);
        const auto child = index(array.element);
        text.append("            if (node.next == 0)\n            {\n");
        if (importing)
        {
            text.append(
                "                const auto checked = ::litrity::cpp_runtime::checkedLibrarySpan(input.data, input.size);\n");
            text.append("                if (!checked");
            if (!array.dynamic)
            {
                text.append(" || input.size != ");
                number(text, array.length);
                text.append("ULL");
            }
            text.append(
                ")\n                {\n                    return std::unexpected(DiagnosticCode::ApiInvalidArgument);\n                }\n");
            if (array.dynamic)
            {
                text.append("                const auto reserved = output->reserve(memory, input.size);\n");
                text.append(
                    "                if (!reserved)\n                {\n                    return std::unexpected(reserved.error());\n                }\n");
            }
        }
        else
        {
            text.append("                const auto cells =\n                    arena.allocate<")
                .append(entries_[child].viewName);
            text.append(">(input.size());\n                if (!cells)\n                {\n");
            text.append("                    return std::unexpected(cells.error());\n                }\n");
            text.append("                node.elements = *cells;\n                if (output)\n                {\n");
            text.append(
                "                    output->data = *cells;\n                    output->size = input.size();\n                }\n");
        }
        text.append("            }\n            if (node.next == ").append(importing ? "input.size" : "input.size()");
        text.append(")\n            {\n                return std::optional<Node>{};\n            }\n");
        text.append("            const auto position = node.next++;\n            const auto child = ");
        text.append(importing ? "output->appendConstruct();\n" : "input.element(position);\n");
        text.append(
            "            if (!child)\n            {\n                return std::unexpected(child.error());\n            }\n");
        text.append("            return Node{");
        if (importing)
        {
            text.append("input.data + position, *child, ");
        }
        else
        {
            text.append(
                    "*child,\n                        node.elements\n                            ? static_cast<\n                    ")
                .append(entries_[child].viewName);
            text.append(
                "*>(\n                                  node.elements) + position\n                            : nullptr,\n                        ");
        }
        number(text, child);
        text.append("};\n");
    }
    else if (type.type == ValueType::String)
    {
        if (importing)
        {
            text.append(
                "            const auto checked = ::litrity::cpp_runtime::checkedLibraryText(input.data, input.size);\n");
            text.append(
                "            if (!checked)\n            {\n                return std::unexpected(checked.error());\n            }\n");
            text.append("            auto value = ::litrity::cpp_runtime::importLibraryString(memory, *checked);\n");
            text.append(
                "            if (!value)\n            {\n                return std::unexpected(value.error());\n            }\n");
            text.append("            *output = std::move(*value);\n");
        }
        else
        {
            text.append(
                "            const auto view = input.view();\n            const auto bytes = arena.allocate<char>(view.size());\n");
            text.append(
                "            if (!bytes)\n            {\n                return std::unexpected(bytes.error());\n            }\n");
            text.append("            if (output)\n            {\n                std::ranges::copy(view, *bytes);\n");
            text.append("                *output = {*bytes, view.size()};\n            }\n");
        }
        text.append("            return std::optional<Node>{};\n");
    }
    else
    {
        if (type.enumType != kInvalidIrEnumId)
        {
            text.append("            if (!validEnum");
            number(text, type.enumType);
            text.append("(static_cast<\n                    ");
            privateType(text, program, type);
            text.append(">(input)))\n            {\n                return std::unexpected(DiagnosticCode::");
            text.append(importing
                            ? "ApiInvalidArgument"
                            : (program.enumType(type.enumType).isFlags ? "InvalidFlagsValue" : "InvalidEnumValue"));
            text.append(");\n            }\n");
        }
        else if (type.type == ValueType::Char)
        {
            text.append(
                "            if (input > 0x10ffffU || (input >= 0xd800U && input <= 0xdfffU))\n            {\n");
            text.append("                return std::unexpected(DiagnosticCode::")
                .append(importing ? "ApiInvalidArgument" : "CharacterCodePointOutOfRange");
            text.append(");\n            }\n");
        }
        text.append(
            "            if (output)\n            {\n                *output = static_cast<\n                    ");
        if (importing)
        {
            privateType(text, program, type);
        }
        else
        {
            text.append(entry.viewName);
        }
        text.append(">(input);\n            }\n            return std::optional<Node>{};\n");
    }
    text.append("        }\n");
}

}
