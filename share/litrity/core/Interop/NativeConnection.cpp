#include "Interop/NativeConnection.h"
#include "Interop/NativeBindings.h"
#include "Interop/NativeBindingFailure.h"
#include "Runtime/UnicodeCore.h"
#include "Support/Json.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <fstream>
#include <new>
#include <optional>
#include <stdexcept>
#include <tuple>
#include <cstdint>
#include <limits>

namespace litrity::interop
{
namespace
{
NativeHeaderError invalid(std::string_view reason)
{
    return {.kind = NativeHeaderErrorKind::InvalidConfiguration,
            .code = DiagnosticCode::NativeBindingMetadataConflict,
            .detail = std::string(reason)};
}

template <class T, class Operation> std::expected<T, NativeHeaderError> contain(Operation&& operation) noexcept
{
    try
    {
        return operation();
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::OutOfMemory});
    }
    catch (const std::length_error&)
    {
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
    }
    catch (const runtime::OperationFailure& failure)
    {
        switch (failure.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::OutOfMemory});
        case runtime::OperationFailureKind::ResourceLimit:
            return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
        default:
            return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::InternalFailure});
        }
    }
    catch (...)
    {
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::InternalFailure});
    }
}

template <std::size_t Size>
std::optional<std::array<JsonId, Size>>
fields(const JsonDocument& json, JsonId object, const std::array<std::string_view, Size>& names) noexcept
{
    static_assert(Size <= 16);
    if (!json.is(object, JsonKind::Object))
    {
        return std::nullopt;
    }
    std::array<JsonId, Size> result;
    result.fill(kNoJson);
    for (auto key = json.first(object); key != kNoJson;)
    {
        const auto found = std::ranges::find(names, json.string(key));
        if (found == names.end())
        {
            return std::nullopt;
        }
        const auto index = static_cast<std::size_t>(found - names.begin());
        if (result[index] != kNoJson)
        {
            return std::nullopt;
        }
        result[index] = json.next(object, key);
        key = json.next(object, result[index]);
    }
    return result;
}

bool text(const JsonDocument& json, JsonId id) noexcept
{
    const auto value = json.string(id);
    return json.is(id, JsonKind::String) && !value.empty() && value.find('\0') == std::string_view::npos &&
           value.find_first_of("\r\n") == std::string_view::npos;
}

std::expected<std::optional<NativeConnectionResult>, NativeHeaderError> returned(const JsonDocument& json,
                                                                                 JsonId object)
{
    if (json.string(json.member(object, "kind")) == "scalar")
    {
        constexpr std::array<std::string_view, 1> names{"kind"};
        if (!fields(json, object, names))
        {
            return std::unexpected(invalid("invalid scalar result contract"));
        }
        return std::nullopt;
    }
    constexpr std::array<std::string_view, 8> names{
        "kind", "encoding", "extent", "ownership", "lifetime", "maximumCodeUnits", "release", "lengthParameter"};
    const auto values = fields(json, object, names);
    if (!values)
    {
        return std::unexpected(invalid("invalid native text result contract"));
    }
    const auto& ids = *values;
    const auto maximum = json.integer(ids[5]);
    const auto extent = json.string(ids[2]);
    const auto length = json.integer(ids[7]);
    if (json.string(ids[0]) != "text" || (json.string(ids[1]) != "utf8" && json.string(ids[1]) != "utf16") ||
        (extent != "nul" && extent != "length") || json.string(ids[4]) != "copy" || !maximum || *maximum <= 0 ||
        (extent == "nul" ? ids[7] != kNoJson : !length || *length < 0 || *length >= kMaximumNativeParameters) ||
        static_cast<std::uint32_t>(*maximum) > kMaximumNativeReturnCodeUnits)
    {
        return std::unexpected(
            invalid("native text result requires explicit UTF-8/UTF-16, lifetime and readable bound"));
    }
    constexpr std::array<std::string_view, 2> ownershipNames{"borrowed", "owned"};
    const auto ownership = std::ranges::find(ownershipNames, json.string(ids[3]));
    if (ownership == ownershipNames.end())
    {
        return std::unexpected(invalid("native text result requires explicit ownership"));
    }
    NativeConnectionResult result{
        .ownership = static_cast<NativeReturnOwnership>(1 + (ownership - ownershipNames.begin())),
        .encoding = json.string(ids[1]) == "utf16" ? NativeConnectionEncoding::Utf16 : NativeConnectionEncoding::Utf8,
        .lengthParameter =
            static_cast<std::uint16_t>(extent == "length" ? *length : (+std::numeric_limits<std::uint16_t>::max())),
        .maximumCodeUnits = static_cast<std::uint32_t>(*maximum)};
    switch (result.ownership)
    {
    case NativeReturnOwnership::Borrowed:
        if (ids[6] != kNoJson)
        {
            return std::unexpected(invalid("borrowed native text result cannot select a release function"));
        }
        break;
    case NativeReturnOwnership::Owned:
    {
        constexpr std::array<std::string_view, 2> releaseNames{"name", "prototype"};
        const auto release = fields(json, ids[6], releaseNames);
        if (!release || !text(json, (*release)[0]) || !text(json, (*release)[1]))
        {
            return std::unexpected(invalid("owned native text result requires an exact release function"));
        }
        result.releaseName = json.string((*release)[0]);
        result.releasePrototype = json.string((*release)[1]);
        break;
    }
    default:
        return std::unexpected(invalid("native text result requires explicit ownership"));
    }
    return result;
}

std::optional<NativeConnectionAccess> access(std::string_view name) noexcept
{
    constexpr std::array<std::string_view, 3> names{"read", "read-write", "write"};
    const auto found = std::ranges::find(names, name);
    return found == names.end() ? std::nullopt
                                : std::optional(static_cast<NativeConnectionAccess>(found - names.begin()));
}

std::optional<NativeConnectionParameter> parameter(const JsonDocument& json, JsonId object) noexcept
{
    constexpr std::array<std::string_view, 6> names{"kind", "lifetime", "access", "encoding", "extent", "source"};
    const auto values = fields(json, object, names);
    if (!values)
    {
        return std::nullopt;
    }
    const auto& ids = *values;
    constexpr std::array<std::string_view, 5> kinds{"scalar", "reference", "text", "buffer", "length"};
    const auto kind = std::ranges::find(kinds, json.string(ids[0]));
    if (kind == kinds.end())
    {
        return std::nullopt;
    }
    NativeConnectionParameter result{.kind = static_cast<NativeConnectionKind>(kind - kinds.begin())};
    switch (result.kind)
    {
    case NativeConnectionKind::Scalar:
        if (std::ranges::any_of(std::span(ids).subspan(1),
                                [](JsonId id)
                                {
                                    return id != kNoJson;
                                }))
        {
            return std::nullopt;
        }
        break;
    case NativeConnectionKind::Length:
    {
        const auto source = json.integer(ids[5]);
        if (!source || *source < 0 || ids[1] != kNoJson || ids[2] != kNoJson || ids[3] != kNoJson || ids[4] != kNoJson)
        {
            return std::nullopt;
        }
        result.source = static_cast<std::uint32_t>(*source);
        break;
    }
    case NativeConnectionKind::Reference:
    case NativeConnectionKind::Buffer:
    {
        const auto mode = access(json.string(ids[2]));
        if (!mode || json.string(ids[1]) != "call" || ids[3] != kNoJson || ids[4] != kNoJson || ids[5] != kNoJson)
        {
            return std::nullopt;
        }
        result.access = *mode;
        break;
    }
    case NativeConnectionKind::Text:
    {
        constexpr std::array<std::string_view, 2> encodings{"utf8", "utf16"};
        const auto encoding = std::ranges::find(encodings, json.string(ids[3]));
        const auto extent = json.string(ids[4]);
        if (encoding == encodings.end() || (extent != "nul" && extent != "length") || json.string(ids[1]) != "call" ||
            ids[2] != kNoJson || ids[5] != kNoJson)
        {
            return std::nullopt;
        }
        result.encoding = static_cast<NativeConnectionEncoding>(1 + encoding - encodings.begin());
        result.terminated = extent == "nul";
        break;
    }
    }
    return result;
}

bool validLengths(std::span<const NativeConnectionParameter> parameters)
{
    std::bitset<kMaximumNativeParameters> lengths;
    if (parameters.size() > lengths.size())
    {
        return false;
    }
    for (const auto& value : parameters)
    {
        auto expected = NativeConnectionParameter{.kind = value.kind};
        switch (value.kind)
        {
        case NativeConnectionKind::Scalar:
            break;
        case NativeConnectionKind::Reference:
        case NativeConnectionKind::Buffer:
            if (value.access > NativeConnectionAccess::Write)
            {
                return false;
            }
            expected.access = value.access;
            break;
        case NativeConnectionKind::Text:
            if (value.encoding != NativeConnectionEncoding::Utf8 && value.encoding != NativeConnectionEncoding::Utf16)
            {
                return false;
            }
            expected.encoding = value.encoding;
            expected.terminated = value.terminated;
            break;
        case NativeConnectionKind::Length:
            expected.source = value.source;
            break;
        default:
            return false;
        }
        if (value != expected)
        {
            return false;
        }
        if (value.kind != NativeConnectionKind::Length)
        {
            continue;
        }
        if (value.source >= parameters.size() || lengths.test(value.source))
        {
            return false;
        }
        const auto& source = parameters[value.source];
        if (source.kind != NativeConnectionKind::Buffer &&
            (source.kind != NativeConnectionKind::Text || source.terminated))
        {
            return false;
        }
        lengths.set(value.source);
    }
    for (std::size_t index = 0; index < parameters.size(); ++index)
    {
        const auto& value = parameters[index];
        if ((value.kind == NativeConnectionKind::Buffer ||
             (value.kind == NativeConnectionKind::Text && !value.terminated)) &&
            !lengths.test(index))
        {
            return false;
        }
    }
    return true;
}

bool scalar(const NativeTypeDescription& type, bool allowVoid)
{
    const auto result = nativeScalarType(type, allowVoid);
    if (!result)
    {
        detail::propagateNativeBindingFailure(result.error().kind);
    }
    return result.has_value();
}

bool returnedPointer(const NativeTypeDescription& type,
                     const NativeDeclarationSet& declarations,
                     NativeConnectionEncoding encoding) noexcept
{
    if (type.kind != NativeTypeKind::Pointer || type.isVolatile || (type.size != 4 && type.size != 8) ||
        type.alignment != type.size || type.shape >= declarations.shapes.size())
    {
        return false;
    }
    const auto& shape = declarations.shapes[type.shape];
    const auto& element = shape.element;
    if (shape.kind != NativeTypeShapeKind::Indirection || element.isVolatile)
    {
        return false;
    }
    switch (encoding)
    {
    case NativeConnectionEncoding::Utf8:
        return element.kind == NativeTypeKind::PlainChar && element.size == 1 && element.alignment == 1 &&
               element.spelling == (element.isConst ? "const char" : "char") &&
               type.spelling == (element.isConst ? "const char *" : "char *");
    case NativeConnectionEncoding::Utf16:
        return element.kind == NativeTypeKind::WideCharacter && element.size == 2 && element.alignment == 2 &&
               element.spelling == (element.isConst ? "const char16_t" : "char16_t") &&
               type.spelling == (element.isConst ? "const char16_t *" : "char16_t *");
    default:
        return false;
    }
}

bool validReturned(const NativeConnectionResult& result) noexcept
{
    if ((result.encoding != NativeConnectionEncoding::Utf8 && result.encoding != NativeConnectionEncoding::Utf16) ||
        result.maximumCodeUnits == 0 || result.maximumCodeUnits > kMaximumNativeReturnCodeUnits ||
        (result.lengthParameter != (+std::numeric_limits<std::uint16_t>::max()) &&
         result.lengthParameter >= kMaximumNativeParameters))
    {
        return false;
    }
    switch (result.ownership)
    {
    case NativeReturnOwnership::Borrowed:
        return result.releaseName.empty() && result.releasePrototype.empty();
    case NativeReturnOwnership::Owned:
        for (const auto& value : {std::string_view(result.releaseName), std::string_view(result.releasePrototype)})
        {
            if (value.empty() || value.size() > kMaximumNativeStringBytes ||
                value.find('\0') != std::string_view::npos || value.find_first_of("\r\n") != std::string_view::npos ||
                !unicode::isValidUtf8(value))
            {
                return false;
            }
        }
        return true;
    default:
        return false;
    }
}

bool matches(const NativeConnectionParameter& contract,
             const NativeTypeDescription& type,
             const NativeDeclarationSet& declarations)
{
    switch (contract.kind)
    {
    case NativeConnectionKind::Scalar:
        return scalar(type, false);
    case NativeConnectionKind::Length:
        return (type.kind == NativeTypeKind::SignedInteger || type.kind == NativeTypeKind::UnsignedInteger) &&
               scalar(type, false);
    default:
        break;
    }
    if (type.isVolatile || type.shape >= declarations.shapes.size() ||
        declarations.shapes[type.shape].kind != NativeTypeShapeKind::Indirection)
    {
        return false;
    }
    if (type.kind != NativeTypeKind::Pointer &&
        (type.kind != NativeTypeKind::LValueReference || contract.kind != NativeConnectionKind::Reference))
    {
        return false;
    }
    if (type.kind == NativeTypeKind::Pointer && ((type.size != 4 && type.size != 8) || type.alignment != type.size))
    {
        return false;
    }
    const auto& element = declarations.shapes[type.shape].element;
    if (element.isVolatile || element.isConst != (contract.access == NativeConnectionAccess::Read))
    {
        return false;
    }
    if (type.kind == NativeTypeKind::LValueReference &&
        (type.size != element.size || type.alignment != element.alignment))
    {
        return false;
    }
    switch (contract.kind)
    {
    case NativeConnectionKind::Reference:
    case NativeConnectionKind::Buffer:
        return scalar(element, false);
    case NativeConnectionKind::Text:
        switch (contract.encoding)
        {
        case NativeConnectionEncoding::Utf8:
            return element.kind == NativeTypeKind::PlainChar && element.size == 1 && element.spelling == "const char";
        case NativeConnectionEncoding::Utf16:
            return element.kind == NativeTypeKind::WideCharacter && element.size == 2 &&
                   (element.spelling == "const char16_t" || element.spelling == "const wchar_t");
        default:
            return false;
        }
    default:
        return false;
    }
}
}

std::expected<NativeConnection, NativeHeaderError> readNativeConnection(std::string_view input) noexcept
{
    return contain<NativeConnection>(
        [&]() -> std::expected<NativeConnection, NativeHeaderError>
        {
            auto json = JsonDocument::parse(input, {.maximumBytes = kMaximumNativeConnectionBytes});
            if (!json)
            {
                switch (json.error())
                {
                case JsonError::OutOfMemory:
                    return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::OutOfMemory});
                case JsonError::ResourceLimit:
                    return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
                default:
                    return std::unexpected(invalid("invalid native connection JSON"));
                }
            }
            return readNativeConnection(*json, 0);
        });
}

std::expected<NativeConnection, NativeHeaderError> readNativeConnection(const JsonDocument& json,
                                                                        std::uint32_t rootNode) noexcept
{
    return contain<NativeConnection>(
        [&]() -> std::expected<NativeConnection, NativeHeaderError>
        {
            if (json.raw(rootNode).size() > kMaximumNativeConnectionBytes)
            {
                return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
            }
            constexpr std::array<std::string_view, 3> rootNames{"schema", "target", "functions"};
            const auto root = fields(json, rootNode, rootNames);
            if (!root || json.integer((*root)[0]) != 1 || !text(json, (*root)[1]) ||
                !json.is((*root)[2], JsonKind::Array))
            {
                return std::unexpected(invalid("native connection requires schema 1, target and functions"));
            }
            NativeConnection result{.target = std::string(json.string((*root)[1]))};
            std::size_t totalParameters = 0;
            const auto functions = (*root)[2];
            std::size_t functionCount = 0;
            std::size_t resultCount = 0;
            for (auto id = json.first(functions); id != kNoJson; id = json.next(functions, id))
            {
                if (++functionCount > kMaximumNativeConnectionFunctions)
                {
                    return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
                }
                resultCount += json.string(json.member(json.member(id, "result"), "kind")) == "text";
                const auto parameters = json.member(id, "parameters");
                if (!json.is(parameters, JsonKind::Array))
                {
                    return std::unexpected(invalid("invalid native connection parameter array"));
                }
                std::size_t count = 0;
                for (auto value = json.first(parameters); value != kNoJson; value = json.next(parameters, value))
                {
                    if (++count > kMaximumNativeParameters || ++totalParameters > kMaximumNativeConnectionParameters)
                    {
                        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
                    }
                }
            }
            result.functions.reserve(functionCount);
            result.parameters.reserve(totalParameters);
            result.results.reserve(resultCount);
            for (auto id = json.first(functions); id != kNoJson; id = json.next(functions, id))
            {
                constexpr std::array<std::string_view, 5> functionNames{
                    "name", "prototype", "executor", "parameters", "result"};
                const auto function = fields(json, id, functionNames);
                if (!function || !text(json, (*function)[0]) || !text(json, (*function)[1]) ||
                    json.string((*function)[2]) != "caller" || !json.is((*function)[3], JsonKind::Array))
                {
                    return std::unexpected(invalid("invalid native connection function"));
                }
                auto resultContract = returned(json, (*function)[4]);
                if (!resultContract)
                {
                    return std::unexpected(std::move(resultContract.error()));
                }
                NativeConnectionFunction row{.name = std::string(json.string((*function)[0])),
                                             .prototype = std::string(json.string((*function)[1])),
                                             .parameterOffset = static_cast<std::uint32_t>(result.parameters.size())};
                if (*resultContract)
                {
                    row.result = static_cast<std::uint32_t>(result.results.size());
                    result.results.push_back(std::move(**resultContract));
                }
                const auto parameters = (*function)[3];
                for (auto value = json.first(parameters); value != kNoJson; value = json.next(parameters, value))
                {
                    const auto contract = parameter(json, value);
                    if (!contract)
                    {
                        return std::unexpected(invalid("invalid native connection parameter contract"));
                    }
                    result.parameters.push_back(*contract);
                    ++row.parameterCount;
                }
                if (!validLengths(std::span(result.parameters).subspan(row.parameterOffset, row.parameterCount)))
                {
                    return std::unexpected(invalid("native buffer/text length mapping must be unique and complete"));
                }
                result.functions.push_back(std::move(row));
            }
            const auto key = [](const NativeConnectionFunction& value)
            {
                return std::tie(value.name, value.prototype);
            };
            std::ranges::sort(result.functions, {}, key);
            for (std::size_t index = 1; index < result.functions.size(); ++index)
            {
                if (key(result.functions[index - 1]) == key(result.functions[index]))
                {
                    return std::unexpected(invalid("duplicate native connection function"));
                }
            }
            return result;
        });
}

std::expected<NativeConnection, NativeHeaderError> loadNativeConnection(const std::filesystem::path& manifest,
                                                                        std::string_view configuredPath,
                                                                        std::string_view target) noexcept
{
    return contain<NativeConnection>(
        [&]() -> std::expected<NativeConnection, NativeHeaderError>
        {
            auto path = resolveNativeHeaderPath(manifest, configuredPath);
            if (!path)
            {
                return std::unexpected(std::move(path.error()));
            }
            std::ifstream stream(*path, std::ios::binary);
            if (!stream)
            {
                return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::MissingPath,
                                                         .detail = "native connection file cannot be opened"});
            }
            std::string bytes;
            std::array<char, 4096> buffer;
            while (stream)
            {
                stream.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
                const auto count = static_cast<std::size_t>(stream.gcount());
                if (count > kMaximumNativeConnectionBytes - bytes.size())
                {
                    return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
                }
                bytes.append(buffer.data(), count);
            }
            if (stream.bad())
            {
                return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::MissingPath,
                                                         .detail = "native connection file cannot be read"});
            }
            if (bytes.empty())
            {
                std::error_code error;
                if (std::filesystem::is_directory(*path, error) || error)
                {
                    return std::unexpected(
                        NativeHeaderError{.kind = NativeHeaderErrorKind::MissingPath,
                                          .detail = "native connection path is not a readable file"});
                }
            }
            auto connection = readNativeConnection(bytes);
            if (connection && (target.empty() || connection->target != target))
            {
                return std::unexpected(invalid("native connection target does not match header analysis"));
            }
            return connection;
        });
}

std::expected<void, NativeHeaderError> validateNativeConnection(const NativeConnection& connection,
                                                                std::string_view target,
                                                                const NativeDeclarationSet& declarations,
                                                                std::span<std::uint8_t> releaseDeclarations) noexcept
{
    return contain<void>(
        [&]() -> std::expected<void, NativeHeaderError>
        {
            if (target.empty() || connection.target != target ||
                (!releaseDeclarations.empty() && releaseDeclarations.size() != declarations.declarations.size()))
            {
                return std::unexpected(invalid("native connection target does not match header analysis"));
            }
            if (connection.functions.size() > kMaximumNativeConnectionFunctions ||
                connection.parameters.size() > kMaximumNativeConnectionParameters ||
                connection.results.size() > connection.functions.size() ||
                declarations.declarations.size() > kMaximumNativeDeclarations ||
                declarations.shapes.size() > kMaximumNativeTypeShapes)
            {
                return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
            }
            if (connection.functions.empty())
            {
                std::ranges::fill(releaseDeclarations, std::uint8_t{0});
                return {};
            }
            const auto key = [](const NativeConnectionFunction& value)
            {
                return std::tie(value.name, value.prototype);
            };
            std::size_t totalParameters = 0;
            std::bitset<kMaximumNativeConnectionFunctions> resultRows;
            for (std::size_t index = 0; index < connection.functions.size(); ++index)
            {
                const auto& contract = connection.functions[index];
                if (index != 0 && key(connection.functions[index - 1]) >= key(contract))
                {
                    return std::unexpected(invalid("native connection functions must have unique canonical order"));
                }
                if (contract.parameterCount > kMaximumNativeParameters ||
                    contract.parameterCount > kMaximumNativeConnectionParameters - totalParameters)
                {
                    return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
                }
                totalParameters += contract.parameterCount;
                if (contract.parameterOffset > connection.parameters.size() ||
                    contract.parameterCount > connection.parameters.size() - contract.parameterOffset)
                {
                    return std::unexpected(invalid("invalid native connection parameter range"));
                }
                const auto parameters =
                    std::span(connection.parameters).subspan(contract.parameterOffset, contract.parameterCount);
                if (!validLengths(parameters))
                {
                    return std::unexpected(invalid("invalid native connection length or parameter contract"));
                }
                if (contract.result != std::numeric_limits<std::uint32_t>::max())
                {
                    if (contract.result >= connection.results.size() || resultRows.test(contract.result) ||
                        !validReturned(connection.results[contract.result]))
                    {
                        return std::unexpected(invalid("invalid native result contract or table ownership"));
                    }
                    const auto length = connection.results[contract.result].lengthParameter;
                    if (length != (+std::numeric_limits<std::uint16_t>::max()) &&
                        (length >= parameters.size() || parameters[length].kind != NativeConnectionKind::Reference ||
                         parameters[length].access == NativeConnectionAccess::Read))
                    {
                        return std::unexpected(invalid("native result length must name a writable reference"));
                    }
                    resultRows.set(contract.result);
                }
            }
            if (resultRows.count() != connection.results.size())
            {
                return std::unexpected(invalid("native result contract has no owning function"));
            }
            struct ReleaseLookup
            {
                const NativeConnectionResult* contract;
                const NativeDeclaration* declaration = nullptr;
            };
            const auto releaseKey = [](const ReleaseLookup& value)
            {
                return std::tie(value.contract->releaseName, value.contract->releasePrototype);
            };
            std::vector<ReleaseLookup> releases;
            releases.reserve(static_cast<std::size_t>(std::ranges::count(
                connection.results, NativeReturnOwnership::Owned, &NativeConnectionResult::ownership)));
            for (const auto& result : connection.results)
            {
                if (result.ownership == NativeReturnOwnership::Owned)
                {
                    releases.push_back({&result});
                }
            }
            std::ranges::sort(releases, {}, releaseKey);
            const auto duplicateReleases =
                std::ranges::unique(releases,
                                    [&](const ReleaseLookup& left, const ReleaseLookup& right)
                                    {
                                        return releaseKey(left) == releaseKey(right);
                                    });
            releases.erase(duplicateReleases.begin(), duplicateReleases.end());
            // The contract table is already sorted. Scan declarations once and
            // retain matched identities. The sparse release index avoids a
            // separate full-header scan for every owned result.
            std::vector<const NativeDeclaration*> seen(connection.functions.size());
            for (const auto& declaration : declarations.declarations)
            {
                const auto declarationIndex = static_cast<std::size_t>(&declaration - declarations.declarations.data());
                if (declaration.kind != NativeDeclarationKind::Function)
                {
                    if (!releaseDeclarations.empty())
                    {
                        releaseDeclarations[declarationIndex] = 0;
                    }
                    continue;
                }
                const auto declarationKey = std::tie(declaration.qualifiedName, declaration.type.spelling);
                const auto release = std::ranges::lower_bound(releases, declarationKey, {}, releaseKey);
                const bool isRelease = release != releases.end() && releaseKey(*release) == declarationKey;
                if (!releaseDeclarations.empty())
                {
                    releaseDeclarations[declarationIndex] = isRelease;
                }
                if (isRelease)
                {
                    const auto* prior = release->declaration;
                    if (declaration.canonicalIdentity.empty() || declaration.mangledName.empty() ||
                        declaration.type.kind != NativeTypeKind::Function || !declaration.externalLinkage ||
                        declaration.variadic ||
                        (declaration.callingConvention != 1 && declaration.callingConvention != 10) ||
                        declaration.result.kind != NativeTypeKind::Void || !scalar(declaration.result, true) ||
                        declaration.parameters.size() != 1 ||
                        !returnedPointer(declaration.parameters[0], declarations, release->contract->encoding) ||
                        (prior && (declaration.canonicalIdentity != prior->canonicalIdentity ||
                                   declaration.mangledName != prior->mangledName ||
                                   declaration.callingConvention != prior->callingConvention ||
                                   declaration.parameters[0].spelling != prior->parameters[0].spelling ||
                                   declaration.parameters[0].size != prior->parameters[0].size ||
                                   declaration.parameters[0].alignment != prior->parameters[0].alignment)))
                    {
                        return std::unexpected(invalid("native release declaration is ambiguous or unsupported"));
                    }
                    release->declaration = &declaration;
                }
                const auto found = std::ranges::lower_bound(connection.functions, declarationKey, {}, key);
                if (found == connection.functions.end() || key(*found) != declarationKey)
                {
                    continue;
                }
                auto& selected = seen[static_cast<std::size_t>(found - connection.functions.begin())];
                if (declaration.canonicalIdentity.empty() || declaration.mangledName.empty() ||
                    declaration.type.kind != NativeTypeKind::Function || !declaration.externalLinkage ||
                    declaration.variadic ||
                    (declaration.callingConvention != 1 && declaration.callingConvention != 10) ||
                    declaration.parameters.size() != found->parameterCount ||
                    !(found->result == std::numeric_limits<std::uint32_t>::max()
                          ? scalar(declaration.result, true)
                          : returnedPointer(
                                declaration.result, declarations, connection.results[found->result].encoding)) ||
                    (selected && (declaration.canonicalIdentity != selected->canonicalIdentity ||
                                  declaration.mangledName != selected->mangledName ||
                                  declaration.callingConvention != selected->callingConvention ||
                                  declaration.result.spelling != selected->result.spelling ||
                                  declaration.result.size != selected->result.size ||
                                  declaration.result.alignment != selected->result.alignment)))
                {
                    return std::unexpected(invalid("native connection declaration is ambiguous or unsupported"));
                }
                selected = &declaration;
                const auto parameters =
                    std::span(connection.parameters).subspan(found->parameterOffset, found->parameterCount);
                for (std::size_t index = 0; index < parameters.size(); ++index)
                {
                    if (!matches(parameters[index], declaration.parameters[index], declarations))
                    {
                        return std::unexpected(invalid("native connection contract conflicts with its header type"));
                    }
                }
                if (found->result != std::numeric_limits<std::uint32_t>::max())
                {
                    const auto length = connection.results[found->result].lengthParameter;
                    if (length != (+std::numeric_limits<std::uint16_t>::max()))
                    {
                        // The matching reference contract already proved the indirection shape.
                        const auto& type = declaration.parameters[length];
                        const auto kind = declarations.shapes[type.shape].element.kind;
                        if (kind != NativeTypeKind::SignedInteger && kind != NativeTypeKind::UnsignedInteger)
                        {
                            return std::unexpected(invalid("native result length requires an exact integer reference"));
                        }
                    }
                }
            }
            if (std::ranges::find(seen, nullptr) != seen.end())
            {
                return std::unexpected(invalid("native connection function has no exact header declaration"));
            }
            for (std::size_t index = 0; index < connection.functions.size(); ++index)
            {
                const auto resultIndex = connection.functions[index].result;
                if (resultIndex == std::numeric_limits<std::uint32_t>::max())
                {
                    continue;
                }
                const auto& result = connection.results[resultIndex];
                if (result.ownership != NativeReturnOwnership::Owned)
                {
                    continue;
                }
                const auto desired = std::tie(result.releaseName, result.releasePrototype);
                const auto release = std::ranges::lower_bound(releases, desired, {}, releaseKey);
                if (release == releases.end() || !release->declaration ||
                    release->declaration->callingConvention != seen[index]->callingConvention ||
                    release->declaration->parameters[0].spelling != seen[index]->result.spelling ||
                    release->declaration->parameters[0].size != seen[index]->result.size ||
                    release->declaration->parameters[0].alignment != seen[index]->result.alignment)
                {
                    return std::unexpected(
                        invalid("native release must accept the exact returned pointer type and ABI"));
                }
            }
            return {};
        });
}
} // namespace litrity::interop
