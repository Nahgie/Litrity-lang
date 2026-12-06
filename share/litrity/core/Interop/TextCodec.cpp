
#include <cstdint>
#include "Interop/TextCodecDetail.h"

using namespace litrity::interop::detail;

extern "C" litrity_text_status litrity_text_copy_utf8(
    const void* data, std::uint64_t length, void* output, std::uint64_t capacity, std::uint64_t* written) noexcept
{
    auto status = checkInput(data, length, 1, output, capacity, written);
    if (status != LITRITY_TEXT_OK)
    {
        return status;
    }
    if (!litrity::unicode::isValidUtf8(byteView(data, length)))
    {
        return LITRITY_TEXT_INVALID_ENCODING;
    }
    status = checkOutput(data, length, output, capacity, length, 1, written);
    if (status != LITRITY_TEXT_OK)
    {
        return status;
    }
    if (output != nullptr && length != 0)
    {
        std::memcpy(output, data, static_cast<std::size_t>(length));
    }
    *written = length;
    return LITRITY_TEXT_OK;
}

extern "C" litrity_text_status litrity_text_utf16_to_utf8(
    const void* data, std::uint64_t units, void* output, std::uint64_t capacity, std::uint64_t* written) noexcept
{
    auto status = checkInput(data, units, 2, output, capacity, written);
    if (status != LITRITY_TEXT_OK)
    {
        return status;
    }
    // Validate/count before writing: invalid input or short output never partially commits.
    const auto required = convertUtf16<false>(data, units);
    if (!required)
    {
        return required.error();
    }
    status = checkOutput(data, units * 2, output, capacity, *required, 1, written);
    if (status != LITRITY_TEXT_OK)
    {
        return status;
    }
    if (output != nullptr)
    {
        static_cast<void>(convertUtf16<true>(data, units, static_cast<char*>(output)));
    }
    *written = *required;
    return LITRITY_TEXT_OK;
}

extern "C" litrity_text_status litrity_text_utf8_to_utf16(const void* data,
                                                          std::uint64_t length,
                                                          void* output,
                                                          std::uint64_t capacityUnits,
                                                          std::uint64_t* writtenUnits) noexcept
{
    auto status = checkInput(data, length, 1, output, capacityUnits, writtenUnits);
    if (status != LITRITY_TEXT_OK)
    {
        return status;
    }
    const auto text = byteView(data, length);
    std::uint64_t required = 0;
    for (std::size_t offset = 0; offset < text.size();)
    {
        const auto decoded = litrity::unicode::decodeUtf8(text, offset);
        if (!decoded)
        {
            return LITRITY_TEXT_INVALID_ENCODING;
        }
        required += decoded->scalar > 0xFFFF ? 2 : 1;
        offset += decoded->width;
    }
    status = checkOutput(data, length, output, capacityUnits, required, 2, writtenUnits);
    if (status != LITRITY_TEXT_OK)
    {
        return status;
    }
    if (output != nullptr)
    {
        std::uint64_t index = 0;
        for (std::size_t offset = 0; offset < text.size();)
        {
            const auto decoded = *litrity::unicode::decodeUtf8(text, offset);
            if (decoded.scalar <= 0xFFFF)
            {
                writeUnit(output, index++, static_cast<std::uint16_t>(decoded.scalar));
            }
            else
            {
                const std::uint32_t value = decoded.scalar - 0x10000;
                writeUnit(output, index++, static_cast<std::uint16_t>(0xD800 + (value >> 10)));
                writeUnit(output, index++, static_cast<std::uint16_t>(0xDC00 + (value & 0x3FF)));
            }
            offset += decoded.width;
        }
    }
    *writtenUnits = required;
    return LITRITY_TEXT_OK;
}
