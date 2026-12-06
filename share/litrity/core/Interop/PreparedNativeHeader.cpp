#include "Runtime/PhysicalSize.h"
#include "Interop/PreparedNativeHeader.h"
#include "Interop/NativeBindings.h"
#include "Interop/HostSignature.h"
#include "Runtime/UnicodeCore.h"
#include "Support/Json.h"
#include "Support/Sha256.h"

#include <algorithm>
#include <fstream>
#include <new>
#include <stdexcept>
#include <cstdint>
#include <limits>

namespace litrity::interop
{
namespace
{
constexpr std::size_t kMaximumHeaderBytes =
    ::litrity::runtime::physicalSizeLimit(std::uint64_t{16} * std::uint64_t{1024} * 1024U);
constexpr std::size_t kMaximumPreparedBytes =
    ::litrity::runtime::physicalSizeLimit(std::uint64_t{16} * std::uint64_t{1024} * 1024U);

struct Invalid
{
};

void require(bool condition)
{
    if (!condition)
    {
        throw Invalid{};
    }
}

template <typename T, typename Callable> std::expected<T, NativeHeaderError> contain(Callable&& callable) noexcept
{
    try
    {
        return callable();
    }
    catch (const Invalid&)
    {
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::InvalidConfiguration});
    }
    catch (const std::length_error&)
    {
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::OutOfMemory});
    }
    catch (...)
    {
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::InternalFailure});
    }
}

template <std::size_t Count> class ObjectFields
{
public:
    ObjectFields(const JsonDocument& json, JsonId object, const std::array<std::string_view, Count>& names)
    {
        require(json.is(object, JsonKind::Object));
        values_.fill(kNoJson);
        for (auto key = json.first(object); key != kNoJson;)
        {
            const auto found = std::ranges::find(names, json.string(key));
            const auto value = json.next(object, key);
            if (found == names.end())
            {
                unknown_ = true;
            }
            else
            {
                auto& slot = values_[static_cast<std::size_t>(found - names.begin())];
                slot = slot == kNoJson ? value : kAmbiguousJson;
            }
            key = json.next(object, value);
        }
    }

    [[nodiscard]] JsonId operator[](std::size_t index) const noexcept
    {
        return values_[index];
    }

    void requireFields(std::size_t count = Count) const
    {
        require(!unknown_);
        for (std::size_t index = 0; index < Count; ++index)
        {
            require(index < count ? values_[index] != kNoJson && values_[index] != kAmbiguousJson
                                  : values_[index] == kNoJson);
        }
    }

private:
    std::array<JsonId, Count> values_;
    bool unknown_ = false;
};

bool validText(std::string_view value)
{
    return !value.empty() && value.size() <= kMaximumNativeStringBytes &&
           value.find_first_of(std::string_view("\0\r\n", 3)) == std::string_view::npos && unicode::isValidUtf8(value);
}

std::expected<void, NativeHeaderError> scalarType(const NativeTypeDescription& type, bool allowVoid)
{
    const auto valid = nativeScalarType(type, allowVoid);
    if (valid)
    {
        return {};
    }
    switch (valid.error().kind)
    {
    case NativeBindingErrorKind::OutOfMemory:
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::OutOfMemory});
    case NativeBindingErrorKind::ResourceLimit:
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
    case NativeBindingErrorKind::InternalFailure:
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::InternalFailure});
    default:
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::InvalidConfiguration});
    }
}

void consume(std::string_view& value, std::string_view prefix)
{
    require(value.starts_with(prefix));
    value.remove_prefix(prefix.size());
}

std::expected<NativeTypeDescription, NativeHeaderError>
readType(const JsonDocument& json, JsonId object, NativeDeclarationSet& declarations, bool allowIndirection)
{
    const ObjectFields fields(
        json, object, std::array<std::string_view, 5>{"kind", "spelling", "size", "alignment", "element"});
    const auto kind = json.integer(fields[0]);
    const auto name = json.string(fields[1]);
    const auto size = json.integer(fields[2]);
    const auto alignment = json.integer(fields[3]);
    require(kind && *kind >= static_cast<std::int32_t>(NativeTypeKind::Void) &&
            *kind <= static_cast<std::int32_t>(NativeTypeKind::WideCharacter));
    require(size && *size >= 0 && *size <= 8 && alignment && *alignment >= 0 && *alignment <= 8 && validText(name));
    const bool indirect = *kind == static_cast<std::int32_t>(NativeTypeKind::Pointer) ||
                          *kind == static_cast<std::int32_t>(NativeTypeKind::LValueReference);
    fields.requireFields(indirect ? 5 : 4);
    NativeTypeDescription type{.kind = static_cast<NativeTypeKind>(*kind),
                               .isConst = !indirect && name.starts_with("const "),
                               .size = static_cast<std::uint64_t>(*size),
                               .alignment = static_cast<std::uint64_t>(*alignment),
                               .spelling = std::string(name)};
    if (type.kind == NativeTypeKind::Pointer || type.kind == NativeTypeKind::LValueReference)
    {
        require(allowIndirection);
        auto pointee = readType(json, fields[4], declarations, false);
        if (!pointee)
        {
            return std::unexpected(std::move(pointee.error()));
        }
        if (declarations.shapes.size() == kMaximumNativeTypeShapes)
        {
            return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
        }
        type.shape = static_cast<std::uint32_t>(declarations.shapes.size());
        declarations.shapes.push_back({.element = std::move(*pointee)});
    }
    return type;
}

std::expected<void, NativeHeaderError> preparedType(const NativeTypeDescription& type,
                                                    const NativeDeclarationSet& declarations,
                                                    std::span<std::uint8_t> used,
                                                    bool allowVoid,
                                                    bool element = false)
{
    require(!type.isVolatile && !type.isPlainData && type.declarationIdentity.empty() && type.pointeeSpelling.empty() &&
            (element || !type.isConst));
    if (type.kind != NativeTypeKind::Pointer && type.kind != NativeTypeKind::LValueReference)
    {
        require(type.isConst == type.spelling.starts_with("const "));
    }
    if (type.kind == NativeTypeKind::Pointer || type.kind == NativeTypeKind::LValueReference)
    {
        require(!element && type.shape < declarations.shapes.size());
        const auto& shape = declarations.shapes[type.shape];
        require(shape.kind == NativeTypeShapeKind::Indirection);
        used[type.shape] = 1;
        if (auto checked = preparedType(shape.element, declarations, used, false, true); !checked)
        {
            return checked;
        }
        auto spelling = std::string_view(type.spelling);
        consume(spelling, shape.element.spelling);
        consume(spelling, type.kind == NativeTypeKind::Pointer ? " *" : " &");
        require(spelling.empty());
        require(type.kind == NativeTypeKind::Pointer
                    ? (type.size == 4 || type.size == 8) && type.alignment == type.size
                    : type.size == shape.element.size && type.alignment == shape.element.alignment);
    }
    else if (element && (type.kind == NativeTypeKind::PlainChar || type.kind == NativeTypeKind::WideCharacter))
    {
        require(type.shape == kInvalidNativeTypeShape);
        auto spelling = std::string_view(type.spelling);
        if (type.isConst)
        {
            consume(spelling, "const ");
        }
        require(type.kind == NativeTypeKind::PlainChar
                    ? spelling == "char" && type.size == 1 && type.alignment == 1
                    : ((spelling == "char16_t" && type.size == 2) ||
                       (spelling == "wchar_t" && (type.size == 2 || type.size == 4))) &&
                          type.alignment == type.size);
    }
    else
    {
        require(type.shape == kInvalidNativeTypeShape);
        return scalarType(type, allowVoid);
    }
    return {};
}

void identify(NativeDeclaration& declaration)
{
    declaration.kind = NativeDeclarationKind::Function;
    declaration.callingConvention = 1;
    declaration.externalLinkage = true;
    declaration.type.kind = NativeTypeKind::Function;
    auto& prototype = declaration.type.spelling;
    prototype = declaration.result.spelling;
    prototype += " (";
    for (std::size_t index = 0; index < declaration.parameters.size(); ++index)
    {
        if (index != 0)
        {
            prototype += ", ";
        }
        prototype += declaration.parameters[index].spelling;
    }
    prototype += ')';
    declaration.canonicalIdentity = declaration.qualifiedName + ':' + prototype;
    // A static connection uses an exact declaration key, never a mangled linker
    // symbol. This legacy metadata slot remains nonempty for shared verification.
    declaration.mangledName = declaration.canonicalIdentity;
}

std::expected<void, NativeHeaderError> validate(const PreparedNativeHeader& header)
{
    require(validText(header.target));
    const auto hexadecimal = [](char value)
    {
        return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
    };
    require(std::ranges::all_of(header.headerHash, hexadecimal) &&
            std::ranges::all_of(header.configurationHash, hexadecimal));
    const auto valid = validateNativeDeclarations(header.declarations);
    if (!valid)
    {
        return valid;
    }
    const bool ownedResults =
        header.connection && std::ranges::any_of(header.connection->results,
                                                 [](const auto& result)
                                                 {
                                                     return result.ownership == NativeReturnOwnership::Owned;
                                                 });
    // Share the existing coverage allocation. The connection verifier marks
    // exact release declarations while using its own already-built release index.
    std::vector<std::uint8_t> coverage(header.declarations.shapes.size() +
                                       (ownedResults ? header.declarations.declarations.size() : 0));
    const auto used = std::span(coverage).first(header.declarations.shapes.size());
    const auto releaseDeclarations = std::span(coverage).subspan(header.declarations.shapes.size());
    if (header.connection)
    {
        const auto connection =
            validateNativeConnection(*header.connection, header.target, header.declarations, releaseDeclarations);
        if (!connection)
        {
            return connection;
        }
    }
    std::vector<std::string_view> identities;
    identities.reserve(header.declarations.declarations.size());
    for (const auto& declaration : header.declarations.declarations)
    {
        require(declaration.kind == NativeDeclarationKind::Function && declaration.externalLinkage &&
                declaration.callingConvention == 1 && !declaration.variadic && validText(declaration.qualifiedName) &&
                validText(declaration.canonicalIdentity));
        // Validate borrowed fragments directly: no temporary NativeBinding,
        // parameter-string copies or per-function signature allocation.
        auto name = std::string_view(declaration.qualifiedName);
        for (;;)
        {
            const auto separator = name.find("::");
            require(isCanonicalHostIdentifier(name.substr(0, separator)));
            if (separator == std::string_view::npos)
            {
                break;
            }
            name.remove_prefix(separator + 2);
        }
        auto identity = std::string_view(declaration.canonicalIdentity);
        consume(identity, declaration.qualifiedName);
        consume(identity, ":");
        std::span<const NativeConnectionParameter> contracts;
        bool textResult = false;
        if (header.connection)
        {
            const auto key = [](const NativeConnectionFunction& function)
            {
                return std::tie(function.name, function.prototype);
            };
            const auto desired = std::tie(declaration.qualifiedName, declaration.type.spelling);
            const auto found = std::ranges::lower_bound(header.connection->functions, desired, {}, key);
            if (found != header.connection->functions.end() && key(*found) == desired)
            {
                contracts =
                    std::span(header.connection->parameters).subspan(found->parameterOffset, found->parameterCount);
                textResult = found->result != std::numeric_limits<std::uint32_t>::max();
            }
        }
        require(declaration.result.kind != NativeTypeKind::LValueReference &&
                textResult == (declaration.result.kind == NativeTypeKind::Pointer));
        if (auto checked = preparedType(declaration.result, header.declarations, used, true); !checked)
        {
            return checked;
        }
        consume(identity, declaration.result.spelling);
        consume(identity, " (");
        const auto declarationIndex = static_cast<std::size_t>(&declaration - header.declarations.declarations.data());
        const bool release = !releaseDeclarations.empty() && releaseDeclarations[declarationIndex] != 0;
        for (std::size_t index = 0; index < declaration.parameters.size(); ++index)
        {
            if (index != 0)
            {
                consume(identity, ", ");
            }
            const auto& parameter = declaration.parameters[index];
            if (auto checked = preparedType(parameter, header.declarations, used, false); !checked)
            {
                return checked;
            }
            if (parameter.kind == NativeTypeKind::Pointer || parameter.kind == NativeTypeKind::LValueReference)
            {
                require(contracts.size() == declaration.parameters.size() || release);
            }
            consume(identity, parameter.spelling);
        }
        consume(identity, ")");
        require(identity.empty());
        identities.push_back(declaration.canonicalIdentity);
    }
    std::ranges::sort(identities);
    require(std::ranges::adjacent_find(identities) == identities.end());
    require(std::ranges::all_of(used,
                                [](std::uint8_t value)
                                {
                                    return value != 0;
                                }));
    return {};
}

void writeType(std::string& output, const NativeTypeDescription& type, const NativeDeclarationSet& declarations)
{
    output += "{\"kind\":" + std::to_string(static_cast<std::uint32_t>(type.kind)) + ",\"spelling\":";
    appendJsonString(output, type.spelling);
    output += ",\"size\":" + std::to_string(type.size) + ",\"alignment\":" + std::to_string(type.alignment);
    if (type.shape != kInvalidNativeTypeShape)
    {
        output += ",\"element\":";
        writeType(output, declarations.shapes[type.shape].element, declarations);
    }
    output += '}';
}

bool writeConnection(std::string& output, const NativeConnection& connection)
{
    const auto start = output.size();
    output += "{\"schema\":1,\"target\":";
    appendJsonString(output, connection.target);
    output += ",\"functions\":[";
    for (std::size_t index = 0; index < connection.functions.size(); ++index)
    {
        if (index != 0)
        {
            output += ',';
        }
        const auto& function = connection.functions[index];
        output += "{\"name\":";
        appendJsonString(output, function.name);
        output += ",\"prototype\":";
        appendJsonString(output, function.prototype);
        output += ",\"executor\":\"caller\",\"parameters\":[";
        for (std::size_t parameter = 0; parameter < function.parameterCount; ++parameter)
        {
            if (parameter != 0)
            {
                output += ',';
            }
            const auto& contract = connection.parameters[function.parameterOffset + parameter];
            switch (contract.kind)
            {
            case NativeConnectionKind::Scalar:
                output += "{\"kind\":\"scalar\"}";
                break;
            case NativeConnectionKind::Length:
                output += "{\"kind\":\"length\",\"source\":" + std::to_string(contract.source) + '}';
                break;
            case NativeConnectionKind::Text:
                output += "{\"kind\":\"text\",\"lifetime\":\"call\",\"encoding\":";
                appendJsonString(output, contract.encoding == NativeConnectionEncoding::Utf8 ? "utf8" : "utf16");
                output += ",\"extent\":";
                appendJsonString(output, contract.terminated ? "nul" : "length");
                output += '}';
                break;
            case NativeConnectionKind::Reference:
            case NativeConnectionKind::Buffer:
                output += "{\"kind\":";
                appendJsonString(output, contract.kind == NativeConnectionKind::Reference ? "reference" : "buffer");
                output += ",\"lifetime\":\"call\",\"access\":";
                switch (contract.access)
                {
                case NativeConnectionAccess::Read:
                    appendJsonString(output, "read");
                    break;
                case NativeConnectionAccess::ReadWrite:
                    appendJsonString(output, "read-write");
                    break;
                case NativeConnectionAccess::Write:
                    appendJsonString(output, "write");
                    break;
                }
                output += '}';
                break;
            }
        }
        output += "],\"result\":";
        if (function.result == std::numeric_limits<std::uint32_t>::max())
        {
            output += "{\"kind\":\"scalar\"}";
        }
        else
        {
            const auto& result = connection.results[function.result];
            output += "{\"kind\":\"text\",\"lifetime\":\"copy\",\"encoding\":";
            appendJsonString(output, result.encoding == NativeConnectionEncoding::Utf8 ? "utf8" : "utf16");
            output += ",\"extent\":";
            appendJsonString(output,
                             result.lengthParameter == (+std::numeric_limits<std::uint16_t>::max()) ? "nul" : "length");
            output += ",\"ownership\":";
            appendJsonString(output, result.ownership == NativeReturnOwnership::Borrowed ? "borrowed" : "owned");
            output += ",\"maximumCodeUnits\":" + std::to_string(result.maximumCodeUnits);
            if (result.lengthParameter != (+std::numeric_limits<std::uint16_t>::max()))
            {
                output += ",\"lengthParameter\":" + std::to_string(result.lengthParameter);
            }
            if (result.ownership == NativeReturnOwnership::Owned)
            {
                output += ",\"release\":{\"name\":";
                appendJsonString(output, result.releaseName);
                output += ",\"prototype\":";
                appendJsonString(output, result.releasePrototype);
                output += '}';
            }
            output += '}';
        }
        output += '}';
        if (output.size() - start > kMaximumNativeConnectionBytes)
        {
            return false;
        }
    }
    output += "]}";
    return output.size() - start <= kMaximumNativeConnectionBytes;
}
}

std::expected<std::array<char, 64>, NativeHeaderError> nativeHeaderHash(const std::filesystem::path& path) noexcept
{
    return contain<std::array<char, 64>>(
        [&]() -> std::expected<std::array<char, 64>, NativeHeaderError>
        {
            std::ifstream input(path, std::ios::binary);
            if (!input)
            {
                return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::MissingPath});
            }
            Sha256 hash;
            std::array<char, 8192> bytes;
            std::size_t size = 0;
            while (input)
            {
                input.read(bytes.data(), bytes.size());
                const auto count = static_cast<std::size_t>(input.gcount());
                if (count > kMaximumHeaderBytes - size)
                {
                    return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
                }
                size += count;
                hash.append(std::as_bytes(std::span(bytes).first(count)));
            }
            if (input.bad() || !input.eof())
            {
                return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::InvalidPath});
            }
            return hash.finish();
        });
}

std::array<char, 64> nativeConfigurationHash(const NativeHeaderConfiguration& header) noexcept
{
    Sha256 hash;
    const auto number = [&](std::uint64_t value)
    {
        std::array<std::byte, 8> bytes;
        for (std::size_t index = 0; index < bytes.size(); ++index)
        {
            bytes[index] = static_cast<std::byte>(value >> (index * 8));
        }
        hash.append(bytes);
    };
    const auto text = [&](std::string_view value)
    {
        number(value.size());
        hash.append(std::as_bytes(std::span(value)));
    };
    text("Litrity prepared native configuration 5");
    text(header.include);
    text(header.path);
    text(nativeHeaderProvider(header));
    for (const auto* paths : {&header.includeDirectories, &header.systemIncludeDirectories})
    {
        number(paths->size());
        for (const auto& path : *paths)
        {
            text(path);
        }
    }
    number(header.definitions.size());
    for (const auto& definition : header.definitions)
    {
        text(definition.name);
        text(definition.value);
    }
    return hash.finish();
}

std::expected<void, NativeHeaderError> validatePreparedNativeHeader(const PreparedNativeHeader& header) noexcept
{
    return contain<void>(
        [&]() -> std::expected<void, NativeHeaderError>
        {
            return validate(header);
        });
}

std::expected<void, NativeHeaderError> inferNativeTypeContracts(PreparedNativeHeader& header) noexcept
{
    return contain<void>(
        [&]() -> std::expected<void, NativeHeaderError>
        {
            const auto declarations = validateNativeDeclarations(header.declarations);
            if (!declarations)
            {
                return declarations;
            }
            std::optional<NativeConnection> connection;
            for (const auto& declaration : header.declarations.declarations)
            {
                const auto unsupported = [&](std::string_view detail)
                {
                    return std::unexpected(
                        NativeHeaderError{.kind = NativeHeaderErrorKind::HeaderRejected,
                                          .detail = declaration.qualifiedName + ": " + std::string(detail)});
                };
                if (declaration.result.kind == NativeTypeKind::Pointer ||
                    declaration.result.kind == NativeTypeKind::LValueReference ||
                    declaration.result.kind == NativeTypeKind::RValueReference)
                {
                    return unsupported("native returned indirection has no type-determined lifetime or ownership");
                }
                if (auto checked = scalarType(declaration.result, true); !checked)
                {
                    return checked;
                }
                bool references = false;
                for (const auto& parameter : declaration.parameters)
                {
                    if (parameter.kind == NativeTypeKind::Pointer)
                    {
                        return unsupported("native pointer parameters have ambiguous extent, encoding or ownership; "
                                           "use scalar values or scalar references");
                    }
                    if (parameter.kind != NativeTypeKind::LValueReference)
                    {
                        require(!parameter.isConst && !parameter.isVolatile);
                        if (auto checked = scalarType(parameter, false); !checked)
                        {
                            return checked;
                        }
                        continue;
                    }
                    require(!parameter.isConst && !parameter.isVolatile &&
                            parameter.shape < header.declarations.shapes.size());
                    const auto& shape = header.declarations.shapes[parameter.shape];
                    require(shape.kind == NativeTypeShapeKind::Indirection && !shape.element.isVolatile &&
                            shape.element.shape == kInvalidNativeTypeShape);
                    if (auto checked = scalarType(shape.element, false); !checked)
                    {
                        return checked;
                    }
                    references = true;
                }
                if (!references)
                {
                    continue;
                }
                if (!connection)
                {
                    connection.emplace();
                    connection->target = header.target;
                }
                if (connection->functions.size() >= kMaximumNativeConnectionFunctions ||
                    declaration.parameters.size() > kMaximumNativeConnectionParameters - connection->parameters.size())
                {
                    return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
                }
                const auto offset = static_cast<std::uint32_t>(connection->parameters.size());
                for (const auto& parameter : declaration.parameters)
                {
                    NativeConnectionParameter contract;
                    if (parameter.kind == NativeTypeKind::LValueReference)
                    {
                        contract.kind = NativeConnectionKind::Reference;
                        contract.access = header.declarations.shapes[parameter.shape].element.isConst
                                              ? NativeConnectionAccess::Read
                                              : NativeConnectionAccess::ReadWrite;
                    }
                    connection->parameters.push_back(contract);
                }
                connection->functions.emplace_back(declaration.qualifiedName,
                                                   declaration.type.spelling,
                                                   offset,
                                                   static_cast<std::uint32_t>(declaration.parameters.size()));
            }
            if (connection)
            {
                std::ranges::sort(connection->functions,
                                  {},
                                  [](const NativeConnectionFunction& function)
                                  {
                                      return std::tie(function.name, function.prototype);
                                  });
                const auto valid = validateNativeConnection(*connection, header.target, header.declarations);
                if (!valid)
                {
                    return valid;
                }
            }
            header.connection = std::move(connection);
            return {};
        });
}

std::expected<std::string, NativeHeaderError> writePreparedNativeHeader(const PreparedNativeHeader& header) noexcept
{
    return contain<std::string>(
        [&]() -> std::expected<std::string, NativeHeaderError>
        {
            const auto valid = validate(header);
            if (!valid)
            {
                return std::unexpected(valid.error());
            }
            std::string output = "{\"schema\":4,\"target\":";
            appendJsonString(output, header.target);
            output += ",\"header_sha256\":";
            appendJsonString(output, std::string_view(header.headerHash.data(), header.headerHash.size()));
            output += ",\"configuration_sha256\":";
            appendJsonString(output,
                             std::string_view(header.configurationHash.data(), header.configurationHash.size()));
            output += ",\"functions\":[";
            for (std::size_t index = 0; index < header.declarations.declarations.size(); ++index)
            {
                const auto& declaration = header.declarations.declarations[index];
                if (index != 0)
                {
                    output += ',';
                }
                output += "{\"name\":";
                appendJsonString(output, declaration.qualifiedName);
                output += ",\"linkage\":";
                appendJsonString(output, declaration.languageLinkage == NativeLanguageLinkage::C ? "c" : "c++");
                output += ",\"result\":";
                writeType(output, declaration.result, header.declarations);
                output += ",\"parameters\":[";
                for (std::size_t parameter = 0; parameter < declaration.parameters.size(); ++parameter)
                {
                    if (parameter != 0)
                    {
                        output += ',';
                    }
                    writeType(output, declaration.parameters[parameter], header.declarations);
                }
                output += "]}";
                if (output.size() > kMaximumPreparedBytes)
                {
                    return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
                }
            }
            output += "],\"connection\":";
            if (header.connection)
            {
                if (!writeConnection(output, *header.connection))
                {
                    return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
                }
            }
            else
            {
                output += "null";
            }
            output += "}\n";
            if (output.size() > kMaximumPreparedBytes)
            {
                return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
            }
            return output;
        });
}

std::expected<PreparedNativeHeader, NativeHeaderError> readPreparedNativeHeader(std::string_view input) noexcept
{
    return contain<PreparedNativeHeader>(
        [&]() -> std::expected<PreparedNativeHeader, NativeHeaderError>
        {
            auto json = JsonDocument::parse(input, {.maximumBytes = kMaximumPreparedBytes});
            if (!json)
            {
                return std::unexpected(NativeHeaderError{
                    .kind = json.error() == JsonError::OutOfMemory     ? NativeHeaderErrorKind::OutOfMemory
                            : json.error() == JsonError::ResourceLimit ? NativeHeaderErrorKind::ResourceLimitExceeded
                                                                       : NativeHeaderErrorKind::InvalidConfiguration});
            }
            const ObjectFields fields(
                *json,
                0,
                std::array<std::string_view, 6>{
                    "schema", "target", "header_sha256", "configuration_sha256", "functions", "connection"});
            fields.requireFields();
            if (json->integer(fields[0]) != 4)
            {
                return std::unexpected(NativeHeaderError{
                    .kind = NativeHeaderErrorKind::InvalidConfiguration,
                    .detail =
                        "unsupported prepared Native schema; regenerate verified metadata with function language linkage"});
            }
            PreparedNativeHeader header;
            header.target = json->string(fields[1]);
            const auto hash = json->string(fields[2]);
            require(hash.size() == header.headerHash.size());
            std::ranges::copy(hash, header.headerHash.begin());
            const auto configuration = json->string(fields[3]);
            require(configuration.size() == header.configurationHash.size());
            std::ranges::copy(configuration, header.configurationHash.begin());
            const auto functions = fields[4];
            require(json->is(functions, JsonKind::Array));
            std::size_t count = 0;
            for (auto id = json->first(functions); id != kNoJson; id = json->next(functions, id))
            {
                if (++count > kMaximumNativeDeclarations)
                {
                    return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
                }
            }
            header.declarations.declarations.reserve(count);
            for (auto id = json->first(functions); id != kNoJson; id = json->next(functions, id))
            {
                const ObjectFields function(
                    *json, id, std::array<std::string_view, 4>{"name", "linkage", "result", "parameters"});
                const auto linkage = json->string(function[1]);
                if (linkage != "c" && linkage != "c++")
                {
                    return std::unexpected(NativeHeaderError{
                        .kind = NativeHeaderErrorKind::InvalidConfiguration,
                        .detail = "Native function requires explicit linkage c or c++; regenerate verified metadata"});
                }
                function.requireFields();
                auto& declaration = header.declarations.declarations.emplace_back();
                declaration.qualifiedName = json->string(function[0]);
                declaration.languageLinkage = linkage == "c" ? NativeLanguageLinkage::C : NativeLanguageLinkage::Cpp;
                auto resultType = readType(*json, function[2], header.declarations, true);
                if (!resultType)
                {
                    return std::unexpected(std::move(resultType.error()));
                }
                declaration.result = std::move(*resultType);
                const auto parameters = function[3];
                require(json->is(parameters, JsonKind::Array));
                count = 0;
                for (auto parameter = json->first(parameters); parameter != kNoJson;
                     parameter = json->next(parameters, parameter))
                {
                    if (++count > kMaximumNativeParameters)
                    {
                        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
                    }
                }
                declaration.parameters.reserve(count);
                for (auto parameter = json->first(parameters); parameter != kNoJson;
                     parameter = json->next(parameters, parameter))
                {
                    auto parameterType = readType(*json, parameter, header.declarations, true);
                    if (!parameterType)
                    {
                        return std::unexpected(std::move(parameterType.error()));
                    }
                    declaration.parameters.push_back(std::move(*parameterType));
                }
                identify(declaration);
            }
            const auto connection = fields[5];
            if (!json->is(connection, JsonKind::Null))
            {
                auto parsed = readNativeConnection(*json, connection);
                if (!parsed)
                {
                    return std::unexpected(std::move(parsed.error()));
                }
                header.connection.emplace(std::move(*parsed));
            }
            const auto valid = validate(header);
            if (!valid)
            {
                return std::unexpected(valid.error());
            }
            return header;
        });
}

std::expected<PreparedNativeHeader, NativeHeaderError> loadPreparedNativeHeader(const std::filesystem::path& manifest,
                                                                                const NativeHeaderConfiguration& header,
                                                                                std::string_view target) noexcept
{
    return contain<PreparedNativeHeader>(
        [&]() -> std::expected<PreparedNativeHeader, NativeHeaderError>
        {
            const auto metadataPath = resolveNativeHeaderPath(manifest, header.preparedMetadataPath);
            const auto headerPath = resolveNativeHeaderPath(manifest, header.path);
            if (!metadataPath || !headerPath)
            {
                return std::unexpected(!metadataPath ? metadataPath.error() : headerPath.error());
            }
            std::ifstream input(*metadataPath, std::ios::binary);
            if (!input)
            {
                return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::MissingPath});
            }
            std::string bytes;
            std::array<char, 8192> chunk;
            while (input)
            {
                input.read(chunk.data(), chunk.size());
                const auto count = static_cast<std::size_t>(input.gcount());
                if (count > kMaximumPreparedBytes - bytes.size())
                {
                    return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
                }
                bytes.append(chunk.data(), count);
            }
            if (input.bad() || !input.eof())
            {
                return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::InvalidPath});
            }
            auto prepared = readPreparedNativeHeader(bytes);
            if (!prepared)
            {
                return std::unexpected(prepared.error());
            }
            const auto hash = nativeHeaderHash(*headerPath);
            if (!hash)
            {
                return std::unexpected(hash.error());
            }
            require(prepared->target == target && prepared->headerHash == *hash &&
                    prepared->configurationHash == nativeConfigurationHash(header));
            return std::move(*prepared);
        });
}
}
