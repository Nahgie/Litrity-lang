#pragma once

#include "Runtime/StandardLibrary/Kernel.h"
#include "Runtime/UnicodeCore.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <memory_resource>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>

namespace litrity::runtime::stdlib
{
namespace text_detail
{
inline constexpr std::size_t kWorkChunk = 16384;
inline constexpr std::size_t kMaximumBytes =
    std::min(static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()),
             static_cast<std::size_t>(std::numeric_limits<std::uint64_t>::max()));

[[nodiscard]] inline std::size_t addSize(std::size_t left, std::size_t right)
{
    if (left > kMaximumBytes || right > kMaximumBytes - left)
    {
        throw std::length_error("text result exceeds the supported object size");
    }
    return left + right;
}

template <class Checkpoint> void copy(std::span<char> destination, std::string_view source, Checkpoint checkpoint)
{
    if constexpr (std::is_same_v<Checkpoint, UnmeteredWork>)
    {
        if (!source.empty())
        {
            std::memcpy(destination.data(), source.data(), source.size());
        }
        return;
    }
    if (source.size() <= kWorkChunk)
    {
        if (!source.empty())
        {
            checkpoint(static_cast<std::uint64_t>(source.size()));
            std::memcpy(destination.data(), source.data(), source.size());
        }
        return;
    }
    std::size_t position = 0;
    while (position < source.size())
    {
        const auto count = std::min(kWorkChunk, source.size() - position);
        checkpoint(static_cast<std::uint64_t>(count));
        std::memcpy(destination.data() + position, source.data() + position, count);
        position += count;
    }
}

// Width <= period < 2 * Width. Two bounded loads cover the entire period.
// Seed independent repetitions before doubling so short copies need not wait
// on a just-written prefix. Overlapping stores write identical source bytes.
template <std::size_t Copies, std::size_t Width>
void seedPeriods(char* destination, const char* source, std::size_t period) noexcept
{
    std::array<char, Width> head, tail;
    std::memcpy(head.data(), source, Width);
    std::memcpy(tail.data(), source + (period - Width), Width);
    for (std::size_t i = 0; i < Copies; ++i)
    {
        std::memcpy(destination, head.data(), Width);
        std::memcpy(destination + (period - Width), tail.data(), Width);
        destination += period;
    }
}

// A nonempty period is uniform exactly when its one-byte shift compares equal.
// Reject different endpoints before scanning the interior.
inline bool fillUniformRepeat(std::span<char> output, std::string_view value) noexcept
{
    if (value.front() != value.back() || std::memcmp(value.data(), value.data() + 1, value.size() - 1) != 0)
    {
        return false;
    }
    std::memset(output.data(), static_cast<unsigned char>(value.front()), output.size());
    return true;
}

// For periods of 2..127 bytes, head and tail of the selected width cover one period.
template <class Write> void withShortPeriodWidth(std::size_t period, Write write) noexcept
{
    if (period >= 64)
    {
        write.template operator()<64>();
    }
    else if (period >= 32)
    {
        write.template operator()<32>();
    }
    else if (period >= 16)
    {
        write.template operator()<16>();
    }
    else if (period >= 8)
    {
        write.template operator()<8>();
    }
    else if (period >= 4)
    {
        write.template operator()<4>();
    }
    else
    {
        write.template operator()<2>();
    }
}

template <std::size_t Copies> void seedShortPeriods(char* data, std::string_view value) noexcept
{
    withShortPeriodWidth(value.size(), [&]<std::size_t Width>()
    {
        seedPeriods<Copies, Width>(data, value.data(), value.size());
    });
}

template <std::size_t Count, std::size_t Width> void writeShortFixedPeriods(char* data, std::string_view value) noexcept
{
    static_assert(Count == 64 || Count == 65);
    const auto period = value.size();
    if constexpr (Width <= 32)
    {
        if (period == Width)
        {
            std::array<char, Width> unit;
            std::memcpy(unit.data(), value.data(), Width);
            for (std::size_t i = 0; i < Count; ++i)
            {
                std::memcpy(data + i * Width, unit.data(), Width);
            }
            return;
        }
    }
    if constexpr (Width < 32)
    {
        seedPeriods<Count - 32, Width>(data, value.data(), period);
        std::memcpy(data + (Count - 32) * period, data, 32 * period);
    }
    else
    {
        // For the odd count, write the extra period independently so both
        // bulk copies can read and write at an even multiple of the period.
        seedPeriods<16, Width>(data, value.data(), period);
        if constexpr (Count == 65)
        {
            std::memcpy(data + 64 * period, value.data(), period);
        }
        std::memcpy(data + 16 * period, data, 16 * period);
        std::memcpy(data + 32 * period, data, 32 * period);
    }
}

// The main extent is a power of two in periods. Seed two independent copies
// from each input chunk, then keep the same small prefix hot for bulk copies.
template <std::size_t Count> void repeatFromTile(char* output, std::string_view value) noexcept
{
    constexpr std::size_t kTileBytes = 4096;
    constexpr std::size_t kChunk = 64;
    const auto period = value.size();
    if (period % kChunk == 0)
    {
        // Align the bulk writes, then use an odd number of periods per tile.
        // This avoids repeatedly copying between identical page offsets.
        auto extent = Count * period;
        void* aligned = output;
        std::align(kChunk, 1, aligned, extent);
        auto* const base = static_cast<char*>(aligned);
        std::memcpy(output, value.data(), period);
        std::memcpy(output + period, value.data(), Count * period - extent);
        auto initialized = period;
        while (initialized < kTileBytes)
        {
            std::memcpy(base + initialized, base, initialized);
            initialized *= 2;
        }
        const auto extra = initialized - period;
        std::memcpy(base + initialized, base, extra);
        const auto tile = initialized + extra;
        auto written = tile;
        while (tile <= extent - written)
        {
            std::memcpy(base + written, base, tile);
            written += tile;
        }
        std::memcpy(base + written, base, extent - written);
        return;
    }
    const auto seed = [&](std::size_t offset)
    {
        std::array<char, kChunk> bytes;
        std::memcpy(bytes.data(), value.data() + offset, kChunk);
        std::memcpy(output + offset, bytes.data(), kChunk);
        std::memcpy(output + period + offset, bytes.data(), kChunk);
    };
    std::size_t offset = 0;
    for (; offset + kChunk <= period; offset += kChunk)
    {
        seed(offset);
    }
    if (offset != period)
    {
        seed(period - kChunk);
    }
    constexpr auto pairedPeriods = Count - Count % 2;
    const auto extent = pairedPeriods * period;
    if constexpr (Count % 2 != 0)
    {
        std::memcpy(output + extent, value.data(), period);
    }
    auto tile = 2 * period;
    while (tile < kTileBytes)
    {
        std::memcpy(output + tile, output, tile);
        tile *= 2;
    }
    for (auto written = tile; written < extent; written += tile)
    {
        std::memcpy(output + written, output, tile);
    }
}

// C++23 supplies final string storage without a redundant zero-fill. Its
// callback must not throw: expose only the initialized empty prefix on failure,
// then resume ordinary allocation/cancellation propagation outside the callback.
template <class Fill>
[[nodiscard]] std::pmr::string create(std::size_t size, std::pmr::memory_resource* memory, Fill fill)
{
    std::pmr::string result(memory);
    std::exception_ptr failure;
    result.resize_and_overwrite(size,
                                [&](char* data, std::size_t) noexcept
                                {
                                    try
                                    {
                                        fill(std::span(data, size));
                                        return size;
                                    }
                                    catch (...)
                                    {
                                        failure = std::current_exception();
                                        return std::size_t{0};
                                    }
                                });
    if (failure)
    {
        std::rethrow_exception(failure);
    }
    return result;
}
} // namespace text_detail

[[nodiscard]] inline std::size_t repeatedTextSize(std::size_t bytes, std::uint64_t count)
{
    if (bytes == 0 || count == 0)
    {
        return 0;
    }
    if (bytes > text_detail::kMaximumBytes || count > text_detail::kMaximumBytes / bytes)
    {
        throw std::length_error("text repetition exceeds the supported object size");
    }
    return bytes * static_cast<std::size_t>(count);
}

// Destination is final, unpublished storage with exactly repeatedTextSize bytes.
// Doubling copies disjoint ranges and avoids one tiny copy per repetition.
template <class Checkpoint = UnmeteredWork>
void repeatTextTo(std::span<char> destination, std::string_view value, Checkpoint checkpoint = {})
{
    if (destination.empty())
    {
        return;
    }
    if constexpr (std::is_same_v<Checkpoint, UnmeteredWork>)
    {
        auto* const data = destination.data();
        const auto period = value.size();
        std::size_t initialized = period;
        if (period > 1 && period <= destination.size() / 32 && text_detail::fillUniformRepeat(destination, value))
        {
            return;
        }
        if (period < 128 && period <= destination.size() / 8)
        {
            if (period == 1)
            {
                std::memset(data, static_cast<unsigned char>(value.front()), destination.size());
                return;
            }
            text_detail::seedShortPeriods<8>(data, value);
            initialized *= 8;
        }
        else
        {
            std::memcpy(data, value.data(), period);
        }
        while (initialized < destination.size())
        {
            const auto count = std::min(initialized, destination.size() - initialized);
            std::memcpy(data + initialized, data, count);
            initialized += count;
        }
        return;
    }
    text_detail::copy(destination.first(value.size()), value, checkpoint);
    std::size_t initialized = value.size();
    while (initialized < destination.size())
    {
        const auto count = std::min(initialized, destination.size() - initialized);
        text_detail::copy(
            destination.subspan(initialized, count), std::string_view(destination.data(), count), checkpoint);
        initialized += count;
    }
}

// Seed 16 periods for a power of two, or 17 to carry one extra period.
// Each doubling reads [0, group) and writes from group + extra onward.
template <std::size_t Count> void repeatFixedTextTo(std::span<char> destination, std::string_view value) noexcept
{
    constexpr auto extra = Count % 2;
    if constexpr (Count >= 33 && Count <= std::numeric_limits<std::size_t>::max() / 128 &&
                  std::has_single_bit(Count - extra))
    {
        const auto period = value.size();
        if (period >= 2 && period < 128 && destination.size() == Count * period)
        {
            if (text_detail::fillUniformRepeat(destination, value))
            {
                return;
            }
            auto* const data = destination.data();
            if constexpr (Count == 64 || Count == 65)
            {
                text_detail::withShortPeriodWidth(period, [&]<std::size_t Width>()
                {
                    text_detail::writeShortFixedPeriods<Count, Width>(data, value);
                });
                return;
            }
            text_detail::seedShortPeriods<16 + extra>(data, value);
            for (std::size_t group = 16; group < Count - extra; group *= 2)
            {
                std::memcpy(data + (group + extra) * period, data, group * period);
            }
            return;
        }
    }
    if constexpr (Count >= 32 && std::has_single_bit(Count - extra) &&
                  Count <= std::numeric_limits<std::size_t>::max() / 4096)
    {
        const auto period = value.size();
        if (period >= 256 && period <= 4096 && destination.size() == Count * period)
        {
            if (!text_detail::fillUniformRepeat(destination, value))
            {
                text_detail::repeatFromTile<Count>(destination.data(), value);
            }
            return;
        }
    }
    repeatTextTo(destination, value);
}

[[nodiscard]] inline std::size_t
repeatedSeparatedTextSize(std::size_t bytes, std::uint64_t count, std::size_t separatorBytes)
{
    if (count == 0)
    {
        return 0;
    }
    return text_detail::addSize(repeatedTextSize(bytes, count), repeatedTextSize(separatorBytes, count - 1));
}

// The checked extent is count values and count - 1 separators. Seed one
// complete period in final storage; its repeated prefix ends at the last value.
// Every doubling reads only initialized bytes and writes a disjoint suffix.
template <class Checkpoint = UnmeteredWork>
void repeatSeparatedTextTo(std::span<char> destination,
                           std::string_view value,
                           std::string_view separator,
                           Checkpoint checkpoint = {})
{
    if (destination.empty())
    {
        return;
    }
    std::size_t initialized = 0;
    if (!value.empty())
    {
        text_detail::copy(destination.first(value.size()), value, checkpoint);
        initialized = value.size();
    }
    if (!separator.empty() && initialized < destination.size())
    {
        text_detail::copy(destination.subspan(initialized, separator.size()), separator, checkpoint);
        initialized += separator.size();
    }
    while (initialized < destination.size())
    {
        const auto count = std::min(initialized, destination.size() - initialized);
        text_detail::copy(
            destination.subspan(initialized, count), std::string_view(destination.data(), count), checkpoint);
        initialized += count;
    }
}

template <class Read, class Checkpoint = UnmeteredWork>
[[nodiscard]] std::size_t
joinedTextSize(std::size_t count, Read read, std::string_view separator, Checkpoint checkpoint = {})
{
    if (count == 0)
    {
        return 0;
    }
    auto bytes = repeatedTextSize(separator.size(), static_cast<std::uint64_t>(count - 1));
    for (std::size_t index = 0; index < count; ++index)
    {
        checkpoint(1);
        const auto size = read(index).size();
        // The checked separator size and preceding iterations establish
        // bytes <= maximum; rechecking that same invariant adds no protection.
        if (size > text_detail::kMaximumBytes - bytes)
        {
            throw std::length_error("text join exceeds the supported object size");
        }
        bytes += size;
    }
    return bytes;
}

template <class Read, class Checkpoint = UnmeteredWork>
void joinTextTo(
    std::span<char> destination, std::size_t count, Read read, std::string_view separator, Checkpoint checkpoint = {})
{
    std::size_t position = 0;
    const auto append = [&](std::string_view value)
    {
        if (!value.empty())
        {
            // joinedTextSize checked every addition before this final buffer
            // was allocated; the rooted immutable inputs preserve those sizes.
            text_detail::copy(std::span(destination.data() + position, value.size()), value, checkpoint);
            position += value.size();
        }
    };
    for (std::size_t index = 0; index < count; ++index)
    {
        checkpoint(1);
        if (index != 0)
        {
            append(separator);
        }
        append(read(index));
    }
}

// The language producer guarantees valid UTF-8. Reverse complete scalar byte
// sequences without decoding/re-encoding them or constructing a position index.
template <class Checkpoint = UnmeteredWork>
void reverseCodepointsTo(std::span<char> destination, std::string_view value, Checkpoint checkpoint = {})
{
    if (destination.size() != value.size())
    {
        throw std::logic_error("reverse destination must preserve the input byte size");
    }
    auto* output = destination.data();
    std::size_t end = value.size();
    std::size_t written = 0;
    while (end != 0)
    {
        auto stop = std::is_same_v<Checkpoint, UnmeteredWork> ? 0 : end - std::min(text_detail::kWorkChunk, end);
        while (stop != 0 && (static_cast<std::uint8_t>(value[stop]) & 0xC0U) == 0x80U)
        {
            --stop;
        }
        checkpoint(static_cast<std::uint64_t>(end - stop));
        do
        {
            std::size_t start = end - 1;
            while (start != 0 && (static_cast<std::uint8_t>(value[start]) & 0xC0U) == 0x80U)
            {
                --start;
            }
            const auto width = end - start;
            // Valid UTF-8 has only these four widths. Fixed-size copies allow
            // ordinary compiler scalar loads/stores without an out-of-line
            // memmove call for every codepoint; the buffers are disjoint.
            switch (width)
            {
            case 1:
                output[written] = value[start];
                break;
            case 2:
                std::memcpy(destination.data() + written, value.data() + start, 2);
                break;
            case 3:
                std::memcpy(destination.data() + written, value.data() + start, 3);
                break;
            case 4:
                std::memcpy(destination.data() + written, value.data() + start, 4);
                break;
            default:
                throw std::logic_error("reverse requires valid UTF-8");
            }
            written += width;
            end = start;
        } while (end > stop);
    }
}

// An indexed byte reader supports both packed generated arrays and VM values.
// Validate before allocating an output, so malformed input never publishes a
// partial string or disguises allocation/cancellation failure as false.
template <class Read, class Checkpoint = UnmeteredWork>
[[nodiscard]] bool validUtf8Bytes(std::size_t count, Read read, Checkpoint checkpoint = {})
{
    std::size_t position = 0;
    std::size_t charged = 0;
    while (position < count)
    {
        if (position >= charged)
        {
            const auto amount = std::min(text_detail::kWorkChunk, count - charged);
            checkpoint(static_cast<std::uint64_t>(amount));
            charged += amount;
        }
        const auto first = read(position);
        if (first <= 0x7FU)
        {
            ++position;
            continue;
        }
        const std::size_t width = first >= 0xC2U && first <= 0xDFU   ? 2
                                  : first >= 0xE0U && first <= 0xEFU ? 3
                                  : first >= 0xF0U && first <= 0xF4U ? 4
                                                                     : 0;
        if (width == 0 || width > count - position)
        {
            return false;
        }
        std::array<char, 4> sequence{};
        sequence[0] = std::bit_cast<char>(static_cast<std::uint8_t>(first));
        for (std::size_t index = 1; index < width; ++index)
        {
            sequence[index] = std::bit_cast<char>(static_cast<std::uint8_t>(read(position + index)));
        }
        if (!unicode::decodeUtf8(std::string_view(sequence.data(), width), 0))
        {
            return false;
        }
        position += width;
    }
    return true;
}

template <class Read, class Checkpoint = UnmeteredWork>
void decodeUtf8BytesTo(std::span<char> destination, Read read, Checkpoint checkpoint = {})
{
    for (std::size_t start = 0; start < destination.size();)
    {
        const auto count = std::min(text_detail::kWorkChunk, destination.size() - start);
        checkpoint(static_cast<std::uint64_t>(count));
        for (std::size_t index = start; index < start + count; ++index)
        {
            destination[index] = std::bit_cast<char>(static_cast<std::uint8_t>(read(index)));
        }
        start += count;
    }
}

// Strings already contain valid UTF-8. Offsets name scalar boundaries, including
// the end sentinel; no persistent index, allocation or normalization is needed.
template <class Checkpoint = UnmeteredWork>
[[nodiscard]] bool
tryByteOffset(std::string_view value, std::uint64_t codepointOffset, std::uint64_t& output, Checkpoint checkpoint = {})
{
    if (codepointOffset > value.size())
    {
        return false;
    }
    std::size_t position = 0;
    std::uint64_t count = 0;
    while (position < value.size() && count < codepointOffset)
    {
        const auto start = position;
        const auto end = start + std::min(text_detail::kWorkChunk, value.size() - start);
        do
        {
            const auto first = static_cast<std::uint8_t>(value[position]);
            position += first < 0x80U ? 1U : first < 0xE0U ? 2U : first < 0xF0U ? 3U : 4U;
            ++count;
        } while (position < end && count < codepointOffset);
        checkpoint(static_cast<std::uint64_t>(position - start));
    }
    if (count != codepointOffset)
    {
        return false;
    }
    output = static_cast<std::uint64_t>(position);
    return true;
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] bool
tryCodepointOffset(std::string_view value, std::uint64_t byteOffset, std::uint64_t& output, Checkpoint checkpoint = {})
{
    if (byteOffset > value.size() ||
        (byteOffset < value.size() && (static_cast<std::uint8_t>(value[byteOffset]) & 0xC0U) == 0x80U))
    {
        return false;
    }
    const auto end = static_cast<std::size_t>(byteOffset);
    std::uint64_t count = 0;
    for (std::size_t start = 0; start < end;)
    {
        const auto size = std::min(text_detail::kWorkChunk, end - start);
        checkpoint(static_cast<std::uint64_t>(size));
        const auto part = value.substr(start, size);
        count += static_cast<std::uint64_t>(std::count_if(part.begin(),
                                                          part.end(),
                                                          [](char byte)
                                                          {
                                                              return (static_cast<std::uint8_t>(byte) & 0xC0U) != 0x80U;
                                                          }));
        start += size;
    }
    output = count;
    return true;
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] std::pmr::string
repeatText(std::string_view value, std::uint64_t count, std::pmr::memory_resource* memory, Checkpoint checkpoint = {})
{
    return text_detail::create(repeatedTextSize(value.size(), count),
                               memory,
                               [&](std::span<char> destination)
                               {
                                   repeatTextTo(destination, value, checkpoint);
                               });
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] std::pmr::string repeatSeparatedText(std::string_view value,
                                                   std::uint64_t count,
                                                   std::string_view separator,
                                                   std::pmr::memory_resource* memory,
                                                   Checkpoint checkpoint = {})
{
    return text_detail::create(repeatedSeparatedTextSize(value.size(), count, separator.size()),
                               memory,
                               [&](std::span<char> destination)
                               {
                                   repeatSeparatedTextTo(destination, value, separator, checkpoint);
                               });
}

template <class Read, class Checkpoint = UnmeteredWork>
[[nodiscard]] std::pmr::string joinText(std::size_t count,
                                        Read read,
                                        std::string_view separator,
                                        std::pmr::memory_resource* memory,
                                        Checkpoint checkpoint = {})
{
    return text_detail::create(joinedTextSize(count, read, separator, checkpoint),
                               memory,
                               [&](std::span<char> destination)
                               {
                                   joinTextTo(destination, count, read, separator, checkpoint);
                               });
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] std::pmr::string
reverseCodepoints(std::string_view value, std::pmr::memory_resource* memory, Checkpoint checkpoint = {})
{
    return text_detail::create(value.size(),
                               memory,
                               [&](std::span<char> destination)
                               {
                                   reverseCodepointsTo(destination, value, checkpoint);
                               });
}
} // namespace litrity::runtime::stdlib
