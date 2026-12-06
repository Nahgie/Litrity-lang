#pragma once

#include <cstdint>

namespace litrity::runtime
{
inline constexpr std::uint32_t kDefaultMaximumCallDepth = 1024;
inline constexpr std::uint32_t kMaximumCallDepth = 65536;

struct CallLimits
{
    // Zero selects the default depth or disables the separate logical byte cap.
    std::uint32_t maximumCallDepth = 0;
    std::uint64_t maximumStackBytes = 0;

    [[nodiscard]] constexpr bool valid() const noexcept
    {
        return maximumCallDepth <= kMaximumCallDepth;
    }

    [[nodiscard]] constexpr std::uint32_t selectedCallDepth() const noexcept
    {
        return maximumCallDepth == 0 ? kDefaultMaximumCallDepth : maximumCallDepth;
    }
};

// Portable accounting units, independent of C++ object layout and payload size.
// Both counts are bounded u32 tables; their sum and the charge fit in u64.
[[nodiscard]] constexpr std::uint64_t logicalCallFrameBytes(std::uint32_t registers, std::uint32_t operations) noexcept
{
    return 64 + 16 * (static_cast<std::uint64_t>(registers) + operations);
}

[[nodiscard]] constexpr bool callFrameFits(std::uint64_t maximum, std::uint64_t active, std::uint64_t frame) noexcept
{
    return maximum == 0 || (active <= maximum && frame <= maximum - active);
}
}
