#pragma once

#include "Runtime/MathFunctions.h"

#include <bit>
#include <concepts>
#include <cstdint>
#include <expected>
#include <limits>

namespace litrity::runtime
{
enum class BitFunction : std::uint8_t
{
    Popcount,
    CountLeadingZeros,
    CountTrailingZeros,
    CountLeadingOnes,
    CountTrailingOnes,
    RotateLeft,
    RotateRight,
    HasSingleBit,
    BitWidth,
    BitFloor,
    BitCeil,
    ReverseBytes,
};

template <std::unsigned_integral U>
    requires(!std::same_as<U, bool> && sizeof(U) <= sizeof(std::uint64_t))
[[nodiscard]] constexpr std::expected<std::uint64_t, MathError>
bitFunction(BitFunction operation, U value, std::uint32_t count = 0) noexcept
{
    constexpr auto kWidth = std::numeric_limits<U>::digits;
    switch (operation)
    {
    case BitFunction::Popcount:
        return static_cast<std::uint64_t>(std::popcount(value));
    case BitFunction::CountLeadingZeros:
        return static_cast<std::uint64_t>(std::countl_zero(value));
    case BitFunction::CountTrailingZeros:
        return static_cast<std::uint64_t>(std::countr_zero(value));
    case BitFunction::CountLeadingOnes:
        return static_cast<std::uint64_t>(std::countl_one(value));
    case BitFunction::CountTrailingOnes:
        return static_cast<std::uint64_t>(std::countr_one(value));
    case BitFunction::RotateLeft:
        return std::rotl(value, static_cast<int>(count % kWidth));
    case BitFunction::RotateRight:
        return std::rotr(value, static_cast<int>(count % kWidth));
    case BitFunction::HasSingleBit:
        return static_cast<std::uint64_t>(std::has_single_bit(value));
    case BitFunction::BitWidth:
        return static_cast<std::uint64_t>(std::bit_width(value));
    case BitFunction::BitFloor:
        return std::bit_floor(value);
    case BitFunction::BitCeil:
        if (value > (std::uint64_t{1} << (kWidth - 1)))
        {
            return std::unexpected(MathError::InvalidArgument);
        }
        return std::bit_ceil(value);
    case BitFunction::ReverseBytes:
        return std::byteswap(value);
    }
    return std::unexpected(MathError::InvalidOperation);
}
} // namespace litrity::runtime
