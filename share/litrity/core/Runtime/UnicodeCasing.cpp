#include "Runtime/OperationFailure.h"
#include "Runtime/UnicodeCasing.h"

#include "Runtime/UnicodeCasing.generated.h"
#include "Runtime/UnicodeCore.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>

namespace litrity::unicode::casing
{
namespace
{

template <std::size_t Size>
constexpr bool contains(const std::array<generated::CodePointRange, Size>& ranges, std::uint32_t scalar) noexcept
{
    std::size_t first = 0;
    std::size_t last = ranges.size();
    while (first < last)
    {
        const std::size_t middle = first + (last - first) / 2;
        const generated::CodePointRange range = ranges[middle];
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
            return true;
        }
    }
    return false;
}

bool isCased(std::uint32_t scalar) noexcept
{
    return contains(generated::kCasedRanges, scalar);
}

bool isCaseIgnorable(std::uint32_t scalar) noexcept
{
    return contains(generated::kCaseIgnorableRanges, scalar);
}

constexpr std::string_view kCapitalSigmaUtf8 = "\xCE\xA3";
constexpr char kOrdinarySigmaContinuation = static_cast<char>(0x83);
static_assert(generated::kFinalSigmaSource == 0x03A3U && generated::kFinalSigmaLower == 0x03C2U);
static_assert(!contains(generated::kCaseIgnorableRanges, generated::kFinalSigmaSource));

consteval bool ordinarySigmaMappingMatches()
{
    for (const auto& entry : generated::kLowerMappings)
    {
        // U+03C2 and U+03C3 share the same first UTF-8 byte.
        if (entry.scalar == generated::kFinalSigmaSource)
        {
            return entry.length == 1 && generated::kLowerScalars[entry.offset] == 0x03C3U;
        }
    }
    return false;
}

static_assert(ordinarySigmaMappingMatches());

template <class Allocator, std::size_t EntryCount, std::size_t ScalarCount>
bool appendMapping(std::basic_string<char, std::char_traits<char>, Allocator>& output,
                   std::uint32_t scalar,
                   const std::array<generated::CaseMappingEntry, EntryCount>& entries,
                   const std::array<std::uint32_t, ScalarCount>& mappedScalars)
{
    std::size_t first = 0;
    std::size_t last = entries.size();
    while (first < last)
    {
        const std::size_t middle = first + (last - first) / 2;
        const generated::CaseMappingEntry& entry = entries[middle];
        if (scalar < entry.scalar)
        {
            last = middle;
        }
        else if (scalar > entry.scalar)
        {
            first = middle + 1;
        }
        else
        {
            const std::size_t begin = entry.offset;
            const std::size_t end = begin + entry.length;
            for (std::size_t index = begin; index < end; ++index)
            {
                if (!unicode::appendUtf8Scalar(output, mappedScalars[index]))
                {
                    return false;
                }
            }
            return true;
        }
    }
    return unicode::appendUtf8Scalar(output, scalar);
}

char mapAscii(char byte, DefaultCaseMapping mapping) noexcept
{
    if (mapping == DefaultCaseMapping::Lower && byte >= 'A' && byte <= 'Z')
    {
        return static_cast<char>(byte + ('a' - 'A'));
    }
    if (mapping == DefaultCaseMapping::Upper && byte >= 'a' && byte <= 'z')
    {
        return static_cast<char>(byte - ('a' - 'A'));
    }
    return byte;
}

template <class Allocator>
std::expected<std::basic_string<char, std::char_traits<char>, Allocator>, CasingError>
mapImpl(std::string_view text, DefaultCaseMapping mapping, Allocator allocator)
{
    using String = std::basic_string<char, std::char_traits<char>, Allocator>;
    if (mapping != DefaultCaseMapping::Lower && mapping != DefaultCaseMapping::Upper)
    {
        return std::unexpected(CasingError::InvalidMapping);
    }

    bool allAscii = true;
    for (const std::uint8_t byte : text)
    {
        if (byte > 0x7FU)
        {
            allAscii = false;
            break;
        }
    }
    if (allAscii)
    {
        String output(text, allocator);
        for (char& character : output)
        {
            character = mapAscii(character, mapping);
        }
        return output;
    }

    String output(allocator);
    output.reserve(text.size());

    const bool usesFinalSigma = mapping == DefaultCaseMapping::Lower && text.contains(kCapitalSigmaUtf8);
    bool casedBefore = false;
    std::size_t pendingSigma = String::npos;
    for (std::size_t offset = 0; offset < text.size();)
    {
        const auto decoded = unicode::decodeUtf8(text, offset);
        if (!decoded)
        {
            return std::unexpected(CasingError::InvalidUtf8);
        }
        const auto scalar = decoded->scalar;
        offset += decoded->width;

        if (usesFinalSigma && !isCaseIgnorable(scalar))
        {
            const bool cased = isCased(scalar);
            if (pendingSigma != String::npos && cased)
            {
                output[pendingSigma] = kOrdinarySigmaContinuation;
            }
            pendingSigma = String::npos;

            const bool finalAtEnd = scalar == generated::kFinalSigmaSource && casedBefore;
            casedBefore = cased;
            if (finalAtEnd)
            {
                if (!unicode::appendUtf8Scalar(output, generated::kFinalSigmaLower))
                {
                    return std::unexpected(CasingError::InvalidUtf8);
                }
                // The index survives output growth. A later cased scalar
                // changes only this byte, without shifting any mapped text.
                pendingSigma = output.size() - 1;
                continue;
            }
        }

        if (scalar <= 0x7FU)
        {
            output.push_back(mapAscii(static_cast<char>(scalar), mapping));
            continue;
        }
        const bool appended = mapping == DefaultCaseMapping::Lower
                                  ? appendMapping(output, scalar, generated::kLowerMappings, generated::kLowerScalars)
                                  : appendMapping(output, scalar, generated::kUpperMappings, generated::kUpperScalars);
        if (!appended)
        {
            return std::unexpected(CasingError::InvalidUtf8);
        }
    }
    return output;
}

} // namespace

std::string_view casingErrorMessage(CasingError error) noexcept
{
    switch (error)
    {
    case CasingError::InvalidUtf8:
        return "input is not valid UTF-8";
    case CasingError::InvalidMapping:
        return "case mapping mode is invalid";
    case CasingError::InputTooLarge:
        return "input is too large for case mapping";
    case CasingError::OutOfMemory:
        return "not enough memory for case mapping";
    }
    return "unknown casing error";
}

std::expected<std::string, CasingError> mapDefaultCaseUtf8(std::string_view text, DefaultCaseMapping mapping) noexcept
{
    try
    {
        return mapImpl(text, mapping, std::allocator<char>{});
    }
    catch (const std::length_error&)
    {
        return std::unexpected(CasingError::InputTooLarge);
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(CasingError::OutOfMemory);
    }
}

std::expected<std::pmr::string, CasingError>
mapDefaultCaseUtf8Owned(std::string_view text, DefaultCaseMapping mapping, std::pmr::memory_resource* resource)
{
    if (resource == nullptr)
    {
        resource = std::pmr::null_memory_resource();
    }
    try
    {
        return mapImpl(text, mapping, std::pmr::polymorphic_allocator<char>(resource));
    }
    catch (const runtime::OperationFailure& cause)
    {
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            return std::unexpected(CasingError::OutOfMemory);
        case runtime::OperationFailureKind::ResourceLimit:
            return std::unexpected(CasingError::InputTooLarge);
        default:
            throw;
        }
    }
    catch (const std::length_error&)
    {
        return std::unexpected(CasingError::InputTooLarge);
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(CasingError::OutOfMemory);
    }
}

} // namespace litrity::unicode::casing
