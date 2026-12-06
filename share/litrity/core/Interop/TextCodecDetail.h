#pragma once

#include "Interop/TextCodec.h"
#include "Runtime/UnicodeCore.h"

#include <cstring>
#include <expected>
#include <limits>
#include <string_view>

namespace litrity::interop::detail
{

inline constexpr auto kMaximumBytes = static_cast<std::uint64_t>(std::numeric_limits<std::ptrdiff_t>::max());

inline bool validRange(const void* data, std::uint64_t bytes) noexcept
{
    if (bytes > kMaximumBytes || (data == nullptr && bytes != 0))
    {
        return false;
    }
    return bytes <= std::numeric_limits<std::uintptr_t>::max() - reinterpret_cast<std::uintptr_t>(data);
}

inline bool overlaps(const void* left, std::uint64_t leftBytes, const void* right, std::uint64_t rightBytes) noexcept
{
    if (leftBytes == 0 || rightBytes == 0)
    {
        return false;
    }
    const auto a = reinterpret_cast<std::uintptr_t>(left);
    const auto b = reinterpret_cast<std::uintptr_t>(right);
    return a < b + rightBytes && b < a + leftBytes;
}

inline litrity_text_status checkInput(const void* input,
                                      std::uint64_t count,
                                      std::uint64_t width,
                                      void* output,
                                      std::uint64_t capacity,
                                      std::uint64_t* written) noexcept
{
    if (written == nullptr || (output == nullptr && capacity != 0))
    {
        return LITRITY_TEXT_INVALID_ARGUMENT;
    }
    if (count > kMaximumBytes / width)
    {
        return LITRITY_TEXT_RESOURCE_LIMIT;
    }
    if (!validRange(input, count * width))
    {
        return LITRITY_TEXT_INVALID_ARGUMENT;
    }
    if (!validRange(written, sizeof(*written)) || overlaps(input, count * width, written, sizeof(*written)))
    {
        return LITRITY_TEXT_INVALID_ARGUMENT;
    }
    return LITRITY_TEXT_OK;
}

inline litrity_text_status checkOutput(const void* input,
                                       std::uint64_t inputBytes,
                                       void* output,
                                       std::uint64_t capacity,
                                       std::uint64_t required,
                                       std::uint64_t width,
                                       std::uint64_t* written) noexcept
{
    if (required > kMaximumBytes / width)
    {
        return LITRITY_TEXT_RESOURCE_LIMIT;
    }
    if (output == nullptr)
    {
        return LITRITY_TEXT_OK;
    }
    if (capacity < required)
    {
        return LITRITY_TEXT_BUFFER_TOO_SMALL;
    }
    const auto bytes = required * width;
    if (!validRange(output, bytes) || overlaps(input, inputBytes, output, bytes) ||
        overlaps(output, bytes, written, sizeof(*written)))
    {
        return LITRITY_TEXT_INVALID_ARGUMENT;
    }
    return LITRITY_TEXT_OK;
}

inline std::string_view byteView(const void* input, std::uint64_t length) noexcept
{
    if (length == 0)
    {
        return {};
    }
    return {static_cast<const char*>(input), static_cast<std::size_t>(length)};
}

inline std::uint32_t utf8Width(std::uint32_t scalar) noexcept
{
    return scalar <= 0x7F ? 1 : scalar <= 0x7FF ? 2 : scalar <= 0xFFFF ? 3 : 4;
}

inline void writeUtf8(char* output, std::uint32_t value) noexcept
{
    if (value <= 0x7F)
    {
        output[0] = static_cast<char>(value);
    }
    else if (value <= 0x7FF)
    {
        output[0] = static_cast<char>(0xC0 | (value >> 6));
        output[1] = static_cast<char>(0x80 | (value & 0x3F));
    }
    else if (value <= 0xFFFF)
    {
        output[0] = static_cast<char>(0xE0 | (value >> 12));
        output[1] = static_cast<char>(0x80 | ((value >> 6) & 0x3F));
        output[2] = static_cast<char>(0x80 | (value & 0x3F));
    }
    else
    {
        output[0] = static_cast<char>(0xF0 | (value >> 18));
        output[1] = static_cast<char>(0x80 | ((value >> 12) & 0x3F));
        output[2] = static_cast<char>(0x80 | ((value >> 6) & 0x3F));
        output[3] = static_cast<char>(0x80 | (value & 0x3F));
    }
}

inline std::uint16_t readUnit(const void* input, std::uint64_t index) noexcept
{
    std::uint16_t unit;
    std::memcpy(&unit, static_cast<const unsigned char*>(input) + index * 2, 2);
    return unit;
}

inline void writeUnit(void* output, std::uint64_t index, std::uint16_t unit) noexcept
{
    std::memcpy(static_cast<unsigned char*>(output) + index * 2, &unit, 2);
}

// Input remains immutable; destination, when present, has the previously
// counted capacity and never overlaps input. This helper does not allocate.
template <bool write>
[[nodiscard]] inline std::expected<std::uint64_t, litrity_text_status>
convertUtf16(const void* data, std::uint64_t units, char* destination = nullptr) noexcept
{
    std::uint64_t size = 0;
    for (std::uint64_t index = 0; index < units; ++index)
    {
        std::uint32_t scalar = readUnit(data, index);
        std::uint32_t width = 0;
        if (scalar >= 0xD800 && scalar <= 0xDBFF)
        {
            if (++index == units)
            {
                return std::unexpected(LITRITY_TEXT_INVALID_ENCODING);
            }
            const auto low = readUnit(data, index);
            if (low < 0xDC00 || low > 0xDFFF)
            {
                return std::unexpected(LITRITY_TEXT_INVALID_ENCODING);
            }
            // Every valid surrogate pair encodes exactly four UTF-8 bytes.
            // Counting needs neither scalar reconstruction nor width selection.
            width = 4;
            if constexpr (write)
            {
                scalar = 0x10000 + ((scalar - 0xD800) << 10) + low - 0xDC00;
            }
        }
        else if (scalar >= 0xDC00 && scalar <= 0xDFFF)
        {
            return std::unexpected(LITRITY_TEXT_INVALID_ENCODING);
        }
        else
        {
            width = utf8Width(scalar);
        }
        if (width > kMaximumBytes - size)
        {
            return std::unexpected(LITRITY_TEXT_RESOURCE_LIMIT);
        }
        if constexpr (write)
        {
            writeUtf8(destination + size, scalar);
        }
        size += width;
    }
    return size;
}

} // namespace litrity::interop::detail
