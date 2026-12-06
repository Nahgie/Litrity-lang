#pragma once

#include "Runtime/PhysicalSize.h"
#include <cstddef>
#include <cstdint>

namespace litrity::detail
{
// Private engineering controls, not source syntax or the public host C ABI.
// Opt-in until comparative measurements justify a normal default policy.
struct QuickeningOptions
{
    bool enabled = false;
    std::uint32_t hotThreshold = 64; // Function entries plus taken backedges.
    std::size_t maximumBytes = ::litrity::runtime::physicalSizeLimit(std::uint64_t{1024} * 1024U);
};

struct QuickeningStatistics
{
    std::size_t cacheBytes = 0; // Includes directory and actual vector capacities.
    std::size_t decodedFunctions = 0;
    std::uint64_t executedInstructions = 0;
    std::size_t allocationFallbacks = 0;
};
}
