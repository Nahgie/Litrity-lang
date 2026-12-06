#pragma once

#include <atomic>
#include <cstdint>

namespace litrity::concurrency
{
// Reclamation gate for a stable slot, not mutual exclusion for job execution.
// Readers/queue entries retain leases concurrently. Reclamation succeeds only
// when its caller holds the sole lease; otherwise cleanup is deferred.
class SlotLease
{
public:
    enum class Release : std::uint8_t
    {
        Invalid,
        Active,
        Terminal
    };

    [[nodiscard]] bool publish() noexcept
    {
        auto expected = closed;
        return state_.compare_exchange_strong(expected, 0, std::memory_order_release, std::memory_order_relaxed);
    }

    [[nodiscard]] bool acquire() noexcept
    {
        auto state = state_.load(std::memory_order_relaxed);
        for (;;)
        {
            if ((state & closed) != 0 || (state & references) == references)
            {
                return false;
            }
            if (state_.compare_exchange_weak(state, state + 1, std::memory_order_acquire, std::memory_order_relaxed))
            {
                return true;
            }
        }
    }

    // Valid only for an owned lease. False preserves state on an invalid release.
    [[nodiscard]] bool release() noexcept
    {
        return releaseState() != Release::Invalid;
    }

    // Completion is published while the dispatcher still owns a lease. A
    // releaser learns whether to notify from the same RMW that drops its pin;
    // it must never inspect a possibly reused slot after dropping that pin.
    [[nodiscard]] bool markTerminal() noexcept
    {
        auto state = state_.load(std::memory_order_relaxed);
        for (;;)
        {
            if ((state & (closed | terminal)) != 0 || (state & references) == 0)
            {
                return false;
            }
            if (state_.compare_exchange_weak(state, state | terminal, std::memory_order_release))
            {
                return true;
            }
        }
    }

    [[nodiscard]] Release releaseState() noexcept
    {
        auto state = state_.load(std::memory_order_relaxed);
        for (;;)
        {
            if ((state & closed) != 0 || (state & references) == 0)
            {
                return Release::Invalid;
            }
            if (state_.compare_exchange_weak(state, state - 1, std::memory_order_release, std::memory_order_relaxed))
            {
                return (state & terminal) != 0 ? Release::Terminal : Release::Active;
            }
        }
    }

    [[nodiscard]] bool reclaimSoleLease() noexcept
    {
        auto expected = state_.load(std::memory_order_relaxed);
        if ((expected & closed) != 0 || (expected & references) != 1)
        {
            return false;
        }
        return state_.compare_exchange_strong(expected, closed, std::memory_order_acq_rel, std::memory_order_relaxed);
    }

    [[nodiscard]] std::uint32_t users() const noexcept
    {
        return state_.load(std::memory_order_acquire) & references;
    }

private:
    static constexpr std::uint32_t closed = std::uint32_t{1} << 31;
    static constexpr std::uint32_t terminal = std::uint32_t{1} << 30;
    static constexpr std::uint32_t references = terminal - 1;
    std::atomic<std::uint32_t> state_{closed};
};
}
