#pragma once

#include "Interop/NativeCall.h"
#include "Interop/NativePointer.h"
#include "Runtime/ForeignCall.h"

#include <type_traits>
#include <cstdint>
#include <limits>

namespace litrity::interop
{
// Private compiled result policy; metadata cannot select bounds, ownership or code.
struct NativeStaticTextContract
{
    NativeReturnOwnership ownership = NativeReturnOwnership::None;
    std::uint32_t maximumCodeUnits = 0;
    std::uint16_t lengthParameter = (+std::numeric_limits<std::uint16_t>::max());
    bool operator==(const NativeStaticTextContract&) const = default;
};

namespace detail
{
template <typename Result, NativeStaticTextContract Contract, auto Release> class NativeStaticTextResult
{
    using Element = std::remove_pointer_t<Result>;
    using Character = std::remove_const_t<Element>;
    static_assert(std::is_pointer_v<Result> && !std::is_volatile_v<Element>);
    static_assert(std::is_same_v<Character, char> || std::is_same_v<Character, char16_t>);
    static_assert(Contract.maximumCodeUnits != 0 && Contract.maximumCodeUnits <= kMaximumNativeReturnCodeUnits);
    static_assert(Contract.ownership == NativeReturnOwnership::Borrowed ||
                  Contract.ownership == NativeReturnOwnership::Owned);
    static constexpr bool kOwned = Contract.ownership == NativeReturnOwnership::Owned;
    static constexpr bool kCounted = Contract.lengthParameter != (+std::numeric_limits<std::uint16_t>::max());
    static constexpr bool kUtf16 = std::is_same_v<Character, char16_t>;
    static_assert(kOwned ? (std::is_same_v<decltype(Release), void (*)(Result)> ||
                            std::is_same_v<decltype(Release), void (*)(Result) noexcept>) &&
                               Release != nullptr
                         : std::is_same_v<decltype(Release), std::nullptr_t>);

public:
    [[nodiscard]] static bool matches(const NativeBinding& binding, std::string_view releaseName) noexcept
    {
        constexpr auto type = kUtf16 ? (kCounted ? NativeValueType::Utf16Text : NativeValueType::Utf16CString)
                                     : (kCounted ? NativeValueType::Utf8Text : NativeValueType::Utf8CString);
        constexpr auto spelling = kUtf16 ? (std::is_const_v<Element> ? "const char16_t *" : "char16_t *")
                                         : (std::is_const_v<Element> ? "const char *" : "char *");
        return binding.result == type && binding.nativeResult == spelling &&
               binding.returnOwnership == Contract.ownership &&
               binding.maximumReturnCodeUnits == Contract.maximumCodeUnits &&
               binding.returnLengthParameter ==
                   (kCounted ? Contract.lengthParameter : std::numeric_limits<std::uint32_t>::max()) &&
               (kOwned ? !releaseName.empty() && binding.releaseName == releaseName
                       : releaseName.empty() && binding.releaseName.empty());
    }

    [[nodiscard]] static std::int32_t finish(Result value, std::uint64_t units, NativeHostFrame& frame) noexcept
    {
        std::int32_t status = 1;
        if (value)
        {
            if constexpr (!kCounted)
            {
                // Provider-owned readable storage is a precondition. Never read
                // beyond the pinned bound, including when a terminator is absent.
                for (units = 0; units < Contract.maximumCodeUnits && value[units] != Character{}; ++units)
                {
                }
            }
            const bool extent = kCounted ? units <= Contract.maximumCodeUnits : units < Contract.maximumCodeUnits;
            if (extent)
            {
                const auto* sink = static_cast<const NativeTextResultSink*>(*decodeNativePointer(*frame.result));
                // Character-byte aliasing preserves the original code units;
                // verified result metadata selects strict UTF-8 or UTF-16 copying.
                status = sink->copy(sink->state, reinterpret_cast<const char*>(value), units);
            }
        }
        if constexpr (kOwned)
        {
            // Release every completed non-null result, including invalid extents
            // and copy failure. A thrown producer owns its unpublished storage.
            if (value && !runtime::callForeign(
                             [&]
                             {
                                 Release(value);
                             }))
            {
                return 9;
            }
        }
        if (status == 0)
        {
            *frame.result = 0;
        }
        return status;
    }
};
}
}
