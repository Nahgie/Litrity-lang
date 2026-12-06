#pragma once

#include <algorithm>
#include <cstddef>
#include <stop_token>
#include <string_view>

namespace litrity::lexical
{

inline constexpr std::size_t kScanBlockBytes = 4096;

struct ScanResult
{
    ScanResult(std::size_t matchedBytes, bool wasCancelled) noexcept
        : matched(matchedBytes)
        , cancelled(wasCancelled)
    {
    }

    std::size_t matched;
    bool cancelled;
};

// Predicates classify one byte without changing the input. Keeping the cursor
// local lets the compiler inline the classification and batch source accesses.
template <typename Predicate>
[[nodiscard]] ScanResult scanPrefix(std::string_view input, const std::stop_token& stop, Predicate matches)
{
    const auto blockBytes = stop.stop_possible() ? kScanBlockBytes : input.size();
    std::size_t position = 0;
    while (position < input.size())
    {
        if (stop.stop_requested())
        {
            return {position, true};
        }
        const auto end = position + std::min<std::size_t>(blockBytes, input.size() - position);
        while (position < end && matches(input[position]))
        {
            ++position;
        }
        if (position != end)
        {
            return {position, stop.stop_requested()};
        }
    }
    return {position, stop.stop_requested()};
}

// Return the bytes before the delimiter, or the whole input when absent.
// Standard-library byte search avoids decoding or visiting comment/raw text
// one byte at a time. Only cancellable scans split the input into blocks.
[[nodiscard]] inline ScanResult
findCharacter(std::string_view input, char delimiter, const std::stop_token& stop) noexcept
{
    const auto blockBytes = stop.stop_possible() ? kScanBlockBytes : input.size();
    std::size_t position = 0;
    while (position < input.size())
    {
        if (stop.stop_requested())
        {
            return {position, true};
        }
        const auto count = std::min<std::size_t>(blockBytes, input.size() - position);
        const auto found = input.substr(position, count).find(delimiter);
        if (found != std::string_view::npos)
        {
            return {position + found, stop.stop_requested()};
        }
        position += count;
    }
    return {position, stop.stop_requested()};
}

} // namespace litrity::lexical
