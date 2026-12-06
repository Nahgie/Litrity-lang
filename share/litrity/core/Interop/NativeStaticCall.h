#pragma once

#include "Interop/NativeCall.h"
#include "Interop/NativeConnection.h"
#include "Interop/NativePointer.h"
#include "Interop/NativeStaticReturn.h"
#include "Runtime/ForeignCall.h"

#include <array>
#include <bit>
#include <limits>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>
#include <cstdint>

namespace litrity::interop
{
namespace detail
{
struct NativeScalarDescription
{
    NativeValueType type;
    std::string_view spelling;
};

template <typename T> consteval NativeScalarDescription staticNativeScalar()
{
    using enum NativeValueType;
    if constexpr (std::is_void_v<T>)
    {
        return {Void, "void"};
    }
    else if constexpr (std::is_same_v<T, bool>)
    {
        return {Bool, "bool"};
    }
    else if constexpr (std::is_same_v<T, float> || std::is_same_v<T, double>)
    {
        static_assert(std::numeric_limits<T>::is_iec559 && std::numeric_limits<T>::radix == 2);
        if constexpr (std::is_same_v<T, float>)
        {
            static_assert(sizeof(T) == 4 && std::numeric_limits<T>::digits == 24);
            return {F32, "float"};
        }
        else
        {
            static_assert(sizeof(T) == 8 && std::numeric_limits<T>::digits == 53);
            return {F64, "double"};
        }
    }
    else
    {
        // Plain/wide characters, enums, aggregates and indirection require their
        // own approved mapping. Equal width is not an exact C++ type identity.
        std::string_view spelling;
        if constexpr (std::is_same_v<T, signed char>)
        {
            spelling = "signed char";
        }
        else if constexpr (std::is_same_v<T, unsigned char>)
        {
            spelling = "unsigned char";
        }
        else if constexpr (std::is_same_v<T, short>)
        {
            spelling = "short";
        }
        else if constexpr (std::is_same_v<T, unsigned short>)
        {
            spelling = "unsigned short";
        }
        else if constexpr (std::is_same_v<T, int>)
        {
            spelling = "int";
        }
        else if constexpr (std::is_same_v<T, unsigned int>)
        {
            spelling = "unsigned int";
        }
        else if constexpr (std::is_same_v<T, long>)
        {
            spelling = "long";
        }
        else if constexpr (std::is_same_v<T, unsigned long>)
        {
            spelling = "unsigned long";
        }
        else if constexpr (std::is_same_v<T, long long>)
        {
            spelling = "long long";
        }
        else if constexpr (std::is_same_v<T, unsigned long long>)
        {
            spelling = "unsigned long long";
        }
        else
        {
            static_assert(std::is_void_v<T>, "unsupported static native scalar type");
        }
        static_assert(sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8);
        static_assert(std::numeric_limits<T>::digits == sizeof(T) * 8 - std::is_signed_v<T>);
        constexpr std::array signedTypes{I8, I16, I32, I64};
        constexpr std::array unsignedTypes{U8, U16, U32, U64};
        constexpr auto index = std::countr_zero(sizeof(T));
        return {std::is_signed_v<T> ? signedTypes[index] : unsignedTypes[index], spelling};
    }
}

template <typename T> [[nodiscard]] T decodeNativeScalar(std::uint64_t bits) noexcept
{
    if constexpr (std::is_same_v<T, bool>)
    {
        return bits != 0;
    }
    else if constexpr (std::is_same_v<T, float>)
    {
        return std::bit_cast<float>(static_cast<std::uint32_t>(bits));
    }
    else if constexpr (std::is_same_v<T, double>)
    {
        return std::bit_cast<double>(bits);
    }
    else if constexpr (std::is_signed_v<T>)
    {
        return std::bit_cast<T>(static_cast<std::make_unsigned_t<T>>(bits));
    }
    else
    {
        return static_cast<T>(bits);
    }
}

template <typename T> [[nodiscard]] std::uint64_t encodeNativeScalar(T value) noexcept
{
    if constexpr (std::is_same_v<T, float>)
    {
        return std::bit_cast<std::uint32_t>(value);
    }
    else if constexpr (std::is_same_v<T, double>)
    {
        return std::bit_cast<std::uint64_t>(value);
    }
    else
    {
        return static_cast<std::uint64_t>(value);
    }
}

template <typename T>
[[nodiscard]] constexpr bool matchesNativeParameter(NativeValueType type, std::string_view spelling) noexcept
{
    if constexpr (std::is_pointer_v<T> || std::is_lvalue_reference_v<T>)
    {
        using Element = std::remove_pointer_t<std::remove_reference_t<T>>;
        using Value = std::remove_const_t<Element>;
        static_assert(!std::is_volatile_v<Element>);
        if constexpr (std::is_same_v<Value, char> || std::is_same_v<Value, char16_t> || std::is_same_v<Value, wchar_t>)
        {
            static_assert(std::is_pointer_v<T> && std::is_const_v<Element>);
            const bool encoding = std::is_same_v<Value, char>      ? !nativeTextConverted(type)
                                  : std::is_same_v<Value, wchar_t> ? nativeTextWide(type)
                                                                   : nativeTextConverted(type) && !nativeTextWide(type);
            return nativeTextType(type) && encoding && spelling == nativeTextSpelling(type);
        }
        else
        {
            constexpr auto scalar = staticNativeScalar<Value>();
            if (!nativeBorrowedType(type) || nativeReferenceValueType(type) != scalar.type ||
                nativeBorrowedReadOnly(type) != std::is_const_v<Element> ||
                (std::is_lvalue_reference_v<T> && !nativeReferenceType(type)) ||
                !spelling.ends_with(std::is_pointer_v<T> ? " *" : " &"))
            {
                return false;
            }
            const auto element = nativeReferenceElementSpelling(spelling);
            return element == scalar.spelling || (scalar.type == NativeValueType::Bool && element == "_Bool");
        }
    }
    else
    {
        constexpr auto scalar = staticNativeScalar<T>();
        return type == scalar.type &&
               (spelling == scalar.spelling || (scalar.type == NativeValueType::Bool && spelling == "_Bool"));
    }
}

template <typename T> [[nodiscard]] bool validNativeArgument(std::uint64_t bits) noexcept
{
    if constexpr (std::is_pointer_v<T> || std::is_lvalue_reference_v<T>)
    {
        using Element = std::remove_pointer_t<std::remove_reference_t<T>>;
        return bits != 0 && bits <= std::numeric_limits<std::uintptr_t>::max() && bits % alignof(Element) == 0;
    }
    else
    {
        return true;
    }
}

template <typename T> [[nodiscard]] T decodeNativeArgument(std::uint64_t bits) noexcept
{
    if constexpr (std::is_pointer_v<T> || std::is_lvalue_reference_v<T>)
    {
        using Element = std::remove_pointer_t<std::remove_reference_t<T>>;
        auto* address = static_cast<Element*>(*decodeNativePointer(bits));
        if constexpr (std::is_pointer_v<T>)
        {
            return address;
        }
        else
        {
            return *address;
        }
    }
    else
    {
        return decodeNativeScalar<T>(bits);
    }
}

template <typename Function> class NativeStaticAdapter;

template <std::size_t Count>
[[nodiscard]] consteval bool validStaticInputContracts(const std::array<NativeConnectionParameter, Count>& contracts)
{
    std::array<bool, Count> counted{};
    for (const auto& contract : contracts)
    {
        NativeConnectionParameter canonical{.kind = contract.kind};
        switch (contract.kind)
        {
        case NativeConnectionKind::Scalar:
            break;
        case NativeConnectionKind::Reference:
        case NativeConnectionKind::Buffer:
            if (contract.access > NativeConnectionAccess::Write)
            {
                return false;
            }
            canonical.access = contract.access;
            break;
        case NativeConnectionKind::Text:
            if (contract.encoding != NativeConnectionEncoding::Utf8 &&
                contract.encoding != NativeConnectionEncoding::Utf16)
            {
                return false;
            }
            canonical.encoding = contract.encoding;
            canonical.terminated = contract.terminated;
            break;
        case NativeConnectionKind::Length:
            if (contract.source >= Count || counted[contract.source])
            {
                return false;
            }
            canonical.source = contract.source;
            counted[contract.source] = true;
            break;
        default:
            return false;
        }
        if (canonical != contract)
        {
            return false;
        }
    }
    for (std::size_t index = 0; index < Count; ++index)
    {
        const auto& contract = contracts[index];
        const bool needsCount = contract.kind == NativeConnectionKind::Buffer ||
                                (contract.kind == NativeConnectionKind::Text && !contract.terminated);
        if (counted[index] != needsCount)
        {
            return false;
        }
    }
    return true;
}

[[nodiscard]] constexpr bool matchesNativeInputContract(const NativeConnectionParameter& contract,
                                                        NativeValueType type) noexcept
{
    switch (contract.kind)
    {
    case NativeConnectionKind::Scalar:
        return type >= NativeValueType::Bool && type <= NativeValueType::F64;
    case NativeConnectionKind::Text:
        return nativeTextType(type) && nativeTextCounted(type) != contract.terminated &&
               nativeTextConverted(type) == (contract.encoding == NativeConnectionEncoding::Utf16);
    case NativeConnectionKind::Reference:
    case NativeConnectionKind::Buffer:
    {
        const bool buffer = contract.kind == NativeConnectionKind::Buffer;
        const std::uint8_t access = static_cast<std::uint8_t>(type) & ~kNativeReferenceValueMask;
        constexpr std::array referenceAccess{kNativeReferenceRead, kNativeReferenceReadWrite, kNativeReferenceWrite};
        constexpr std::array bufferAccess{kNativeBufferRead, kNativeBufferReadWrite, kNativeBufferWrite};
        return (buffer ? nativeBufferType(type) : nativeReferenceType(type)) &&
               access == (buffer ? bufferAccess : referenceAccess)[static_cast<std::size_t>(contract.access)];
    }
    default:
        return false;
    }
}

template <typename Result, typename... Arguments> class NativeStaticAdapter<Result (*)(Arguments...)>
{
public:
    [[nodiscard]] static NativeDeclaration
    describe(std::string_view name, std::vector<NativeTypeShape>& shapes, NativeLanguageLinkage linkage)
    {
        NativeDeclaration declaration{.qualifiedName = std::string(name),
                                      .callingConvention = 1,
                                      .externalLinkage = true,
                                      .result = describeType<Result>(shapes),
                                      .languageLinkage = linkage};
        declaration.parameters.reserve(sizeof...(Arguments));
        (declaration.parameters.push_back(describeType<Arguments>(shapes)), ...);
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
        declaration.mangledName = declaration.canonicalIdentity;
        return declaration;
    }

    template <auto Function, auto Contracts, NativeStaticTextContract Return = {}, auto Release = nullptr>
    [[nodiscard]] static std::expected<NativeCall, NativeCallError> connect(const NativeBinding& binding,
                                                                            std::string_view releaseName = {}) noexcept
    {
        static_assert(Function != nullptr);
        static_assert(sizeof...(Arguments) <= kMaximumNativeParameters);
        static_assert(
            Contracts.size() == sizeof...(Arguments) ||
                (Contracts.empty() && ((!std::is_pointer_v<Arguments> && !std::is_reference_v<Arguments>) && ...)),
            "static native inputs require a complete compiled lifetime contract");
        static_assert(validStaticInputContracts(Contracts), "invalid static native input contract");
        constexpr auto sourceIndices = []
        {
            std::array<std::size_t, Contracts.size()> indices{};
            std::size_t source = 0;
            for (std::size_t index = 0; index < Contracts.size(); ++index)
            {
                indices[index] = source;
                source += Contracts[index].kind != NativeConnectionKind::Length;
            }
            return indices;
        }();
        const bool resultMatches = [&]
        {
            if constexpr (std::is_pointer_v<Result>)
            {
                if constexpr (Return.lengthParameter != (+std::numeric_limits<std::uint16_t>::max()))
                {
                    static_assert(Return.lengthParameter < sizeof...(Arguments));
                    static_assert(Contracts[Return.lengthParameter].kind == NativeConnectionKind::Reference &&
                                  Contracts[Return.lengthParameter].access != NativeConnectionAccess::Read);
                }
                return NativeStaticTextResult<Result, Return, Release>::matches(binding, releaseName);
            }
            else
            {
                static_assert(Return == NativeStaticTextContract{} && Release == nullptr);
                constexpr auto result = staticNativeScalar<Result>();
                return binding.result == result.type &&
                       (binding.nativeResult == result.spelling ||
                        (result.type == NativeValueType::Bool && binding.nativeResult == "_Bool"));
            }
        }();
        // No executable addresses, target ABI casts or symbol-name lookup enter
        // the metadata. The C++ compiler checks the original function pointer.
        if (binding.callingConvention != 1 || !resultMatches || binding.parameters.size() > sizeof...(Arguments) ||
            binding.nativeParameters.size() != binding.parameters.size() ||
            binding.lengths.size() != sizeof...(Arguments) - binding.parameters.size())
        {
            return std::unexpected(NativeCallError{NativeCallErrorKind::SignatureMismatch});
        }
        std::size_t position = 0;
        std::size_t source = 0;
        std::size_t length = 0;
        const auto matches = [&]<typename T>()
        {
            const auto foreign = position++;
            NativeConnectionParameter contract;
            if constexpr (!Contracts.empty())
            {
                contract = Contracts[foreign];
            }
            if (length < binding.lengths.size() && binding.lengths[length].position == foreign)
            {
                const auto& count = binding.lengths[length++];
                if constexpr (Contracts.empty())
                {
                    return false;
                }
                else
                {
                    return contract.kind == NativeConnectionKind::Length &&
                           count.source == sourceIndices[contract.source] &&
                           matchesNativeParameter<T>(count.type, count.nativeType);
                }
            }
            if (source == binding.parameters.size())
            {
                return false;
            }
            const auto index = source++;
            return matchesNativeInputContract(contract, binding.parameters[index]) &&
                   matchesNativeParameter<T>(binding.parameters[index], binding.nativeParameters[index]);
        };
        if (!(matches.template operator()<Arguments>() && ...) || source != binding.parameters.size() ||
            length != binding.lengths.size())
        {
            return std::unexpected(NativeCallError{NativeCallErrorKind::SignatureMismatch});
        }
        // NativeCall validates all remaining metadata and owns its one immutable
        // copy. This stateless thunk allocates no object and has no release hook.
        return NativeCall::connect(binding, invoke<Function, Return, Release>, nullptr, nullptr);
    }

private:
    template <typename T> [[nodiscard]] static NativeTypeDescription describeType(std::vector<NativeTypeShape>& shapes)
    {
        NativeTypeDescription type;
        if constexpr (std::is_pointer_v<T> || std::is_lvalue_reference_v<T>)
        {
            using Element = std::remove_pointer_t<std::remove_reference_t<T>>;
            static_assert(!std::is_pointer_v<Element> && !std::is_reference_v<Element> && !std::is_void_v<Element>);
            auto element = describeType<Element>(shapes);
            if (shapes.size() == kMaximumNativeTypeShapes)
            {
                throw std::length_error("native type shape limit");
            }
            type.kind = std::is_pointer_v<T> ? NativeTypeKind::Pointer : NativeTypeKind::LValueReference;
            type.shape = static_cast<std::uint32_t>(shapes.size());
            type.size = sizeof(T);
            type.alignment = alignof(T);
            type.spelling = element.spelling + (std::is_pointer_v<T> ? " *" : " &");
            shapes.push_back({.element = std::move(element)});
        }
        else
        {
            using Value = std::remove_const_t<T>;
            static_assert(!std::is_volatile_v<T>);
            type.isConst = std::is_const_v<T>;
            if constexpr (std::is_same_v<Value, char>)
            {
                type.kind = NativeTypeKind::PlainChar;
                type.spelling = "char";
            }
            else if constexpr (std::is_same_v<Value, char16_t> || std::is_same_v<Value, wchar_t>)
            {
                type.kind = NativeTypeKind::WideCharacter;
                type.spelling = std::is_same_v<Value, char16_t> ? "char16_t" : "wchar_t";
            }
            else
            {
                constexpr auto scalar = staticNativeScalar<Value>();
                type.spelling = scalar.spelling;
                type.kind = std::is_void_v<Value>             ? NativeTypeKind::Void
                            : std::is_same_v<Value, bool>     ? NativeTypeKind::Bool
                            : std::is_floating_point_v<Value> ? NativeTypeKind::Float
                            : std::is_signed_v<Value>         ? NativeTypeKind::SignedInteger
                                                              : NativeTypeKind::UnsignedInteger;
            }
            if constexpr (!std::is_void_v<Value>)
            {
                type.size = sizeof(Value);
                type.alignment = alignof(Value);
            }
            if (type.isConst)
            {
                type.spelling.insert(0, "const ");
            }
        }
        return type;
    }

    template <auto Function, NativeStaticTextContract Return, auto Release, std::size_t... Index>
    [[nodiscard]] static std::int32_t call(NativeHostFrame& frame, std::index_sequence<Index...>) noexcept
    {
        // Only invocation-owned exact objects reach this frame. Reject malformed
        // carriers before any reference binding; no check can prove arbitrary
        // foreign storage lifetime. This fold and decoding allocate no scratch.
        if (!(validNativeArgument<Arguments>(frame.arguments[Index]) && ...))
        {
            return 1;
        }
        if constexpr (std::is_pointer_v<Result>)
        {
            Result returned = nullptr;
            if (!runtime::callForeign(
                    [&]
                    {
                        returned = Function(decodeNativeArgument<Arguments>(frame.arguments[Index])...);
                    }))
            {
                return 9;
            }
            std::uint64_t units = 0;
            if constexpr (Return.lengthParameter != (+std::numeric_limits<std::uint16_t>::max()))
            {
                using CountArgument = std::tuple_element_t<Return.lengthParameter, std::tuple<Arguments...>>;
                using Count = std::remove_cv_t<std::remove_pointer_t<std::remove_reference_t<CountArgument>>>;
                static_assert(std::is_integral_v<Count> && !std::is_same_v<Count, bool> &&
                              (std::is_pointer_v<CountArgument> || std::is_lvalue_reference_v<CountArgument>));
                if constexpr (std::is_pointer_v<CountArgument>)
                {
                    units = static_cast<std::uint64_t>(
                        *decodeNativeArgument<CountArgument>(frame.arguments[Return.lengthParameter]));
                }
                else
                {
                    units = static_cast<std::uint64_t>(
                        decodeNativeArgument<CountArgument>(frame.arguments[Return.lengthParameter]));
                }
            }
            return NativeStaticTextResult<Result, Return, Release>::finish(returned, units, frame);
        }
        else
        {
            return runtime::callForeign(
                       [&]
                       {
                           if constexpr (std::is_void_v<Result>)
                           {
                               Function(decodeNativeArgument<Arguments>(frame.arguments[Index])...);
                           }
                           else
                           {
                               *frame.result = encodeNativeScalar(
                                   Function(decodeNativeArgument<Arguments>(frame.arguments[Index])...));
                           }
                       })
                       ? 0
                       : 9;
        }
    }

    template <auto Function, NativeStaticTextContract Return, auto Release>
    static std::int32_t invoke(void*, NativeHostFrame& frame) noexcept
    {
        // The checked NativeCall frame supplies exact argument/result slots.
        // Contain exceptions before this noexcept adapter returns to VM code.
        return call<Function, Return, Release>(frame, std::index_sequence_for<Arguments...>{});
    }
};

template <typename Result, typename... Arguments>
class NativeStaticAdapter<Result (*)(Arguments...) noexcept> : public NativeStaticAdapter<Result (*)(Arguments...)>
{
};
}

// Private compiler/build-root connection, not a VM registration SDK. The
// selected original declaration supplies Function; metadata cannot choose code.
template <auto Function, auto Contracts = std::array<NativeConnectionParameter, 0>{}>
[[nodiscard]] std::expected<NativeCall, NativeCallError> connectNativeFunction(const NativeBinding& binding) noexcept
{
    return detail::NativeStaticAdapter<decltype(Function)>::template connect<Function, Contracts>(binding);
}

template <auto Function,
          NativeStaticTextContract Return,
          auto Contracts = std::array<NativeConnectionParameter, 0>{},
          auto Release = nullptr>
[[nodiscard]] std::expected<NativeCall, NativeCallError>
    connectNativeTextFunction(const NativeBinding& binding, std::string_view releaseName = {}) noexcept
{
    // The trusted build-root adapter supplies the release identity; input metadata
    // only matches it. The exact compiled release pointer is never serialized.
    return detail::NativeStaticAdapter<decltype(Function)>::template connect<Function, Contracts, Return, Release>(
        binding, releaseName);
}

// Used by an external development build which includes the original header.
// The function pointer determines widths, spelling and qualifiers at compile time;
// the supplied source name and actual C/C++ language linkage are explicit
// producer assertions, not reflection or source-extension inference.
template <auto Function>
[[nodiscard]] std::expected<void, NativeHeaderError>
describeNativeFunction(std::string_view name, NativeDeclarationSet& output, NativeLanguageLinkage linkage) noexcept
{
    static_assert(Function != nullptr);
    const auto shapeCount = output.shapes.size();
    NativeHeaderErrorKind error = NativeHeaderErrorKind::InternalFailure;
    try
    {
        if (linkage != NativeLanguageLinkage::C && linkage != NativeLanguageLinkage::Cpp)
        {
            return std::unexpected(
                NativeHeaderError{.kind = NativeHeaderErrorKind::InvalidConfiguration,
                                  .detail = "binding target requires verified C/C++ language linkage"});
        }
        if (output.declarations.size() >= kMaximumNativeDeclarations ||
            output.shapes.size() > kMaximumNativeTypeShapes || name.size() > kMaximumNativeStringBytes)
        {
            return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded});
        }
        auto declaration = detail::NativeStaticAdapter<decltype(Function)>::describe(name, output.shapes, linkage);
        output.declarations.push_back(std::move(declaration));
        return {};
    }
    catch (const std::bad_alloc&)
    {
        error = NativeHeaderErrorKind::OutOfMemory;
    }
    catch (const std::length_error&)
    {
        error = NativeHeaderErrorKind::ResourceLimitExceeded;
    }
    catch (...)
    {
        error = NativeHeaderErrorKind::InternalFailure;
    }
    // A failed append preserves all prior declarations and shape identities.
    while (output.shapes.size() > shapeCount)
    {
        output.shapes.pop_back();
    }
    return std::unexpected(NativeHeaderError{.kind = error});
}
}
