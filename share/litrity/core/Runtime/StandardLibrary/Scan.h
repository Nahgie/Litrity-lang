#pragma once

#include "Runtime/StandardLibrary/NumericText.h"
#include "Runtime/StandardLibrary/TextSet.h"

namespace litrity::runtime::stdlib
{
template <class Value> struct ScanValue
{
    Value value;
    std::uint64_t position;
};

[[nodiscard]] inline bool validScanPosition(std::string_view input, std::uint64_t position) noexcept
{
    return input.size() <= std::numeric_limits<std::uint64_t>::max() && position <= input.size() &&
           (position == input.size() ||
            (static_cast<std::uint8_t>(input[static_cast<std::size_t>(position)]) & 0xc0U) != 0x80U);
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] std::expected<std::uint64_t, ParseError>
scanSkipSpace(std::string_view input, std::uint64_t position, Checkpoint checkpoint = {})
{
    if (!validScanPosition(input, position))
    {
        return std::unexpected(ParseError::InvalidArgument);
    }
    auto end = static_cast<std::size_t>(position);
    text_set_detail::Work work(checkpoint);
    while (end < input.size() && numeric_text_detail::whitespace(input[end]))
    {
        work.add(1);
        ++end;
    }
    work.finish();
    return static_cast<std::uint64_t>(end);
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] std::expected<std::uint64_t, ParseError>
scanLiteral(std::string_view input, std::uint64_t position, std::string_view literal, Checkpoint checkpoint = {})
{
    if (!validScanPosition(input, position))
    {
        return std::unexpected(ParseError::InvalidArgument);
    }
    const auto start = static_cast<std::size_t>(position);
    if (literal.size() > input.size() - start)
    {
        return std::unexpected(ParseError::InvalidText);
    }
    for (std::size_t offset = 0; offset < literal.size();)
    {
        const auto count = std::min(text_detail::kWorkChunk, literal.size() - offset);
        checkpoint(static_cast<std::uint64_t>(count));
        if (input.substr(start + offset, count) != literal.substr(offset, count))
        {
            return std::unexpected(ParseError::InvalidText);
        }
        offset += count;
    }
    return position + static_cast<std::uint64_t>(literal.size());
}

template <class Integer, class Checkpoint = UnmeteredWork>
[[nodiscard]] std::expected<ScanValue<Integer>, ParseError>
scanInteger(std::string_view input, std::uint64_t position, std::uint32_t radix, Checkpoint checkpoint = {})
{
    if (!validScanPosition(input, position))
    {
        return std::unexpected(ParseError::InvalidArgument);
    }
    const auto parsed =
        parseIntegerPrefix<Integer>(input.substr(static_cast<std::size_t>(position)), radix, checkpoint);
    if (!parsed)
    {
        return std::unexpected(parsed.error());
    }
    return ScanValue<Integer>{parsed->value, position + parsed->consumed};
}

template <class Float, class Checkpoint = UnmeteredWork>
[[nodiscard]] std::expected<ScanValue<Float>, ParseError>
scanNumber(std::string_view input, std::uint64_t position, Checkpoint checkpoint = {})
{
    if (!validScanPosition(input, position))
    {
        return std::unexpected(ParseError::InvalidArgument);
    }
    const auto parsed = parseNumberPrefix<Float>(input.substr(static_cast<std::size_t>(position)), checkpoint);
    if (!parsed)
    {
        return std::unexpected(parsed.error());
    }
    return ScanValue<Float>{parsed->value, position + parsed->consumed};
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] std::expected<std::uint64_t, ParseError> scanSet(std::string_view input,
                                                               std::uint64_t position,
                                                               std::string_view characters,
                                                               bool invert,
                                                               std::uint64_t maximumScalars,
                                                               std::pmr::memory_resource* memory,
                                                               Checkpoint checkpoint = {})
{
    if (!validScanPosition(input, position) || maximumScalars == 0)
    {
        return std::unexpected(ParseError::InvalidArgument);
    }
    if (position == input.size() || (!invert && characters.empty()))
    {
        return std::unexpected(ParseError::InvalidText);
    }
    const auto start = static_cast<std::size_t>(position);
    text_set_detail::ScalarSet set(characters, memory, checkpoint);
    std::size_t bytes = 0;
    std::uint64_t count = 0;
    text_set_detail::Work work(checkpoint);
    text_set_detail::visitScalars(
        input.substr(start),
        set,
        [&](std::uint32_t scalar, std::size_t offset)
        {
            if (set.contains(scalar) == invert)
            {
                return false;
            }
            // Valid source scalars have one canonical UTF-8 width. Keep the
            // existing set traversal's decoding and promotion work single-pass.
            const std::size_t width = scalar < 0x80 ? 1 : scalar < 0x800 ? 2 : scalar < 0x10000 ? 3 : 4;
            bytes = offset + width;
            ++count;
            return count < maximumScalars;
        },
        work,
        checkpoint);
    work.finish();
    if (bytes == 0)
    {
        return std::unexpected(ParseError::InvalidText);
    }
    return position + static_cast<std::uint64_t>(bytes);
}
}
