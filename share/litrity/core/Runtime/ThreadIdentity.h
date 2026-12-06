#pragma once

#include <atomic>
#include <cstdint>
#include <limits>

namespace litrity::runtime
{
// Private same-image identity for an entire thread lifetime. Standard thread
// IDs and TLS addresses may be reused after exit; neither can enforce an
// affinity contract whose owner outlives its creation thread. Only first use
// touches the counter; warm affinity checks read an immutable TLS scalar.
[[nodiscard]] inline std::uint64_t currentThreadIdentity() noexcept
{
    static std::atomic<std::uint64_t> next{1};
    thread_local const std::uint64_t identity = []() noexcept
    {
        auto value = next.load(std::memory_order_relaxed);
        while (value != (std::numeric_limits<std::uint64_t>::max)())
        {
            if (next.compare_exchange_weak(value, value + 1, std::memory_order_relaxed))
            {
                return value;
            }
        }
        return std::uint64_t{0}; // Exhaustion cannot authorize another thread.
    }();
    return identity;
}
}
