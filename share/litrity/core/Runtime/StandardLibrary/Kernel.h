#pragma once

#include <cstdint>

namespace litrity::runtime::stdlib
{
// Internal kernels propagate allocation failures to their VM/generated boundary.
// A supplied checkpoint may similarly stop work; ordinary input failure is separate.
class UnmeteredWork
{
public:
    constexpr void operator()(std::uint64_t) const noexcept
    {
    }
};

enum class ParseError : std::uint8_t
{
    InvalidArgument,
    InvalidText,
    OutOfRange,
    InternalFailure
};
}
