#pragma once

#include "Runtime/StandardLibrary/Kernel.h"
#include "Runtime/UnicodeCore.h"

#include <limits>
#include <memory_resource>
#include <streambuf>
#include <string>

namespace litrity::runtime::stdlib::file_token_detail
{
enum class Result : std::uint8_t
{
    Data,
    End,
    InvalidText,
    IoError
};

[[nodiscard]] inline constexpr bool separator(std::char_traits<char>::int_type value) noexcept
{
    return value == 32 || (value >= 9 && value <= 13);
}

// The current streambuf character is never consumed when it is the trailing
// delimiter. This composes token/line reads without a private lookahead buffer.
template <class Checkpoint>
[[nodiscard]] Result read(std::streambuf& source,
                          std::pmr::string& output,
                          std::uint64_t& consumed,
                          std::uint64_t maximum,
                          Checkpoint checkpoint)
{
    using Traits = std::char_traits<char>;
    auto current = source.sgetc();
    const auto advance = [&]() -> bool
    {
        if (consumed == maximum)
        {
            return false;
        }
        checkpoint(1);
        ++consumed;
        current = source.snextc();
        return true;
    };
    while (separator(current))
    {
        if (!advance())
        {
            return Result::IoError;
        }
    }
    while (!Traits::eq_int_type(current, Traits::eof()) && !separator(current))
    {
        output.push_back(Traits::to_char_type(current));
        if (!advance())
        {
            return Result::IoError;
        }
    }
    if (output.empty())
    {
        return Result::End;
    }
    checkpoint(static_cast<std::uint64_t>(output.size()));
    return unicode::isValidUtf8(output) ? Result::Data : Result::InvalidText;
}
}
