#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace litrity::support
{
// Decode the four ASCII hex digits of a JSON Unicode escape.
[[nodiscard]] inline bool readHexQuad(std::string_view text, std::size_t& position, std::uint32_t& value) noexcept
{
    static constexpr auto digits = []
    {
        std::array<std::uint8_t, 256> result{};
        result.fill(0xFFU);
        for (unsigned i = 0; i != 10; ++i)
        {
            result['0' + i] = static_cast<std::uint8_t>(i);
        }
        for (unsigned i = 0; i != 6; ++i)
        {
            result['A' + i] = result['a' + i] = static_cast<std::uint8_t>(10U + i);
        }
        return result;
    }();
    if (position > text.size() || text.size() - position < 4)
    {
        return false;
    }
    const auto* input = text.data() + position;
    const std::uint32_t a = digits[static_cast<unsigned char>(input[0])];
    const std::uint32_t b = digits[static_cast<unsigned char>(input[1])];
    const std::uint32_t c = digits[static_cast<unsigned char>(input[2])];
    const std::uint32_t d = digits[static_cast<unsigned char>(input[3])];
    if ((a | b | c | d) > 0xFU)
    {
        return false;
    }
    value = (a << 12U) | (b << 8U) | (c << 4U) | d;
    position += 4;
    return true;
}
}
