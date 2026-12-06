#include "Interop/TextCodecDetail.h"
#include "Interop/Cp949.generated.h"

#include <algorithm>

using namespace litrity::interop::detail;

namespace
{
template <std::size_t N> std::uint32_t lookup(const std::array<std::uint32_t, N>& table, std::uint32_t key) noexcept
{
    const auto entry = std::lower_bound(table.begin(),
                                        table.end(),
                                        key,
                                        [](std::uint32_t packed, std::uint32_t value)
                                        {
                                            return (packed >> 16) < value;
                                        });
    return entry != table.end() && (*entry >> 16) == key ? *entry & 0xFFFF : 0;
}
}

extern "C" litrity_text_status litrity_text_cp949_to_utf8(
    const void* data, std::uint64_t length, void* output, std::uint64_t capacity, std::uint64_t* written) noexcept
{
    auto status = checkInput(data, length, 1, output, capacity, written);
    if (status != LITRITY_TEXT_OK)
    {
        return status;
    }
    const auto* bytes = static_cast<const unsigned char*>(data);
    auto convert = [&](char* destination, std::uint64_t& size) noexcept
    {
        size = 0;
        for (std::uint64_t i = 0; i < length; ++i)
        {
            std::uint32_t scalar = bytes[i];
            if (scalar >= 128)
            {
                if (++i == length)
                {
                    return LITRITY_TEXT_INVALID_ENCODING;
                }
                scalar = lookup(litrity::interop::cp949::kDecode, (scalar << 8) | bytes[i]);
                if (scalar == 0)
                {
                    return LITRITY_TEXT_INVALID_ENCODING;
                }
            }
            const auto width = utf8Width(scalar);
            if (width > kMaximumBytes - size)
            {
                return LITRITY_TEXT_RESOURCE_LIMIT;
            }
            if (destination != nullptr)
            {
                writeUtf8(destination + size, scalar);
            }
            size += width;
        }
        return LITRITY_TEXT_OK;
    };
    std::uint64_t required = 0;
    status = convert(nullptr, required);
    if (status != LITRITY_TEXT_OK)
    {
        return status;
    }
    status = checkOutput(data, length, output, capacity, required, 1, written);
    if (status != LITRITY_TEXT_OK)
    {
        return status;
    }
    if (output != nullptr)
    {
        static_cast<void>(convert(static_cast<char*>(output), required));
    }
    *written = required;
    return LITRITY_TEXT_OK;
}

extern "C" litrity_text_status litrity_text_utf8_to_cp949(
    const void* data, std::uint64_t length, void* output, std::uint64_t capacity, std::uint64_t* written) noexcept
{
    auto status = checkInput(data, length, 1, output, capacity, written);
    if (status != LITRITY_TEXT_OK)
    {
        return status;
    }
    const auto input = byteView(data, length);
    auto convert = [&](char* destination, std::uint64_t& size) noexcept
    {
        size = 0;
        for (std::size_t offset = 0; offset < input.size();)
        {
            const auto decoded = litrity::unicode::decodeUtf8(input, offset);
            if (!decoded)
            {
                return LITRITY_TEXT_INVALID_ENCODING;
            }
            const auto scalar = decoded->scalar;
            if (scalar < 128)
            {
                if (destination != nullptr)
                {
                    destination[size] = static_cast<char>(scalar);
                }
                ++size;
            }
            else
            {
                const auto code = lookup(litrity::interop::cp949::kEncode, scalar);
                if (code == 0)
                {
                    return LITRITY_TEXT_UNREPRESENTABLE;
                }
                if (destination != nullptr)
                {
                    destination[size] = static_cast<char>(code >> 8);
                    destination[size + 1] = static_cast<char>(code & 0xFF);
                }
                size += 2;
            }
            offset += decoded->width;
        }
        return LITRITY_TEXT_OK;
    };
    std::uint64_t required = 0;
    status = convert(nullptr, required);
    if (status != LITRITY_TEXT_OK)
    {
        return status;
    }
    status = checkOutput(data, length, output, capacity, required, 1, written);
    if (status != LITRITY_TEXT_OK)
    {
        return status;
    }
    if (output != nullptr)
    {
        static_cast<void>(convert(static_cast<char*>(output), required));
    }
    *written = required;
    return LITRITY_TEXT_OK;
}
