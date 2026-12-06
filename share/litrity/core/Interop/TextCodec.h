#pragma once

#include "Interop/TextCodecStatus.h"

#include <cstdint>

/* C++23 declarations for the source-level ISO C11 foreign text API.
 * C consumers include Interop/TextCodecC.h instead.
 * Recompile these helpers with the connection. No C++ object crosses this API.
 * Input must designate readable, stable memory for the entire call; a pointer
 * and length cannot prove memory validity. No input is mutated or freed.
 * Lengths/capacities are bytes except UTF-16 lengths, which count 16-bit units
 * in native byte order. NUL is data: no strlen, terminator or BOM processing.
 * Null input is valid only for length zero. Null output with capacity zero
 * queries the required length. On any failure, output and *written are unchanged.
 * Non-query input/output ranges must not overlap. written must be a separate
 * live std::uint64_t object, not overlapping either range. No allocations or throws.
 */
extern "C"
{
    litrity_text_status litrity_text_copy_utf8(
        const void* data, std::uint64_t length, void* output, std::uint64_t capacity, std::uint64_t* written) noexcept;
    litrity_text_status litrity_text_utf16_to_utf8(
        const void* data, std::uint64_t units, void* output, std::uint64_t capacity, std::uint64_t* written) noexcept;
    litrity_text_status litrity_text_utf8_to_utf16(const void* data,
                                                   std::uint64_t length,
                                                   void* output,
                                                   std::uint64_t capacityUnits,
                                                   std::uint64_t* writtenUnits) noexcept;

    /* Optional CP949 component; link only when explicitly using these helpers.
     * Exact pinned mapping, no locale, best-fit, replacement, or encoding guessing.
     */
    litrity_text_status litrity_text_cp949_to_utf8(
        const void* data, std::uint64_t length, void* output, std::uint64_t capacity, std::uint64_t* written) noexcept;
    litrity_text_status litrity_text_utf8_to_cp949(
        const void* data, std::uint64_t length, void* output, std::uint64_t capacity, std::uint64_t* written) noexcept;
}
