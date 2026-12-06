#include "Interop/NativeBindings.h"
#include "Interop/NativeConnection.h"
#include "Runtime/UnicodeCore.h"

#include "Runtime/OperationFailure.h"

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <charconv>
#include <limits>
#include <new>
#include <optional>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <vector>
#include <cstddef>
#include <cstdint>

namespace litrity::interop
{
namespace
{
NativeBindingError error(NativeBindingErrorKind kind, std::string detail = {})
{
    return {kind, std::move(detail)};
}

bool validName(std::string_view name)
{
    bool first = true;
    for (std::size_t i = 0; i < name.size(); ++i)
    {
        const char c = name[i];
        if (c == ':' && !first && i + 1 < name.size() && name[i + 1] == ':')
        {
            ++i;
            first = true;
            continue;
        }
        const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
        if (!letter && (first || c < '0' || c > '9'))
        {
            return false;
        }
        first = false;
    }
    return !first;
}

struct ScalarSpelling
{
    std::string_view spelling;
    NativeTypeKind kind;
    std::uint64_t minimumSize;
    std::uint64_t maximumSize;
};

constexpr std::array kSpellings{
    ScalarSpelling{"void", NativeTypeKind::Void, 0, 0},
    ScalarSpelling{"bool", NativeTypeKind::Bool, 1, 1},
    ScalarSpelling{"_Bool", NativeTypeKind::Bool, 1, 1},
    ScalarSpelling{"signed char", NativeTypeKind::SignedInteger, 1, 1},
    ScalarSpelling{"short", NativeTypeKind::SignedInteger, 2, 2},
    ScalarSpelling{"int", NativeTypeKind::SignedInteger, 4, 4},
    ScalarSpelling{"long", NativeTypeKind::SignedInteger, 4, 8},
    ScalarSpelling{"long long", NativeTypeKind::SignedInteger, 8, 8},
    ScalarSpelling{"unsigned char", NativeTypeKind::UnsignedInteger, 1, 1},
    ScalarSpelling{"unsigned short", NativeTypeKind::UnsignedInteger, 2, 2},
    ScalarSpelling{"unsigned int", NativeTypeKind::UnsignedInteger, 4, 4},
    ScalarSpelling{"unsigned long", NativeTypeKind::UnsignedInteger, 4, 8},
    ScalarSpelling{"unsigned long long", NativeTypeKind::UnsignedInteger, 8, 8},
    ScalarSpelling{"float", NativeTypeKind::Float, 4, 4},
    ScalarSpelling{"double", NativeTypeKind::Float, 8, 8},
};

std::string_view unqualified(std::string_view value)
{
    if (value.starts_with("const "))
    {
        value.remove_prefix(6);
    }
    if (value.starts_with("volatile "))
    {
        value.remove_prefix(9);
    }
    return value;
}

const ScalarSpelling* spelling(const NativeTypeDescription& type)
{
    const auto name = unqualified(type.spelling);
    const auto found = std::ranges::find(kSpellings, name, &ScalarSpelling::spelling);
    return found == kSpellings.end() ? nullptr : &*found;
}

std::string_view externalCName(std::string_view name) noexcept
{
    const auto separator = name.rfind("::");
    return separator == name.npos ? name : name.substr(separator + 2);
}

std::string_view canonicalSpelling(std::string_view name) noexcept
{
    if (name == "_Bool")
    {
        return "bool";
    }
    if (name == "_Bool *")
    {
        return "bool *";
    }
    if (name == "const _Bool")
    {
        return "const bool";
    }
    if (name == "const _Bool *")
    {
        return "const bool *";
    }
    return name;
}

std::string_view parameterSpelling(const NativeTypeDescription& type) noexcept
{
    return canonicalSpelling(type.kind == NativeTypeKind::Pointer || type.kind == NativeTypeKind::LValueReference ||
                                     type.kind == NativeTypeKind::RValueReference
                                 ? std::string_view(type.spelling)
                                 : unqualified(type.spelling));
}

std::uint32_t scalarBytes(NativeValueType type)
{
    if (nativeBorrowedType(type))
    {
        return 8;
    }
    using enum NativeValueType;
    switch (type)
    {
    case Void:
        return 0;
    case Bool:
    case I8:
    case U8:
        return 1;
    case I16:
    case U16:
        return 2;
    case I32:
    case U32:
    case F32:
        return 4;
    case I64:
    case U64:
    case F64:
    case Utf8CString:
    case Utf8Text:
    case Utf16CString:
    case Utf16Text:
    case WideCString:
    case WideText:
        return 8;
    }
    return 0;
}

bool sameType(const NativeTypeDescription& left,
              const NativeDeclarationSet& leftSet,
              const NativeTypeDescription& right,
              const NativeDeclarationSet& rightSet,
              std::optional<std::unordered_set<std::uint64_t>>& compared,
              bool parameter = true)
{
    // Top-level qualification does not distinguish by-value function
    // parameters. Pointee qualifications remain part of the spelling.
    if (left.kind != right.kind || parameterSpelling(left) != parameterSpelling(right) || left.size != right.size ||
        left.alignment != right.alignment || left.isPlainData != right.isPlainData ||
        left.declarationIdentity != right.declarationIdentity ||
        canonicalSpelling(left.pointeeSpelling) != canonicalSpelling(right.pointeeSpelling) ||
        (!parameter && (left.isConst != right.isConst || left.isVolatile != right.isVolatile)))
    {
        return false;
    }
    if (left.shape == kInvalidNativeTypeShape || right.shape == kInvalidNativeTypeShape)
    {
        return left.shape == right.shape;
    }
    if (&leftSet == &rightSet && left.shape == right.shape)
    {
        return true;
    }
    const std::uint64_t pair = (std::uint64_t{left.shape} << 32) | right.shape;
    if (!compared)
    {
        compared.emplace();
    }
    if (compared->contains(pair))
    {
        return true;
    }
    if (compared->size() == kMaximumNativeTypeShapes)
    {
        throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit, "Native shape comparison limit"};
    }
    compared->insert(pair);
    // Both graphs have passed bounded acyclic shape validation. Shape indices
    // are snapshot-local, so compare content rather than numeric identities.
    const auto& first = leftSet.shapes[left.shape];
    const auto& second = rightSet.shapes[right.shape];
    if (first.kind != second.kind || first.arrayExtent != second.arrayExtent ||
        first.callingConvention != second.callingConvention || first.variadic != second.variadic ||
        first.parameters.size() != second.parameters.size() ||
        !sameType(first.element, leftSet, second.element, rightSet, compared, false))
    {
        return false;
    }
    for (std::size_t index = 0; index < first.parameters.size(); ++index)
    {
        if (!sameType(first.parameters[index], leftSet, second.parameters[index], rightSet, compared))
        {
            return false;
        }
    }
    return true;
}

bool sameDeclaration(const NativeDeclaration& left,
                     const NativeDeclarationSet& leftSet,
                     const NativeDeclaration& right,
                     const NativeDeclarationSet& rightSet,
                     bool names = true)
{
    std::optional<std::unordered_set<std::uint64_t>> compared;
    if (left.kind != right.kind || left.callingConvention != right.callingConvention ||
        left.languageLinkage != right.languageLinkage || left.variadic != right.variadic ||
        left.externalLinkage != right.externalLinkage ||
        (names && (left.mangledName != right.mangledName || left.qualifiedName != right.qualifiedName)) ||
        !sameType(left.result, leftSet, right.result, rightSet, compared) ||
        left.parameters.size() != right.parameters.size())
    {
        return false;
    }
    for (std::size_t i = 0; i < left.parameters.size(); ++i)
    {
        if (!sameType(left.parameters[i], leftSet, right.parameters[i], rightSet, compared))
        {
            return false;
        }
    }
    return true;
}

const NativeConnectionFunction* connectionFunction(const NativeBindingSource& source,
                                                   const NativeDeclaration& declaration) noexcept
{
    if (!source.connection)
    {
        return nullptr;
    }
    const auto key = [](const NativeConnectionFunction& value)
    {
        return std::tie(value.name, value.prototype);
    };
    const auto desired = std::tie(declaration.qualifiedName, declaration.type.spelling);
    const auto& functions = source.connection->functions;
    const auto found = std::ranges::lower_bound(functions, desired, {}, key);
    return found != functions.end() && key(*found) == desired ? &*found : nullptr;
}

const NativeConnectionResult* connectionResult(const NativeBindingSource& source,
                                               const NativeDeclaration& declaration) noexcept
{
    const auto* function = connectionFunction(source, declaration);
    return function && function->result < source.connection->results.size()
               ? &source.connection->results[function->result]
               : nullptr;
}

bool sameConnection(const NativeBindingSource& leftSource,
                    const NativeDeclaration& left,
                    const NativeBindingSource& rightSource,
                    const NativeDeclaration& right)
{
    const auto* first = connectionFunction(leftSource, left);
    const auto* second = connectionFunction(rightSource, right);
    if ((first == nullptr) != (second == nullptr))
    {
        const auto& configured = first ? leftSource : rightSource;
        const auto* function = first ? first : second;
        const auto parameters =
            std::span(configured.connection->parameters).subspan(function->parameterOffset, function->parameterCount);
        return function->result == std::numeric_limits<std::uint32_t>::max() &&
               std::ranges::all_of(parameters,
                                   [](const auto& parameter)
                                   {
                                       return parameter == NativeConnectionParameter{};
                                   });
    }
    if (!first)
    {
        return true;
    }
    const auto* firstResult = connectionResult(leftSource, left);
    const auto* secondResult = connectionResult(rightSource, right);
    return std::ranges::equal(
               std::span(leftSource.connection->parameters).subspan(first->parameterOffset, first->parameterCount),
               std::span(rightSource.connection->parameters)
                   .subspan(second->parameterOffset, second->parameterCount)) &&
           ((firstResult == nullptr && secondResult == nullptr) ||
            (firstResult && secondResult && *firstResult == *secondResult));
}

std::expected<void, NativeBindingError> validateNativeSources(std::span<const NativeBindingSource> sources,
                                                              std::string_view qualifiedName,
                                                              bool closure = false)
{
    struct Seen
    {
        const NativeDeclaration* declaration;
        const NativeBindingSource* source;
    };

    std::optional<Seen> firstDeclaration;
    std::vector<Seen> declarations;
    std::size_t totalDeclarations = 0;
    for (const auto& source : sources)
    {
        if (!source.declarations)
        {
            return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
        }
        if (source.declarations->declarations.size() > kMaximumNativeDeclarations - totalDeclarations)
        {
            return std::unexpected(error(NativeBindingErrorKind::ResourceLimit));
        }
        totalDeclarations += source.declarations->declarations.size();
    }
    const auto conflict =
        [&](NativeBindingErrorKind kind, const NativeBindingSource& first, const NativeBindingSource& second)
    {
        return std::unexpected(NativeBindingError{.kind = kind,
                                                  .firstSource = static_cast<std::size_t>(&first - sources.data()),
                                                  .secondSource = static_cast<std::size_t>(&second - sources.data())});
    };
    // Validate every declaration of the selected name before overload
    // filtering: a conflicting prototype must not disappear just because
    // its argument count or result happens not to match this call.
    for (const auto& source : sources)
    {
        if (closure && source.target != sources.front().target)
        {
            return conflict(NativeBindingErrorKind::ConflictingDeclaration, sources.front(), source);
        }
        if (source.declarations == nullptr || source.provider.empty() || source.provider.size() > 4096 ||
            source.provider.find('\0') != std::string_view::npos || !unicode::isValidUtf8(source.provider) ||
            source.target.size() > kMaximumNativeStringBytes || source.target.find('\0') != std::string_view::npos ||
            !unicode::isValidUtf8(source.target) || (source.registered && source.target.empty()) ||
            (source.threading != NativeThreading::Caller && source.threading != NativeThreading::Concurrent))
        {
            return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
        }
        const auto metadata = validateNativeDeclarations(*source.declarations);
        if (!metadata)
        {
            switch (metadata.error().kind)
            {
            case NativeHeaderErrorKind::OutOfMemory:
                return std::unexpected(error(NativeBindingErrorKind::OutOfMemory));
            case NativeHeaderErrorKind::ResourceLimitExceeded:
                return std::unexpected(error(NativeBindingErrorKind::ResourceLimit));
            case NativeHeaderErrorKind::InternalFailure:
                return std::unexpected(error(NativeBindingErrorKind::InternalFailure));
            default:
                return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
            }
        }
        if (source.connection)
        {
            const auto valid =
                validateNativeConnection(*source.connection,
                                         source.target.empty() ? source.connection->target : source.target,
                                         *source.declarations);
            if (!valid)
            {
                switch (valid.error().kind)
                {
                case NativeHeaderErrorKind::OutOfMemory:
                    return std::unexpected(error(NativeBindingErrorKind::OutOfMemory));
                case NativeHeaderErrorKind::ResourceLimitExceeded:
                    return std::unexpected(error(NativeBindingErrorKind::ResourceLimit));
                case NativeHeaderErrorKind::InternalFailure:
                    return std::unexpected(error(NativeBindingErrorKind::InternalFailure));
                default:
                    return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
                }
            }
        }
        for (const auto& declaration : source.declarations->declarations)
        {
            if ((!closure && declaration.qualifiedName != qualifiedName) ||
                declaration.kind != NativeDeclarationKind::Function)
            {
                continue;
            }
            if (declaration.canonicalIdentity.empty() ||
                declaration.canonicalIdentity.size() > kMaximumNativeStringBytes || declaration.mangledName.empty() ||
                declaration.mangledName.size() > kMaximumNativeStringBytes ||
                declaration.mangledName.find('\0') != std::string::npos ||
                !unicode::isValidUtf8(declaration.mangledName) ||
                declaration.parameters.size() > kMaximumNativeParameters)
            {
                return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
            }
            const Seen seen{&declaration, &source};
            if (!firstDeclaration)
            {
                firstDeclaration = seen;
            }
            else
            {
                if (declarations.empty())
                {
                    // The common single-declaration path needs no index storage.
                    // Closure collection knows its upper bound; filtered overload
                    // checks grow only for the selected name.
                    declarations.reserve(closure ? totalDeclarations : 2);
                    declarations.push_back(*firstDeclaration);
                }
                declarations.push_back(seen);
            }
        }
    }
    if (declarations.empty())
    {
        return {};
    }
    const auto signatureOrder = [](const NativeDeclaration& left, const NativeDeclaration& right)
    {
        if (const auto order = left.qualifiedName.compare(right.qualifiedName); order != 0)
        {
            return order;
        }
        if (left.parameters.size() != right.parameters.size())
        {
            return left.parameters.size() < right.parameters.size() ? -1 : 1;
        }
        for (std::size_t index = 0; index < left.parameters.size(); ++index)
        {
            const auto order =
                parameterSpelling(left.parameters[index]).compare(parameterSpelling(right.parameters[index]));
            if (order != 0)
            {
                return order;
            }
        }
        return 0;
    };
    for (std::uint32_t selection = 0; selection != (closure ? 4U : 1U); ++selection)
    {
        const auto compare = [&](const Seen& first, const Seen& second)
        {
            const auto& left = *first.declaration;
            const auto& right = *second.declaration;
            switch (selection)
            {
            case 0:
                return left.canonicalIdentity.compare(right.canonicalIdentity);
            case 1:
                return left.mangledName.compare(right.mangledName);
            case 2:
                return signatureOrder(left, right);
            default:
                if (left.languageLinkage != right.languageLinkage)
                {
                    return left.languageLinkage < right.languageLinkage ? -1 : 1;
                }
                return externalCName(left.qualifiedName).compare(externalCName(right.qualifiedName));
            }
        };
        std::ranges::sort(declarations,
                          [&](const Seen& first, const Seen& second)
                          {
                              const auto order = compare(first, second);
                              return order != 0 ? order < 0 : first.source < second.source;
                          });
        Seen representative = declarations.front();
        for (std::size_t index = 1; index < declarations.size(); ++index)
        {
            const auto& next = declarations[index];
            if (compare(representative, next) != 0)
            {
                representative = next;
                continue;
            }
            const auto& left = *representative.declaration;
            const auto& right = *next.declaration;
            if (selection != 0 && left.canonicalIdentity == right.canonicalIdentity)
            {
                // The first pass already checked every contract in this identity
                // group. Later passes only need to find cross-identity collisions.
                continue;
            }
            if (selection != 0 && !left.externalLinkage && right.externalLinkage)
            {
                representative = next;
                continue;
            }
            if ((selection != 0 && (!left.externalLinkage || !right.externalLinkage)) ||
                (selection == 3 && left.languageLinkage != NativeLanguageLinkage::C))
            {
                continue;
            }
            if ((selection != 3 && left.canonicalIdentity != right.canonicalIdentity) ||
                !sameDeclaration(
                    left, *representative.source->declarations, right, *next.source->declarations, selection != 3) ||
                representative.source->target != next.source->target ||
                representative.source->threading != next.source->threading)
            {
                return conflict(NativeBindingErrorKind::ConflictingDeclaration, *representative.source, *next.source);
            }
            if ((!closure && representative.source->provider != next.source->provider) ||
                representative.source->registered != next.source->registered)
            {
                return conflict(NativeBindingErrorKind::ConflictingProvider, *representative.source, *next.source);
            }
            const auto* firstConnection = connectionFunction(*representative.source, left);
            const auto* nextConnection = connectionFunction(*next.source, right);
            if ((closure || (firstConnection && nextConnection)) &&
                !sameConnection(*representative.source, left, *next.source, right))
            {
                return conflict(NativeBindingErrorKind::ConflictingDeclaration, *representative.source, *next.source);
            }
            if (!firstConnection && nextConnection)
            {
                // Keep explicit contracts as the representative so an intervening
                // unannotated redeclaration cannot hide conflicting annotations.
                representative = next;
            }
        }
    }
    return {};
}

template <class T, class Operation> std::expected<T, NativeBindingError> contain(Operation&& operation) noexcept
{
    try
    {
        return operation();
    }
    catch (const runtime::OperationFailure& cause)
    {
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            return std::unexpected(error(NativeBindingErrorKind::OutOfMemory));
        case runtime::OperationFailureKind::ResourceLimit:
            return std::unexpected(error(NativeBindingErrorKind::ResourceLimit));
        default:
            return std::unexpected(error(NativeBindingErrorKind::InternalFailure));
        }
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(error(NativeBindingErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(error(NativeBindingErrorKind::ResourceLimit));
    }
    catch (...)
    {
        return std::unexpected(error(NativeBindingErrorKind::InternalFailure));
    }
}
} // namespace

std::span<const NativeConnectionParameter> nativeParameterConnections(const NativeBindingSource& source,
                                                                      const NativeDeclaration& declaration) noexcept
{
    const auto* function = connectionFunction(source, declaration);
    if (!function || function->parameterCount != declaration.parameters.size() ||
        function->parameterOffset > source.connection->parameters.size() ||
        function->parameterCount > source.connection->parameters.size() - function->parameterOffset)
    {
        return {};
    }
    return std::span(source.connection->parameters).subspan(function->parameterOffset, function->parameterCount);
}

NativeValueType nativeForeignParameterType(const NativeBinding& binding, std::size_t index) noexcept
{
    const auto length = std::ranges::lower_bound(binding.lengths, index, {}, &NativeLengthParameter::position);
    if (length != binding.lengths.end() && length->position == index)
    {
        return length->type;
    }
    return binding.parameters[index - static_cast<std::size_t>(length - binding.lengths.begin())];
}

std::expected<NativeValueType, NativeBindingError> nativeScalarType(const NativeTypeDescription& type,
                                                                    bool allowVoid) noexcept
{
    return contain<NativeValueType>(
        [&]() -> std::expected<NativeValueType, NativeBindingError>
        {
            const auto* known = spelling(type);
            if (known == nullptr)
            {
                return std::unexpected(error(NativeBindingErrorKind::Unsupported));
            }
            if (type.kind != known->kind || type.size < known->minimumSize || type.size > known->maximumSize ||
                (type.size != 0 && (type.alignment > type.size || (type.alignment != 1 && type.alignment != 2 &&
                                                                   type.alignment != 4 && type.alignment != 8))))
            {
                return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
            }
            using enum NativeValueType;
            switch (type.kind)
            {
            case NativeTypeKind::Void:
                if (allowVoid)
                {
                    return Void;
                }
                return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
            case NativeTypeKind::Bool:
                return Bool;
            case NativeTypeKind::SignedInteger:
                switch (type.size)
                {
                case 1:
                    return I8;
                case 2:
                    return I16;
                case 4:
                    return I32;
                case 8:
                    return I64;
                }
                break;
            case NativeTypeKind::UnsignedInteger:
                switch (type.size)
                {
                case 1:
                    return U8;
                case 2:
                    return U16;
                case 4:
                    return U32;
                case 8:
                    return U64;
                }
                break;
            case NativeTypeKind::Float:
                return type.size == 4 ? F32 : F64;
            default:
                break;
            }
            return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
        });
}

std::expected<NativeValueType, NativeBindingError>
nativeParameterType(const NativeBindingSource& source, const NativeDeclaration& declaration, std::size_t index) noexcept
{
    return contain<NativeValueType>(
        [&]() -> std::expected<NativeValueType, NativeBindingError>
        {
            if (!source.declarations || index >= declaration.parameters.size())
            {
                return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
            }
            const auto& type = declaration.parameters[index];
            auto scalar = nativeScalarType(type, false);
            if (scalar || scalar.error().kind != NativeBindingErrorKind::Unsupported)
            {
                return scalar;
            }
            const auto* function = connectionFunction(source, declaration);
            if (!function || (type.kind != NativeTypeKind::Pointer && type.kind != NativeTypeKind::LValueReference) ||
                type.isVolatile ||
                (type.kind == NativeTypeKind::Pointer &&
                 ((type.size != 4 && type.size != 8) || type.alignment != type.size)) ||
                type.shape >= source.declarations->shapes.size() ||
                function->parameterCount != declaration.parameters.size() ||
                function->parameterOffset > source.connection->parameters.size() ||
                function->parameterCount > source.connection->parameters.size() - function->parameterOffset)
            {
                return std::unexpected(error(NativeBindingErrorKind::Unsupported));
            }
            const auto& contract = source.connection->parameters[function->parameterOffset + index];
            const auto& shape = source.declarations->shapes[type.shape];
            const auto& element = shape.element;
            if (shape.kind != NativeTypeShapeKind::Indirection || element.isVolatile ||
                contract.source != std::numeric_limits<std::uint32_t>::max())
            {
                return std::unexpected(error(NativeBindingErrorKind::Unsupported));
            }
            if (contract.kind == NativeConnectionKind::Reference || contract.kind == NativeConnectionKind::Buffer)
            {
                const auto elementType = nativeScalarType(element, false);
                if (!elementType)
                {
                    return elementType;
                }
                if ((contract.kind == NativeConnectionKind::Buffer && type.kind != NativeTypeKind::Pointer) ||
                    element.isConst != (contract.access == NativeConnectionAccess::Read) ||
                    (type.kind == NativeTypeKind::LValueReference &&
                     (type.size != element.size || type.alignment != element.alignment)))
                {
                    return std::unexpected(error(NativeBindingErrorKind::Unsupported));
                }
                std::uint8_t access = 0;
                switch (contract.access)
                {
                case NativeConnectionAccess::Read:
                    access = kNativeReferenceRead;
                    break;
                case NativeConnectionAccess::ReadWrite:
                    access = kNativeReferenceReadWrite;
                    break;
                case NativeConnectionAccess::Write:
                    access = kNativeReferenceWrite;
                    break;
                default:
                    return std::unexpected(error(NativeBindingErrorKind::Unsupported));
                }
                if (contract.kind == NativeConnectionKind::Buffer)
                {
                    access += kNativeBufferRead - kNativeReferenceRead;
                }
                return static_cast<NativeValueType>(access | static_cast<std::uint8_t>(*elementType));
            }
            if (type.kind != NativeTypeKind::Pointer || contract.kind != NativeConnectionKind::Text ||
                contract.access != NativeConnectionAccess::Read || !element.isConst)
            {
                return std::unexpected(error(NativeBindingErrorKind::Unsupported));
            }
            switch (contract.encoding)
            {
            case NativeConnectionEncoding::Utf8:
                if (element.kind == NativeTypeKind::PlainChar && element.size == 1 && element.alignment == 1 &&
                    element.spelling == "const char")
                {
                    return contract.terminated ? NativeValueType::Utf8CString : NativeValueType::Utf8Text;
                }
                break;
            case NativeConnectionEncoding::Utf16:
                if (element.kind == NativeTypeKind::WideCharacter && element.size == 2 && element.alignment == 2)
                {
                    if (element.spelling == "const char16_t")
                    {
                        return contract.terminated ? NativeValueType::Utf16CString : NativeValueType::Utf16Text;
                    }
                    if (element.spelling == "const wchar_t")
                    {
                        return contract.terminated ? NativeValueType::WideCString : NativeValueType::WideText;
                    }
                }
                break;
            default:
                break;
            }
            return std::unexpected(error(NativeBindingErrorKind::Unsupported));
        });
}

std::expected<void, NativeBindingError> validateNativeClosure(std::span<const NativeBindingSource> sources) noexcept
{
    return contain<void>(
        [&]()
        {
            return validateNativeSources(sources, {}, true);
        });
}

std::uint64_t nativeBindingConsistencyWork(std::span<const NativeBinding> bindings) noexcept
{
    if (bindings.empty() || (bindings.size() == 1 && bindings.front().releaseName.empty()))
    {
        return bindings.size();
    }
    std::uint64_t bytes = bindings.size();
    for (const auto& binding : bindings)
    {
        bytes += binding.declarationIdentity.size() + binding.qualifiedName.size() + binding.symbol.size() +
                 binding.nativeResult.size() + binding.target.size() + binding.releaseName.size() +
                 binding.parameters.size();
        for (const auto& spelling : binding.nativeParameters)
        {
            bytes += spelling.size();
        }
        for (const auto& length : binding.lengths)
        {
            bytes += length.nativeType.size() + 3;
        }
    }
    // Admission bounds counts/text widths so this conservative bound fits u64.
    return bytes * 32 * std::bit_width(static_cast<std::uintmax_t>(bindings.size()) * 2);
}

std::expected<void, NativeBindingError> validateNativeBindingConsistency(std::span<const NativeBinding> bindings,
                                                                         std::pmr::memory_resource* resource) noexcept
{
    return contain<void>(
        [&]() -> std::expected<void, NativeBindingError>
        {
            if (bindings.size() > kMaximumNativeDeclarations)
            {
                return std::unexpected(error(NativeBindingErrorKind::ResourceLimit));
            }
            const auto conflict = [](std::size_t first, std::size_t second)
            {
                return std::unexpected(NativeBindingError{.kind = NativeBindingErrorKind::ConflictingDeclaration,
                                                          .firstSource = first,
                                                          .secondSource = second});
            };
            std::size_t target = std::numeric_limits<std::size_t>::max();
            for (std::size_t index = 0; index < bindings.size(); ++index)
            {
                const auto& binding = bindings[index];
                if (binding.registered && binding.target.empty())
                {
                    return conflict(index, index);
                }
                if (binding.target.empty())
                {
                    continue;
                }
                if (target != std::numeric_limits<std::size_t>::max() && bindings[target].target != binding.target)
                {
                    return conflict(target, index);
                }
                target = index;
            }
            if (bindings.empty())
            {
                return {};
            }
            const auto sameContract = [](const NativeBinding& left, const NativeBinding& right, bool names)
            {
                return (!names || (left.declarationIdentity == right.declarationIdentity &&
                                   left.qualifiedName == right.qualifiedName && left.symbol == right.symbol)) &&
                       left.result == right.result && left.returnLengthParameter == right.returnLengthParameter &&
                       left.parameters == right.parameters &&
                       canonicalSpelling(left.nativeResult) == canonicalSpelling(right.nativeResult) &&
                       std::ranges::equal(
                           left.nativeParameters, right.nativeParameters, {}, canonicalSpelling, canonicalSpelling) &&
                       left.lengths == right.lengths && left.registered == right.registered &&
                       left.callingConvention == right.callingConvention &&
                       left.returnOwnership == right.returnOwnership &&
                       left.maximumReturnCodeUnits == right.maximumReturnCodeUnits && left.target == right.target &&
                       left.releaseName == right.releaseName && left.languageLinkage == right.languageLinkage &&
                       left.releaseLanguageLinkage == right.releaseLanguageLinkage && left.threading == right.threading;
            };
            // Encode the binding index and its optional release callable in one
            // compact ID. No signature strings or binding payloads are copied.
            std::size_t callables = bindings.size();
            for (const auto& binding : bindings)
            {
                callables += !binding.releaseName.empty();
            }
            if (callables < 2)
            {
                return {};
            }
            std::pmr::vector<std::uint32_t> order(resource);
            order.reserve(callables);
            for (std::uint32_t index = 0; index < bindings.size(); ++index)
            {
                order.push_back(index * 2);
                if (!bindings[index].releaseName.empty())
                {
                    order.push_back(index * 2 + 1);
                }
            }
            const auto name = [&](std::uint32_t id) -> std::string_view
            {
                return id % 2 ? bindings[id / 2].releaseName : bindings[id / 2].qualifiedName;
            };
            const auto linkage = [&](std::uint32_t id)
            {
                return id % 2 ? bindings[id / 2].releaseLanguageLinkage : bindings[id / 2].languageLinkage;
            };
            const auto signatureOrder = [&](std::uint32_t first, std::uint32_t second)
            {
                const auto& left = bindings[first / 2];
                const auto& right = bindings[second / 2];
                if (const auto order = name(first).compare(name(second)); order != 0)
                {
                    return order;
                }
                const std::size_t leftCount = first % 2 ? 1 : left.nativeParameters.size() + left.lengths.size();
                const std::size_t rightCount = second % 2 ? 1 : right.nativeParameters.size() + right.lengths.size();
                if (leftCount != rightCount)
                {
                    return leftCount < rightCount ? -1 : 1;
                }
                std::size_t leftLength = 0;
                std::size_t rightLength = 0;
                const auto spelling =
                    [](const NativeBinding& binding, std::size_t position, std::size_t& length) -> std::string_view
                {
                    if (length < binding.lengths.size() && binding.lengths[length].position == position)
                    {
                        return binding.lengths[length++].nativeType;
                    }
                    return binding.nativeParameters[position - length];
                };
                for (std::size_t position = 0; position < leftCount; ++position)
                {
                    const auto leftType =
                        first % 2 ? std::string_view(left.nativeResult) : spelling(left, position, leftLength);
                    const auto rightType =
                        second % 2 ? std::string_view(right.nativeResult) : spelling(right, position, rightLength);
                    const auto order = canonicalSpelling(leftType).compare(canonicalSpelling(rightType));
                    if (order != 0)
                    {
                        return order;
                    }
                }
                return 0;
            };
            for (std::uint32_t selection = 0; selection < 4; ++selection)
            {
                const auto compare = [&](std::uint32_t first, std::uint32_t second)
                {
                    if (selection < 2 && (first % 2 || second % 2))
                    {
                        if (first % 2 != second % 2)
                        {
                            return first % 2 ? 1 : -1;
                        }
                        return first < second ? -1 : first != second;
                    }
                    switch (selection)
                    {
                    case 0:
                        return bindings[first / 2].declarationIdentity.compare(
                            bindings[second / 2].declarationIdentity);
                    case 1:
                        return bindings[first / 2].symbol.compare(bindings[second / 2].symbol);
                    case 3:
                        if (linkage(first) != linkage(second))
                        {
                            return linkage(first) < linkage(second) ? -1 : 1;
                        }
                        if (linkage(first) != NativeLanguageLinkage::C)
                        {
                            return first < second ? -1 : first != second;
                        }
                        return externalCName(name(first)).compare(externalCName(name(second)));
                    default:
                        return signatureOrder(first, second);
                    }
                };
                std::ranges::sort(order,
                                  [&](std::uint32_t first, std::uint32_t second)
                                  {
                                      return compare(first, second) < 0;
                                  });
                for (std::size_t index = 1; index < order.size(); ++index)
                {
                    const auto first = order[index - 1];
                    const auto second = order[index];
                    if (compare(first, second) != 0)
                    {
                        continue;
                    }
                    const auto& left = bindings[first / 2];
                    const auto& right = bindings[second / 2];
                    bool compatible = false;
                    if (first % 2 && second % 2)
                    {
                        compatible = canonicalSpelling(left.nativeResult) == canonicalSpelling(right.nativeResult) &&
                                     left.releaseLanguageLinkage == right.releaseLanguageLinkage &&
                                     left.callingConvention == right.callingConvention &&
                                     left.registered == right.registered;
                    }
                    else if (!(first % 2) && !(second % 2))
                    {
                        compatible = sameContract(left, right, selection != 3);
                    }
                    // A selected call and a cleanup-only call do not carry the
                    // same lifetime contract; do not infer compatibility.
                    if (!compatible)
                    {
                        return conflict(first / 2, second / 2);
                    }
                }
            }
            return {};
        });
}

std::expected<NativeBinding, NativeBindingError> resolveNativeBinding(std::span<const NativeBindingSource> sources,
                                                                      std::string_view qualifiedName,
                                                                      std::span<const NativeValueType> arguments,
                                                                      NativeBindingSourceMask* matchedSources) noexcept
{
    return contain<NativeBinding>(
        [&]() -> std::expected<NativeBinding, NativeBindingError>
        {
            if (!validName(qualifiedName) || arguments.size() > kMaximumNativeParameters ||
                sources.size() > kMaximumNativeBindingSources)
            {
                return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
            }
            std::optional<NativeBinding> selected;
            std::optional<NativeBindingSourceMask> origins;
            if (matchedSources)
            {
                origins.emplace();
            }
            bool foundName = false;
            bool unsupported = false;
            const auto valid = validateNativeSources(sources, qualifiedName);
            if (!valid)
            {
                return std::unexpected(valid.error());
            }
            for (const auto& source : sources)
            {
                for (const auto& declaration : source.declarations->declarations)
                {
                    if (declaration.qualifiedName != qualifiedName)
                    {
                        continue;
                    }
                    foundName = true;
                    if (declaration.kind != NativeDeclarationKind::Function || !declaration.externalLinkage ||
                        declaration.variadic ||
                        (declaration.callingConvention != 1 && declaration.callingConvention != 10))
                    {
                        unsupported = true;
                        continue;
                    }
                    const auto* returned = connectionResult(source, declaration);
                    auto result = returned ? std::expected<NativeValueType, NativeBindingError>(
                                                 returned->encoding == NativeConnectionEncoding::Utf16
                                                     ? NativeValueType::Utf16CString
                                                     : NativeValueType::Utf8CString)
                                           : nativeScalarType(declaration.result, true);
                    if (returned && returned->lengthParameter != (+std::numeric_limits<std::uint16_t>::max()))
                    {
                        result = returned->encoding == NativeConnectionEncoding::Utf16 ? NativeValueType::Utf16Text
                                                                                       : NativeValueType::Utf8Text;
                    }
                    if (!result)
                    {
                        if (result.error().kind != NativeBindingErrorKind::Unsupported)
                        {
                            return std::unexpected(result.error());
                        }
                        unsupported = true;
                        continue;
                    }
                    const auto contracts = nativeParameterConnections(source, declaration);
                    const auto lengthCount =
                        std::ranges::count(contracts, NativeConnectionKind::Length, &NativeConnectionParameter::kind);
                    if (declaration.parameters.size() - lengthCount != arguments.size())
                    {
                        continue;
                    }
                    NativeBinding binding{
                        .provider = runtime::ResourceString(source.provider),
                        .declarationIdentity = runtime::ResourceString(declaration.canonicalIdentity),
                        .qualifiedName = runtime::ResourceString(declaration.qualifiedName),
                        .symbol = runtime::ResourceString(declaration.mangledName),
                        .result = *result,
                        .nativeResult = runtime::ResourceString(returned ? declaration.result.spelling
                                                                         : unqualified(declaration.result.spelling)),
                        .languageLinkage = declaration.languageLinkage};
                    binding.registered = source.registered;
                    binding.target = source.target;
                    binding.threading = source.threading;
                    if (!source.registered)
                    {
                        binding.callingConvention = static_cast<std::uint8_t>(declaration.callingConvention);
                    }
                    if (returned)
                    {
                        binding.returnOwnership = returned->ownership;
                        binding.maximumReturnCodeUnits = returned->maximumCodeUnits;
                        binding.returnLengthParameter =
                            returned->lengthParameter != (+std::numeric_limits<std::uint16_t>::max())
                                ? returned->lengthParameter
                                : std::numeric_limits<std::uint32_t>::max();
                        if (returned->ownership == NativeReturnOwnership::Owned)
                        {
                            // Source validation already proved a unique canonical release.
                            const auto release =
                                std::ranges::find_if(source.declarations->declarations,
                                                     [&](const NativeDeclaration& candidate)
                                                     {
                                                         return candidate.qualifiedName == returned->releaseName &&
                                                                candidate.type.spelling == returned->releasePrototype &&
                                                                candidate.kind == NativeDeclarationKind::Function;
                                                     });
                            if (release == source.declarations->declarations.end())
                            {
                                return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
                            }
                            binding.releaseName = release->qualifiedName;
                            binding.releaseLanguageLinkage = release->languageLinkage;
                        }
                    }
                    bool match = true;
                    std::size_t argument = 0;
                    std::array<std::uint16_t, kMaximumNativeParameters> sourceIndices;
                    if (lengthCount != 0)
                    {
                        std::uint16_t sourceIndex = 0;
                        for (std::size_t index = 0; index < contracts.size(); ++index)
                        {
                            sourceIndices[index] = sourceIndex;
                            if (contracts[index].kind != NativeConnectionKind::Length)
                            {
                                ++sourceIndex;
                            }
                        }
                        binding.lengths.reserve(static_cast<std::size_t>(lengthCount));
                    }
                    for (std::size_t index = 0; index < declaration.parameters.size(); ++index)
                    {
                        auto type = nativeParameterType(source, declaration, index);
                        if (!type)
                        {
                            if (type.error().kind != NativeBindingErrorKind::Unsupported)
                            {
                                return std::unexpected(type.error());
                            }
                            unsupported = true;
                            match = false;
                            break;
                        }
                        if (!contracts.empty() && contracts[index].kind == NativeConnectionKind::Length)
                        {
                            // Connection validation proves the foreign source index and uniqueness.
                            const auto foreignSource = contracts[index].source;
                            binding.lengths.push_back(
                                {static_cast<std::uint16_t>(index),
                                 sourceIndices[foreignSource],
                                 *type,
                                 runtime::ResourceString(unqualified(declaration.parameters[index].spelling))});
                            continue;
                        }
                        if (*type != arguments[argument++])
                        {
                            match = false;
                            break;
                        }
                        binding.parameters.push_back(*type);
                        binding.nativeParameters.emplace_back(
                            nativeTextType(*type)       ? nativeTextSpelling(*type)
                            : nativeBorrowedType(*type) ? std::string_view(declaration.parameters[index].spelling)
                                                        : unqualified(declaration.parameters[index].spelling));
                    }
                    if (!match)
                    {
                        continue;
                    }
                    if (matchedSources)
                    {
                        origins->set(static_cast<std::size_t>(&source - sources.data()));
                    }
                    if (selected)
                    {
                        if (selected->declarationIdentity != binding.declarationIdentity)
                        {
                            return std::unexpected(error(NativeBindingErrorKind::Ambiguous));
                        }
                        continue;
                    }
                    selected = std::move(binding);
                }
            }
            if (selected)
            {
                // Publish all equivalent declaration sources only after full resolution.
                // Conflicts and failed candidates leave the caller's provenance unchanged.
                if (matchedSources)
                {
                    *matchedSources = *origins;
                }
                return std::move(*selected);
            }
            return std::unexpected(error(!foundName    ? NativeBindingErrorKind::NotFound
                                         : unsupported ? NativeBindingErrorKind::Unsupported
                                                       : NativeBindingErrorKind::TypeMismatch));
        });
}

std::expected<void, NativeBindingError> validateNativeBinding(const NativeBinding& binding) noexcept
{
    return contain<void>(
        [&]() -> std::expected<void, NativeBindingError>
        {
            if ((binding.languageLinkage != NativeLanguageLinkage::C &&
                 binding.languageLinkage != NativeLanguageLinkage::Cpp) ||
                (binding.callingConvention != 1 && binding.callingConvention != 10) ||
                binding.target.size() > kMaximumNativeStringBytes || binding.target.find('\0') != std::string::npos ||
                !unicode::isValidUtf8(binding.target) ||
                (binding.registered && (binding.callingConvention != 1 || binding.target.empty())) ||
                (binding.threading != NativeThreading::Caller && binding.threading != NativeThreading::Concurrent))
            {
                return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
            }
            for (const auto* value :
                 {&binding.provider, &binding.declarationIdentity, &binding.qualifiedName, &binding.symbol})
            {
                if (value->empty() || value->size() > kMaximumNativeStringBytes ||
                    value->find('\0') != std::string::npos || !unicode::isValidUtf8(*value))
                {
                    return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
                }
            }
            if (!validName(binding.qualifiedName))
            {
                return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
            }
            if (binding.parameters.size() != binding.nativeParameters.size() ||
                binding.parameters.size() > kMaximumNativeParameters ||
                binding.lengths.size() > kMaximumNativeParameters - binding.parameters.size())
            {
                return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
            }
            const auto validSpelling = [](std::string_view name, NativeValueType type, bool allowVoid)
            {
                if (nativeTextType(type))
                {
                    return !allowVoid && name == nativeTextSpelling(type);
                }
                if (nativeBorrowedType(type))
                {
                    if (allowVoid || name.starts_with("const ") != nativeBorrowedReadOnly(type) ||
                        (nativeBufferType(type) && !name.ends_with(" *")))
                    {
                        return false;
                    }
                    name = nativeReferenceElementSpelling(name);
                    type = nativeReferenceValueType(type);
                    if (name.starts_with("const ") || name.starts_with("volatile "))
                    {
                        return false;
                    }
                }
                if (name.empty() || name.size() > 64)
                {
                    return false;
                }
                const auto known = std::ranges::find(kSpellings, unqualified(name), &ScalarSpelling::spelling);
                const auto size = scalarBytes(type);
                if (known == kSpellings.end() || size < known->minimumSize || size > known->maximumSize)
                {
                    return false;
                }
                using enum NativeValueType;
                switch (type)
                {
                case Void:
                    return allowVoid && known->kind == NativeTypeKind::Void;
                case Bool:
                    return known->kind == NativeTypeKind::Bool;
                case I8:
                case I16:
                case I32:
                case I64:
                    return known->kind == NativeTypeKind::SignedInteger;
                case U8:
                case U16:
                case U32:
                case U64:
                    return known->kind == NativeTypeKind::UnsignedInteger;
                case F32:
                case F64:
                    return known->kind == NativeTypeKind::Float;
                case Utf8CString:
                case Utf8Text:
                case Utf16CString:
                case Utf16Text:
                case WideCString:
                case WideText:
                    return false;
                }
                return false;
            };
            if (nativeReturnedTextType(binding.result))
            {
                if ((!nativeTextConverted(binding.result)
                         ? binding.nativeResult != "char *" && binding.nativeResult != "const char *"
                         : binding.nativeResult != "char16_t *" && binding.nativeResult != "const char16_t *") ||
                    binding.maximumReturnCodeUnits == 0 ||
                    binding.maximumReturnCodeUnits > kMaximumNativeReturnCodeUnits ||
                    binding.releaseName.size() > kMaximumNativeStringBytes)
                {
                    return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
                }
                switch (binding.returnOwnership)
                {
                case NativeReturnOwnership::Borrowed:
                    if (!binding.releaseName.empty() ||
                        binding.releaseLanguageLinkage != NativeLanguageLinkage::Unspecified)
                    {
                        return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
                    }
                    break;
                case NativeReturnOwnership::Owned:
                    if (!validName(binding.releaseName) ||
                        (binding.releaseLanguageLinkage != NativeLanguageLinkage::C &&
                         binding.releaseLanguageLinkage != NativeLanguageLinkage::Cpp))
                    {
                        return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
                    }
                    break;
                default:
                    return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
                }
            }
            else if (!validSpelling(binding.nativeResult, binding.result, true) ||
                     binding.returnOwnership != NativeReturnOwnership::None || binding.maximumReturnCodeUnits != 0 ||
                     !binding.releaseName.empty() ||
                     binding.releaseLanguageLinkage != NativeLanguageLinkage::Unspecified)
            {
                return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
            }
            std::size_t countedParameters = 0;
            for (std::size_t i = 0; i < binding.parameters.size(); ++i)
            {
                countedParameters += nativeCountedType(binding.parameters[i]);
                if (!validSpelling(binding.nativeParameters[i], binding.parameters[i], false))
                {
                    return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
                }
            }
            if (countedParameters != binding.lengths.size())
            {
                return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
            }
            if (!binding.lengths.empty())
            {
                std::bitset<kMaximumNativeParameters> counted;
                std::size_t previousPosition = 0;
                for (std::size_t index = 0; index < binding.lengths.size(); ++index)
                {
                    const auto& length = binding.lengths[index];
                    if (length.position >= binding.parameters.size() + binding.lengths.size() ||
                        (index != 0 && length.position <= previousPosition) ||
                        length.source >= binding.parameters.size() || counted[length.source] ||
                        !nativeCountedType(binding.parameters[length.source]) ||
                        nativeLengthMaximum(length.type) == 0 || !validSpelling(length.nativeType, length.type, false))
                    {
                        return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
                    }
                    counted[length.source] = true;
                    previousPosition = length.position;
                }
            }
            // Foreign-index lookup requires the independently validated ordered length table above.
            if (nativeReturnedTextType(binding.result) && nativeTextCounted(binding.result))
            {
                if (binding.returnLengthParameter >= binding.parameters.size() + binding.lengths.size())
                {
                    return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
                }
                const auto type = nativeForeignParameterType(binding, binding.returnLengthParameter);
                if (!nativeReferenceType(type) || nativeReferenceReadOnly(type) ||
                    nativeLengthMaximum(nativeReferenceValueType(type)) == 0)
                {
                    return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
                }
            }
            else if (binding.returnLengthParameter != std::numeric_limits<std::uint32_t>::max())
            {
                return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
            }
            if (binding.registered)
            {
                const auto separator = binding.provider.rfind("::");
                const auto provider =
                    std::string_view(binding.provider).substr(separator == std::string_view::npos ? 0 : separator + 2);
                if (!validName(provider) || provider.find(':') != std::string_view::npos)
                {
                    return std::unexpected(error(NativeBindingErrorKind::InvalidMetadata));
                }
            }
            return {};
        });
}

} // namespace litrity::interop
