#pragma once

#include "Interop/TextCodecStatus.h"

/* ISO C11 declarations for the text-conversion ABI. C++ consumers use TextCodec.h.
 * Inputs remain stable for the whole call. Lengths/capacities are bytes except
 * UTF-16 lengths, which count native-order 16-bit units. NUL is data.
 * Null input requires zero length. Null output with zero capacity queries size.
 * Failure leaves output and *written unchanged. Input/output/written do not overlap.
 * No helper allocates, mutates input, frees input or throws.
 */
litrity_text_status
litrity_text_copy_utf8(const void* data, uint64_t length, void* output, uint64_t capacity, uint64_t* written);
litrity_text_status
litrity_text_utf16_to_utf8(const void* data, uint64_t units, void* output, uint64_t capacity, uint64_t* written);
litrity_text_status litrity_text_utf8_to_utf16(
    const void* data, uint64_t length, void* output, uint64_t capacityUnits, uint64_t* writtenUnits);

/* Optional exact CP949 mapping; link the component only when these are used. */
litrity_text_status
litrity_text_cp949_to_utf8(const void* data, uint64_t length, void* output, uint64_t capacity, uint64_t* written);
litrity_text_status
litrity_text_utf8_to_cp949(const void* data, uint64_t length, void* output, uint64_t capacity, uint64_t* written);
