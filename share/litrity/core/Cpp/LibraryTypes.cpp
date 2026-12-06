#include <cstdint>
#include "Cpp/LibraryTypes.h"
#include "Support/Sha256.h"

#include <array>

namespace litrity::cpp_detail
{
std::pmr::string libraryPublicHeaderPath(std::string_view identity, std::pmr::memory_resource* resource)
{
    Sha256 hash;
    hash.append(std::as_bytes(std::span(identity)));
    const auto digest = hash.finish();
    std::pmr::string path("litrity-public/", resource);
    path.append(digest.data(), digest.size());
    path += ".h";
    return path;
}

namespace
{
constexpr std::array kTypes{
    LibraryType{"String", "char", ValueType::String, 1U, false},
    LibraryType{"BoolArray", "bool", ValueType::Bool, std::uint32_t{1} << 1, true},
    LibraryType{"I8Array", "::std::int8_t", ValueType::I8, std::uint32_t{1} << 2, true},
    LibraryType{"I16Array", "::std::int16_t", ValueType::I16, std::uint32_t{1} << 3, true},
    LibraryType{"I32Array", "::std::int32_t", ValueType::I32, std::uint32_t{1} << 4, true},
    LibraryType{"I64Array", "::std::int64_t", ValueType::I64, std::uint32_t{1} << 5, true},
    LibraryType{"U8Array", "::std::uint8_t", ValueType::U8, std::uint32_t{1} << 6, true},
    LibraryType{"U16Array", "::std::uint16_t", ValueType::U16, std::uint32_t{1} << 7, true},
    LibraryType{"U32Array", "::std::uint32_t", ValueType::U32, std::uint32_t{1} << 8, true},
    LibraryType{"U64Array", "::std::uint64_t", ValueType::U64, std::uint32_t{1} << 9, true},
    LibraryType{"F32Array", "float", ValueType::F32, std::uint32_t{1} << 10, true},
    LibraryType{"F64Array", "double", ValueType::F64, std::uint32_t{1} << 11, true},
    LibraryType{"CharArray", "::std::uint32_t", ValueType::Char, std::uint32_t{1} << 12, true},
    LibraryType{"StringArray", "StringView", ValueType::String, std::uint32_t{1} << 13, true},
};

void view(LibraryText& header, std::string_view name, std::string_view element)
{
    header.append("struct ").append(name).append("View\n{\n    const ").append(element);
    header.append("* data = nullptr;\n    ::std::size_t size = 0;\n};\n\n");
}

void owner(LibraryText& header, LibraryText& source, const LibraryType& type, bool mutableValue)
{
    const auto name = type.name;
    const bool strings = type.array && type.element == ValueType::String;
    if (type.array)
    {
        view(header, name, type.elementName);
    }
    header.append("class ").append(name).append("\n{\npublic:\n    ").append(name);
    header.append("() noexcept = default;\n    ").append(name).append("(const ").append(name);
    header.append("&) = delete;\n    ").append(name).append("& operator=(const ").append(name);
    header.append("&) = delete;\n    ").append(name).append("(").append(name).append("&& other) noexcept;\n    ");
    header.append(name).append("& operator=(").append(name).append("&& other) noexcept;\n    ~");
    header.append(name).append("();\n\n    [[nodiscard]] ").append(name).append("View view() const noexcept\n    {\n");
    header.append("        return {data_, size_};\n    }\n\n");
    if (mutableValue)
    {
        header.append("    [[nodiscard]] static Status copyFrom(\n        const ")
            .append(name)
            .append("View& input,\n        ");
        header.append(name).append("& output) noexcept;\n\n");
    }
    header.append("private:\n    friend class detail::Access;\n    ");
    if (mutableValue)
    {
        header.append(
            "void* mutations_ = nullptr;\n    std::byte* arena_ = nullptr;\n    std::size_t capacity_ = 0;\n    ");
    }
    if (strings)
    {
        header.append("void* storage_ = nullptr;\n    ");
    }
    header.append(type.elementName).append("* data_ = nullptr;\n    ::std::size_t size_ = 0;\n};\n\n");

    const bool nominal = type.enumeration != kInvalidIrEnumId;
    source.append(name).append("::").append(name).append(nominal ? "(\n    " : "(");
    source.append(name).append("&& other) noexcept\n");
    if (mutableValue)
    {
        source.append("    : mutations_(std::exchange(other.mutations_, nullptr))\n");
        source.append("    , arena_(std::exchange(other.arena_, nullptr))\n");
        source.append("    , capacity_(std::exchange(other.capacity_, 0))\n");
    }
    if (strings)
    {
        source.append(mutableValue ? "    , storage_" : "    : storage_");
        source.append("(std::exchange(other.storage_, nullptr))\n    , ");
    }
    else
    {
        source.append(mutableValue ? "    , " : "    : ");
    }
    source.append("data_(std::exchange(other.data_, nullptr))\n    , size_(std::exchange(other.size_, 0))\n{\n}\n\n");
    source.append(name).append(nominal ? "&\n" : "& ").append(name);
    source.append(nominal ? "::operator=(\n    " : "::operator=(").append(name).append("&& other) noexcept\n{\n");
    source.append("    if (this != &other)\n    {\n");
    if (mutableValue)
    {
        source.append("        delete static_cast<::litrity::cpp_runtime::LibraryMutationStorage*>(mutations_);\n");
        source.append(
            "        if (arena_)\n        {\n            delete[] arena_;\n        }\n        else\n        {\n");
    }
    if (strings)
    {
        source.append(
            "        if (data_ != nullptr)\n        {\n            std::destroy_n(data_, size_);\n        }\n");
        source.append("        delete[] static_cast<std::byte*>(storage_);\n");
    }
    else
    {
        source.append("        delete[] data_;\n");
    }
    if (mutableValue)
    {
        source.append("        }\n        mutations_ = std::exchange(other.mutations_, nullptr);\n");
        source.append("        arena_ = std::exchange(other.arena_, nullptr);\n");
        source.append("        capacity_ = std::exchange(other.capacity_, 0);\n");
    }
    if (strings)
    {
        source.append("        storage_ = std::exchange(other.storage_, nullptr);\n");
    }
    source.append("        data_ = std::exchange(other.data_, nullptr);\n");
    source.append("        size_ = std::exchange(other.size_, 0);\n    }\n    return *this;\n}\n\n");
    source.append(name).append("::~").append(name).append("()\n{\n");
    if (mutableValue)
    {
        source.append("    delete static_cast<::litrity::cpp_runtime::LibraryMutationStorage*>(mutations_);\n");
        source.append("    if (arena_)\n    {\n        delete[] arena_;\n    }\n    else\n    {\n");
    }
    if (strings)
    {
        source.append("    if (data_ != nullptr)\n    {\n        std::destroy_n(data_, size_);\n    }\n");
        source.append("    delete[] static_cast<std::byte*>(storage_);\n");
    }
    else
    {
        source.append("    delete[] data_;\n");
    }
    if (mutableValue)
    {
        source.append("    }\n");
    }
    source.append("}\n\n");
}
}

LibraryType libraryType(const TypedProgram& program, IrTypeMetadata type) noexcept
{
    // Nominal identity cannot be replaced by its scalar representation. Other
    // public shapes remain unsupported until their dedicated mapping is defined.
    if (type.enumType != kInvalidIrEnumId || type.structType != kInvalidIrStructId ||
        type.containerType != kInvalidIrContainerId || type.referenceType != kInvalidIrReferenceId)
    {
        return {};
    }
    if (type.type == ValueType::DynamicArray)
    {
        if (type.arrayType >= program.arrayTypeCount())
        {
            return {};
        }
        const auto& array = program.arrayType(type.arrayType);
        if (!array.dynamic || array.element.enumType != kInvalidIrEnumId ||
            array.element.structType != kInvalidIrStructId || array.element.arrayType != kInvalidIrArrayId ||
            array.element.containerType != kInvalidIrContainerId ||
            array.element.referenceType != kInvalidIrReferenceId)
        {
            return {};
        }
        const auto index = static_cast<std::size_t>(array.element.type);
        const auto first = static_cast<std::size_t>(ValueType::Bool);
        if (index >= first && index <= static_cast<std::size_t>(ValueType::String))
        {
            return kTypes[index - first + 1];
        }
        return {};
    }
    if (type.arrayType != kInvalidIrArrayId)
    {
        return {};
    }
    if (type.type == ValueType::String)
    {
        return kTypes[0];
    }
    if (type.type == ValueType::Void)
    {
        return {.name = "void"};
    }
    const auto index = static_cast<std::size_t>(type.type);
    const auto first = static_cast<std::size_t>(ValueType::Bool);
    if (index >= first && index <= static_cast<std::size_t>(ValueType::Char))
    {
        return {.name = kTypes[index - first + 1].elementName, .element = type.type};
    }
    return {};
}

void emitLibraryValueTypes(std::pmr::string& header,
                           std::pmr::string& source,
                           std::uint32_t selected,
                           std::uint32_t mutableValues,
                           bool sharedText)
{
    LibraryText headerText(header, source);
    LibraryText sourceText(source, header);
    if ((selected & (kTypes.front().bit | kTypes.back().bit)) != 0)
    {
        if (sharedText)
        {
            headerText.append("using StringView = ::litrity_public_values::StringView;\n\n");
        }
        else
        {
            view(headerText, "String", "char");
        }
    }
    // The fixed private table emits only the requested concrete types. It adds
    // no public templates or per-signature scratch allocation.
    for (const auto& type : kTypes)
    {
        if ((selected & type.bit) != 0)
        {
            owner(headerText, sourceText, type, (mutableValues & type.bit) != 0);
        }
    }
}

void emitLibraryArrayType(std::pmr::string& header,
                          std::pmr::string& source,
                          const LibraryType& type,
                          bool mutableValue)
{
    LibraryText headerText(header, source);
    LibraryText sourceText(source, header);
    owner(headerText, sourceText, type, mutableValue);
}

}
