#pragma once

#include "Runtime/StandardLibrary/Kernel.h"

#include <bit>
#include <cstdint>
#include <expected>
#include <limits>
#include <random>
#include <span>
#include <utility>

namespace litrity::runtime::stdlib
{
class RandomState
{
public:
    explicit RandomState(std::uint64_t seed) noexcept
        : engine_(seed)
    {
    }

    [[nodiscard]] std::uint64_t nextU64() noexcept
    {
        return static_cast<std::uint64_t>(engine_());
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] std::expected<std::uint64_t, ParseError>
    uniformU64(std::uint64_t lower, std::uint64_t upper, Checkpoint checkpoint = {})
    {
        if (lower > upper)
        {
            return std::unexpected(ParseError::InvalidArgument);
        }
        if (lower == upper)
        {
            return lower;
        }
        const std::uint64_t extent = upper - lower + std::uint64_t{1};
        if (extent == 0)
        {
            checkpoint(1);
            return nextU64();
        }
        const std::uint64_t threshold = (std::uint64_t{0} - extent) % extent;
        for (;;)
        {
            checkpoint(1);
            const std::uint64_t value = nextU64();
            if (value >= threshold)
            {
                return lower + value % extent;
            }
        }
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] std::expected<std::int64_t, ParseError>
    uniformI64(std::int64_t lower, std::int64_t upper, Checkpoint checkpoint = {})
    {
        constexpr std::uint64_t kSign = std::uint64_t{1} << 63;
        const auto result = uniformU64(
            std::bit_cast<std::uint64_t>(lower) ^ kSign, std::bit_cast<std::uint64_t>(upper) ^ kSign, checkpoint);
        if (!result)
        {
            return std::unexpected(result.error());
        }
        return std::bit_cast<std::int64_t>(*result ^ kSign);
    }

    [[nodiscard]] float uniformF32() noexcept
    {
        static_assert(std::numeric_limits<float>::is_iec559 && std::numeric_limits<float>::digits == 24);
        return static_cast<float>(nextU64() >> 40) * 0x1p-24F;
    }

    [[nodiscard]] double uniformF64() noexcept
    {
        static_assert(std::numeric_limits<double>::is_iec559 && std::numeric_limits<double>::digits == 53);
        return static_cast<double>(nextU64() >> 11) * 0x1p-53;
    }

    template <class T, class Checkpoint = UnmeteredWork> void shuffle(std::span<T> values, Checkpoint checkpoint = {})
    {
        for (std::size_t count = values.size(); count > 1; --count)
        {
            const auto index = uniformU64(0, static_cast<std::uint64_t>(count - 1), checkpoint);
            using std::swap;
            swap(values[count - 1], values[static_cast<std::size_t>(*index)]);
        }
    }

private:
    std::mt19937_64 engine_;
};
}
