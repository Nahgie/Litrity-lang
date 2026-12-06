#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>

namespace litrity::runtime
{

// A physical cache or buffer cannot exceed the target's addressable object size.
// Keep its logical ceiling intact until after this explicit representability check.
[[nodiscard]] constexpr std::size_t physicalSizeLimit(std::uintmax_t ceiling) noexcept
{
    constexpr auto maximum = std::numeric_limits<std::size_t>::max();
    return ceiling > maximum ? maximum : static_cast<std::size_t>(ceiling);
}

}
