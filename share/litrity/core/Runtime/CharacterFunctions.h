#pragma once

#include "Runtime/LibraryOperation.h"
#include "Runtime/UnicodeCharacter.generated.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace litrity::runtime
{
namespace character_detail
{
inline constexpr std::uint16_t kAlpha = 1;
inline constexpr std::uint16_t kDigit = 2;
inline constexpr std::uint16_t kLower = 4;
inline constexpr std::uint16_t kUpper = 8;
inline constexpr std::uint16_t kControl = 16;
inline constexpr std::uint16_t kPunct = 32;
inline constexpr std::uint16_t kPrint = 64;
inline constexpr std::uint16_t kBlank = 128;
inline constexpr std::uint16_t kSpace = 256;

[[nodiscard]] constexpr std::uint16_t asciiFlags(std::uint32_t scalar) noexcept
{
    const bool lower = scalar >= 0x61U && scalar <= 0x7AU;
    const bool upper = scalar >= 0x41U && scalar <= 0x5AU;
    const bool digit = scalar >= 0x30U && scalar <= 0x39U;
    const bool graph = scalar >= 0x21U && scalar <= 0x7EU;
    return static_cast<std::uint16_t>(
        ((lower || upper) ? kAlpha : 0) | (digit ? kDigit : 0) | (lower ? kLower : 0) | (upper ? kUpper : 0) |
        ((scalar <= 0x1FU || scalar == 0x7FU) ? kControl : 0) | ((graph && !lower && !upper && !digit) ? kPunct : 0) |
        ((scalar >= 0x20U && scalar <= 0x7EU) ? kPrint : 0) | ((scalar == 0x09U || scalar == 0x20U) ? kBlank : 0) |
        (((scalar >= 0x09U && scalar <= 0x0DU) || scalar == 0x20U) ? kSpace : 0));
}

[[nodiscard]] constexpr std::uint16_t unicodeFlags(std::uint32_t scalar) noexcept
{
    if (scalar < 0x80U)
    {
        auto flags = asciiFlags(scalar);
        // C-locale punctuation includes symbols; Unicode punctuation is only P*.
        switch (scalar)
        {
        case 0x24U:
        case 0x2BU:
        case 0x3CU:
        case 0x3DU:
        case 0x3EU:
        case 0x5EU:
        case 0x60U:
        case 0x7CU:
        case 0x7EU:
            flags = static_cast<std::uint16_t>(flags & ~kPunct);
            break;
        default:
            break;
        }
        return flags;
    }
    std::size_t first = 0;
    std::size_t last = generated::kProperties.size();
    while (first < last)
    {
        const auto middle = first + (last - first) / 2;
        const auto& range = generated::kProperties[middle];
        if (scalar < range.first)
        {
            last = middle;
        }
        else if (scalar > range.last)
        {
            first = middle + 1;
        }
        else
        {
            return range.flags;
        }
    }
    return 0;
}

template <std::size_t Count>
[[nodiscard]] constexpr std::uint32_t simpleMap(std::uint32_t scalar,
                                                const std::array<generated::SimpleMapping, Count>& mappings) noexcept
{
    std::size_t first = 0;
    std::size_t last = Count;
    while (first < last)
    {
        const auto middle = first + (last - first) / 2;
        const auto& entry = mappings[middle];
        if (scalar < entry.source)
        {
            last = middle;
        }
        else if (scalar > entry.source)
        {
            first = middle + 1;
        }
        else
        {
            return entry.target;
        }
    }
    return scalar;
}
}

[[nodiscard]] constexpr bool characterMapping(LibraryOperation operation) noexcept
{
    return operation == LibraryOperation::AsciiToLower || operation == LibraryOperation::AsciiToUpper ||
           operation == LibraryOperation::UnicodeToLower || operation == LibraryOperation::UnicodeToUpper;
}

[[nodiscard]] constexpr bool characterFlagPredicate(LibraryOperation operation, std::uint16_t flags) noexcept
{
    using enum LibraryOperation;
    using namespace character_detail;
    switch (operation)
    {
    case AsciiIsAlnum:
    case UnicodeIsAlnum:
        return (flags & (kAlpha | kDigit)) != 0;
    case AsciiIsAlpha:
    case UnicodeIsAlpha:
        return (flags & kAlpha) != 0;
    case AsciiIsBlank:
    case UnicodeIsBlank:
        return (flags & kBlank) != 0;
    case AsciiIsControl:
    case UnicodeIsControl:
        return (flags & kControl) != 0;
    case AsciiIsDigit:
    case UnicodeIsDigit:
        return (flags & kDigit) != 0;
    case AsciiIsGraph:
    case UnicodeIsGraph:
        return (flags & kPrint) != 0 && (flags & kSpace) == 0;
    case AsciiIsLower:
    case UnicodeIsLower:
        return (flags & kLower) != 0;
    case AsciiIsPrint:
    case UnicodeIsPrint:
        return (flags & kPrint) != 0;
    case AsciiIsPunct:
    case UnicodeIsPunct:
        return (flags & kPunct) != 0;
    case AsciiIsSpace:
    case UnicodeIsSpace:
        return (flags & kSpace) != 0;
    case AsciiIsUpper:
    case UnicodeIsUpper:
        return (flags & kUpper) != 0;
    default:
        return false;
    }
}

[[nodiscard]] constexpr bool characterPredicate(LibraryOperation operation, std::uint32_t scalar) noexcept
{
    using enum LibraryOperation;
    if (operation == AsciiIsHexDigit || operation == UnicodeIsHexDigit)
    {
        return (scalar >= 0x30U && scalar <= 0x39U) || (scalar >= 0x41U && scalar <= 0x46U) ||
               (scalar >= 0x61U && scalar <= 0x66U);
    }
    const auto flags = operation >= UnicodeIsAlnum && operation <= UnicodeToUpper
                           ? character_detail::unicodeFlags(scalar)
                           : character_detail::asciiFlags(scalar);
    return characterFlagPredicate(operation, flags);
}

[[nodiscard]] constexpr std::uint32_t characterMap(LibraryOperation operation, std::uint32_t scalar) noexcept
{
    using enum LibraryOperation;
    const bool lower = operation == AsciiToLower || operation == UnicodeToLower;
    if (scalar < 0x80U || operation == AsciiToLower || operation == AsciiToUpper)
    {
        return lower ? (scalar >= 0x41U && scalar <= 0x5AU ? scalar + 0x20U : scalar)
                     : (scalar >= 0x61U && scalar <= 0x7AU ? scalar - 0x20U : scalar);
    }
    return lower ? character_detail::simpleMap(scalar, character_detail::generated::kLower)
                 : character_detail::simpleMap(scalar, character_detail::generated::kUpper);
}

template <LibraryOperation Operation> [[nodiscard]] constexpr auto character(std::uint32_t scalar) noexcept
{
    using enum LibraryOperation;
    if constexpr (characterMapping(Operation))
    {
        if constexpr (Operation == AsciiToLower)
        {
            return scalar >= 0x41U && scalar <= 0x5AU ? scalar + 0x20U : scalar;
        }
        else if constexpr (Operation == AsciiToUpper)
        {
            return scalar >= 0x61U && scalar <= 0x7AU ? scalar - 0x20U : scalar;
        }
        else if constexpr (Operation == UnicodeToLower)
        {
            return scalar < 0x80U ? character<AsciiToLower>(scalar)
                                  : character_detail::simpleMap(scalar, character_detail::generated::kLower);
        }
        else
        {
            return scalar < 0x80U ? character<AsciiToUpper>(scalar)
                                  : character_detail::simpleMap(scalar, character_detail::generated::kUpper);
        }
    }
    else if constexpr (Operation == AsciiIsHexDigit || Operation == UnicodeIsHexDigit)
    {
        return (scalar >= 0x30U && scalar <= 0x39U) || (scalar >= 0x41U && scalar <= 0x46U) ||
               (scalar >= 0x61U && scalar <= 0x66U);
    }
    else
    {
        if constexpr (Operation >= UnicodeIsAlnum && Operation <= UnicodeToUpper)
        {
            return characterFlagPredicate(Operation, character_detail::unicodeFlags(scalar));
        }
        else
        {
            return characterFlagPredicate(Operation, character_detail::asciiFlags(scalar));
        }
    }
}
} // namespace litrity::runtime
