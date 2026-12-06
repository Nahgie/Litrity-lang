#pragma once

#include "Diagnostics/DiagnosticRegistry.h"

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <type_traits>
#include <utility>

namespace litrity::runtime
{
[[nodiscard]] constexpr bool arrayTransferRange(std::size_t size, std::uint64_t start, std::uint64_t count) noexcept
{
    return !std::cmp_greater(start, size) && !std::cmp_greater(count, size - static_cast<std::size_t>(start));
}

// Each span denotes a real contiguous array of trivial storage objects. The
// caller has validated both ranges and detached any shared destination owner.
template <class T, class Source, class Checkpoint>
    requires(std::is_trivially_copyable_v<T> && std::same_as<T, std::remove_const_t<Source>>)
void copyContiguousArrayRange(std::span<T> destination,
                              std::span<Source> source,
                              std::size_t to,
                              std::size_t from,
                              std::size_t count,
                              bool sameArray,
                              Checkpoint checkpoint)
{
    constexpr std::size_t kChunk = 256;
    if (sameArray && to > from && to - from < count)
    {
        for (auto remaining = count; remaining != 0;)
        {
            const auto chunk = std::min(kChunk, remaining);
            checkpoint(chunk);
            std::copy_backward(source.begin() + static_cast<std::ptrdiff_t>(from + remaining - chunk),
                               source.begin() + static_cast<std::ptrdiff_t>(from + remaining),
                               destination.begin() + static_cast<std::ptrdiff_t>(to + remaining));
            remaining -= chunk;
        }
    }
    else
    {
        for (std::size_t done = 0; done < count;)
        {
            const auto chunk = std::min(kChunk, count - done);
            checkpoint(chunk);
            std::copy(source.begin() + static_cast<std::ptrdiff_t>(from + done),
                      source.begin() + static_cast<std::ptrdiff_t>(from + done + chunk),
                      destination.begin() + static_cast<std::ptrdiff_t>(to + done));
            done += chunk;
        }
    }
}

// Inputs have passed the complete range check. Direction preserves the original
// source values for overlap, with bounded cancellation points and no scratch.
template <class Copy, class Checkpoint>
[[nodiscard]] std::expected<void, DiagnosticCode> copyArrayRange(
    std::size_t destination, std::size_t source, std::size_t count, bool sameArray, Copy copy, Checkpoint checkpoint)
{
    constexpr std::size_t kChunk = 256;
    const bool backward = sameArray && destination > source && destination - source < count;
    for (std::size_t done = 0; done < count;)
    {
        const auto chunk = std::min(kChunk, count - done);
        checkpoint(chunk);
        for (std::size_t offset = 0; offset < chunk; ++offset)
        {
            const auto index = backward ? count - 1 - done - offset : done + offset;
            const auto copied = copy(destination + index, source + index);
            if (!copied)
            {
                return copied;
            }
        }
        done += chunk;
    }
    return {};
}
}
