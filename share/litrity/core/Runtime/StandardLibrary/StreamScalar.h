#pragma once

#include "Runtime/StandardLibrary/FileToken.h"

namespace litrity::runtime::stdlib::stream_scalar_detail
{
// Decode exactly one UTF-8 scalar with a bounded accumulator. A malformed
// continuation is observed but not consumed. Input already consumed from an
// unseekable stream cannot be rolled back; callers stage explicit outputs.
// Standard input has no logical file cursor: its closed specialization ignores
// consumed/maximum and relies on the UTF-8 width bound of four bytes. File reads
// retain dynamic remaining-position checks and exact consumed-byte accounting.
template <bool TrackPosition = true, class Checkpoint>
[[nodiscard]] file_token_detail::Result read(std::streambuf& source,
                                             std::uint32_t& output,
                                             std::uint64_t& consumed,
                                             std::uint64_t maximum,
                                             Checkpoint checkpoint)
{
    using Traits = std::char_traits<char>;
    checkpoint(1);
    const auto initial = source.sgetc();
    if (Traits::eq_int_type(initial, Traits::eof()))
    {
        return file_token_detail::Result::End;
    }
    const auto first = static_cast<std::uint8_t>(Traits::to_char_type(initial));
    const std::size_t width = first <= 0x7fU                     ? 1
                              : first >= 0xc2U && first <= 0xdfU ? 2
                              : first >= 0xe0U && first <= 0xefU ? 3
                              : first >= 0xf0U && first <= 0xf4U ? 4
                                                                 : 1;
    if constexpr (TrackPosition)
    {
        if (maximum < width)
        {
            return file_token_detail::Result::IoError;
        }
    }
    static_cast<void>(source.sbumpc());
    if constexpr (TrackPosition)
    {
        consumed = 1;
    }
    if (first <= 0x7fU)
    {
        output = first;
        return file_token_detail::Result::Data;
    }
    if (width == 1)
    {
        return file_token_detail::Result::InvalidText;
    }
    std::uint32_t scalar = first & (width == 2 ? 0x1fU : width == 3 ? 0x0fU : 0x07U);
    for (std::size_t index = 1; index < width; ++index)
    {
        checkpoint(1);
        const auto next = source.sgetc();
        if (Traits::eq_int_type(next, Traits::eof()) ||
            (static_cast<std::uint8_t>(Traits::to_char_type(next)) & 0xc0U) != 0x80U)
        {
            return file_token_detail::Result::InvalidText;
        }
        scalar = (scalar << 6U) | (static_cast<std::uint8_t>(Traits::to_char_type(next)) & 0x3fU);
        static_cast<void>(source.sbumpc());
        if constexpr (TrackPosition)
        {
            ++consumed;
        }
    }
    const std::uint32_t minimum = width == 2 ? 0x80U : width == 3 ? 0x800U : 0x10000U;
    if (scalar < minimum || !unicode::isScalar(scalar))
    {
        return file_token_detail::Result::InvalidText;
    }
    output = scalar;
    return file_token_detail::Result::Data;
}
}
