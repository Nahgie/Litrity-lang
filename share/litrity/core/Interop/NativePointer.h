#pragma once

#include <cstdint>
#include <optional>
#include <limits>

namespace litrity::interop
{
// Invocation-local registered-call carriers; pointers are never serialized.
static_assert(sizeof(std::uintptr_t) <= sizeof(std::uint64_t));

[[nodiscard]] inline std::uint64_t encodeNativePointer(const void* pointer) noexcept
{
    return pointer ? static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(pointer)) : 0;
}

[[nodiscard]] inline std::optional<void*> decodeNativePointer(std::uint64_t bits) noexcept
{
    if (bits > std::numeric_limits<std::uintptr_t>::max())
    {
        return std::nullopt;
    }
    return bits ? reinterpret_cast<void*>(static_cast<std::uintptr_t>(bits)) : nullptr;
}
}
