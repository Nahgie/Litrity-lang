#pragma once

#include <cstddef>
#include <new>

namespace litrity::concurrency
{
inline constexpr std::size_t kCacheIsolationAlignment = std::hardware_destructive_interference_size;
}
