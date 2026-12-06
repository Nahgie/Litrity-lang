#pragma once

#include "Runtime/CharacterFunctions.h"
#include "Runtime/StandardLibrary/Kernel.h"
#include "Runtime/UnicodeCore.h"

#include <expected>
#include <optional>
#include <string_view>

namespace litrity::runtime::stdlib
{
enum class UnicodeProperty : std::uint32_t
{
    Alnum,
    Alpha,
    Blank,
    Control,
    Digit,
    Graph,
    Lower,
    Print,
    Punct,
    Space,
    Upper,
    HexDigit
};

enum class UnicodeMapping : std::uint32_t
{
    Lower,
    Upper
};

namespace descriptor_detail
{
inline constexpr std::array<std::string_view, 12> kPropertyNames{
    "alnum", "alpha", "blank", "cntrl", "digit", "graph", "lower", "print", "punct", "space", "upper", "xdigit"};
inline constexpr std::array<LibraryOperation, 12> kAsciiPredicates{LibraryOperation::AsciiIsAlnum,
                                                                   LibraryOperation::AsciiIsAlpha,
                                                                   LibraryOperation::AsciiIsBlank,
                                                                   LibraryOperation::AsciiIsControl,
                                                                   LibraryOperation::AsciiIsDigit,
                                                                   LibraryOperation::AsciiIsGraph,
                                                                   LibraryOperation::AsciiIsLower,
                                                                   LibraryOperation::AsciiIsPrint,
                                                                   LibraryOperation::AsciiIsPunct,
                                                                   LibraryOperation::AsciiIsSpace,
                                                                   LibraryOperation::AsciiIsUpper,
                                                                   LibraryOperation::AsciiIsHexDigit};
inline constexpr std::array<LibraryOperation, 12> kUnicodePredicates{LibraryOperation::UnicodeIsAlnum,
                                                                     LibraryOperation::UnicodeIsAlpha,
                                                                     LibraryOperation::UnicodeIsBlank,
                                                                     LibraryOperation::UnicodeIsControl,
                                                                     LibraryOperation::UnicodeIsDigit,
                                                                     LibraryOperation::UnicodeIsGraph,
                                                                     LibraryOperation::UnicodeIsLower,
                                                                     LibraryOperation::UnicodeIsPrint,
                                                                     LibraryOperation::UnicodeIsPunct,
                                                                     LibraryOperation::UnicodeIsSpace,
                                                                     LibraryOperation::UnicodeIsUpper,
                                                                     LibraryOperation::UnicodeIsHexDigit};
} // namespace descriptor_detail

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] std::optional<UnicodeProperty> findCharacterProperty(std::string_view name, Checkpoint checkpoint = {})
{
    if (name.size() < 5 || name.size() > 6)
    {
        return std::nullopt;
    }
    checkpoint(static_cast<std::uint64_t>(name.size()));
    for (std::uint32_t index = 0; index < descriptor_detail::kPropertyNames.size(); ++index)
    {
        if (name == descriptor_detail::kPropertyNames[index])
        {
            return static_cast<UnicodeProperty>(index);
        }
    }
    return std::nullopt;
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] std::optional<UnicodeMapping> findCharacterMapping(std::string_view name, Checkpoint checkpoint = {})
{
    if (name.size() != 7)
    {
        return std::nullopt;
    }
    checkpoint(static_cast<std::uint64_t>(name.size()));
    if (name == "tolower")
    {
        return UnicodeMapping::Lower;
    }
    if (name == "toupper")
    {
        return UnicodeMapping::Upper;
    }
    return std::nullopt;
}

[[nodiscard]] inline std::expected<bool, ParseError>
testCharacterDescriptor(std::uint32_t scalar, std::uint32_t property, bool ascii) noexcept
{
    if (!unicode::isScalar(scalar) || property >= descriptor_detail::kPropertyNames.size())
    {
        return std::unexpected(ParseError::InvalidArgument);
    }
    return characterPredicate(ascii ? descriptor_detail::kAsciiPredicates[property]
                                    : descriptor_detail::kUnicodePredicates[property],
                              scalar);
}

[[nodiscard]] inline std::expected<std::uint32_t, ParseError>
mapCharacterDescriptor(std::uint32_t scalar, std::uint32_t mapping, bool ascii) noexcept
{
    if (!unicode::isScalar(scalar) || mapping > static_cast<std::uint32_t>(UnicodeMapping::Upper))
    {
        return std::unexpected(ParseError::InvalidArgument);
    }
    const bool lower = mapping == static_cast<std::uint32_t>(UnicodeMapping::Lower);
    const auto operation = ascii ? (lower ? LibraryOperation::AsciiToLower : LibraryOperation::AsciiToUpper)
                                 : (lower ? LibraryOperation::UnicodeToLower : LibraryOperation::UnicodeToUpper);
    return characterMap(operation, scalar);
}
} // namespace litrity::runtime::stdlib
