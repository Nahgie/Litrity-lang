#pragma once

#include <cstdint>
#include <span>
#include <string_view>

namespace litrity::runtime::stdlib::time_zone_data
{
struct Transition
{
    std::int64_t epochSeconds;
    std::int32_t beforeSeconds;
    std::int32_t afterSeconds;
};

struct Zone
{
    std::uint32_t first;
    std::uint32_t count;
    std::int32_t initialSeconds;
};

struct Name
{
    std::string_view name;
    std::uint32_t zone;
};

inline constexpr std::string_view kVersion = "2026e";
inline constexpr std::int64_t kMinimumEpoch = -62167219200;
inline constexpr std::int64_t kMaximumEpoch = 253433923200;
inline constexpr std::int64_t kCycleStart = 13569465600;
inline constexpr std::int64_t kCycleSeconds = 12622780800;

extern const std::span<const Transition> kTransitionView;
extern const std::span<const Zone> kZoneView;
extern const std::span<const Name> kNameView;
extern const std::uint32_t kUtcIndex;

[[nodiscard]] inline std::span<const Transition> transitions() noexcept
{
    return kTransitionView;
}

[[nodiscard]] inline std::span<const Zone> zones() noexcept
{
    return kZoneView;
}

[[nodiscard]] inline std::span<const Name> names() noexcept
{
    return kNameView;
}

[[nodiscard]] inline std::uint32_t utcIndex() noexcept
{
    return kUtcIndex;
}
}
