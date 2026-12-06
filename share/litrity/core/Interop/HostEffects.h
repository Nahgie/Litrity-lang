#pragma once

#include <cstdint>

namespace litrity::interop
{
enum class HostExecutor : std::uint8_t
{
    Caller,
    Main,
    Worker,
    Blocking
};
enum class HostObjectKind : std::uint8_t
{
    None,
    Unique,
    Immutable
};

struct HostObjectType
{
    HostObjectKind kind = HostObjectKind::None;
    HostExecutor executor = HostExecutor::Caller;
    bool operator==(const HostObjectType&) const = default;
};

[[nodiscard]] constexpr bool validHostObjectType(HostObjectType type) noexcept
{
    switch (type.kind)
    {
    case HostObjectKind::None:
        return type.executor == HostExecutor::Caller;
    case HostObjectKind::Unique:
    case HostObjectKind::Immutable:
        return type.executor <= HostExecutor::Blocking;
    default:
        return false;
    }
}

[[nodiscard]] constexpr std::uint32_t hostObjectTypeBits(HostObjectType type) noexcept
{
    return static_cast<std::uint32_t>(type.kind) | (static_cast<std::uint32_t>(type.executor) << 8);
}

[[nodiscard]] constexpr HostObjectType hostObjectTypeFromBits(std::uint32_t bits) noexcept
{
    return {static_cast<HostObjectKind>(bits & 255), static_cast<HostExecutor>((bits >> 8) & 255)};
}

[[nodiscard]] constexpr bool validHostObjectTypeBits(std::uint32_t bits) noexcept
{
    return bits <= 65535 && validHostObjectType(hostObjectTypeFromBits(bits));
}

inline constexpr std::uint32_t kHostMayAllocate = 1;
inline constexpr std::uint32_t kHostMayBlock = 2;

[[nodiscard]] constexpr bool supportsHostEffects(HostExecutor executor, std::uint32_t effects) noexcept
{
    switch (executor)
    {
    case HostExecutor::Caller:
    case HostExecutor::Main:
    case HostExecutor::Worker:
        return (effects & ~kHostMayAllocate) == 0;
    case HostExecutor::Blocking:
        return (effects & ~(kHostMayAllocate | kHostMayBlock)) == 0;
    default:
        return false;
    }
}

[[nodiscard]] constexpr bool requiresConcurrentHost(HostExecutor executor) noexcept
{
    return executor == HostExecutor::Worker || executor == HostExecutor::Blocking;
}
}
