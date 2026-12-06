#pragma once

#include "Interop/NativeReturn.h"
#include "Interop/TextCodecDetail.h"

#include <string>
#include <cstddef>
#include <limits>

namespace litrity::interop
{
// The byte view aliases provider-owned native-order char16_t code units. The
// caller holds their immutable lifetime across counting and writing. Storage
// belongs to the final staged value; invalid input never publishes that value.
template <class Allocator>
[[nodiscard]] bool copyReturnedUtf16(std::basic_string<char, std::char_traits<char>, Allocator>& output,
                                     const char* bytes,
                                     std::uint64_t units)
{
    if (!bytes || units > kMaximumNativeReturnCodeUnits || units > std::numeric_limits<std::size_t>::max() / 2 ||
        !output.empty())
    {
        return false;
    }
    const auto required = detail::convertUtf16<false>(bytes, units);
    if (!required || *required > output.max_size())
    {
        return false;
    }
    bool valid = false;
    // Counting proves the exact capacity. Write directly without zero-filling
    // bytes that the conversion will immediately overwrite.
    output.resize_and_overwrite(static_cast<std::size_t>(*required),
                                [&](char* destination, std::size_t) noexcept
                                {
                                    const auto written = detail::convertUtf16<true>(bytes, units, destination);
                                    valid = written && *written == *required;
                                    return valid ? static_cast<std::size_t>(*written) : 0;
                                });
    return valid;
}
}
