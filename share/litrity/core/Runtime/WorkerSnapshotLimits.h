#pragma once

#include <cstdint>
#include "Runtime/PhysicalSize.h"
#include <cstddef>

namespace litrity::runtime
{

inline constexpr std::size_t kMaximumWorkerSnapshotValues =
    ::litrity::runtime::physicalSizeLimit(std::uint64_t{1024} * 1024U);
inline constexpr std::size_t kMaximumWorkerSnapshotDepth = 256;

}
