#pragma once

#include <atomic>
#include <cstdint>

namespace litrity::runtime
{
// One invocation and its joined descendants share this counter. The owner may
// reset it only before entry or after every descendant has stopped using it.
class ExecutionWorkBudget
{
public:
    explicit ExecutionWorkBudget(std::uint64_t maximum = 0) noexcept
        : maximum_(maximum)
        , remaining_(maximum)
    {
    }

    ExecutionWorkBudget(const ExecutionWorkBudget&) = delete;
    ExecutionWorkBudget& operator=(const ExecutionWorkBudget&) = delete;

    [[nodiscard]] bool enabled() const noexcept
    {
        return maximum_ != 0;
    }

    [[nodiscard]] bool consume(std::uint64_t amount = 1) noexcept
    {
        if (!enabled() || amount == 0)
        {
            return true;
        }

        if (!shared_)
        {
            if (amount > exclusiveRemaining_)
            {
                return false;
            }
            exclusiveRemaining_ -= amount;
            return true;
        }

        return consumeSharedCredit(amount);
    }

    // Callers that never enter exclusive mode avoid a mode branch per debit.
    [[nodiscard]] bool consumeShared(std::uint64_t amount = 1) noexcept
    {
        if (!enabled() || amount == 0)
        {
            return true;
        }

        return consumeSharedCredit(amount);
    }

    void reset() noexcept
    {
        if (!enabled())
        {
            return;
        }

        shared_ = true;
        remaining_.store(maximum_, std::memory_order_relaxed);
    }

    void resetExclusive() noexcept
    {
        if (!enabled())
        {
            return;
        }

        shared_ = false;
        exclusiveRemaining_ = maximum_;
    }

    // Only the exclusive owner promotes, before publishing any task. Scheduler
    // publication makes both the mode and exact remaining credit visible.
    // Once shared, no writer changes the mode until every descendant joins.
    void share() noexcept
    {
        if (!enabled() || shared_)
        {
            return;
        }

        remaining_.store(exclusiveRemaining_, std::memory_order_relaxed);
        shared_ = true;
    }

    [[nodiscard]] std::uint64_t remaining() const noexcept
    {
        return shared_ ? remaining_.load(std::memory_order_relaxed) : exclusiveRemaining_;
    }

private:
    [[nodiscard]] bool consumeSharedCredit(std::uint64_t amount) noexcept
    {
        auto remaining = remaining_.load(std::memory_order_relaxed);
        while (remaining >= amount)
        {
            if (remaining_.compare_exchange_weak(
                    remaining, remaining - amount, std::memory_order_relaxed, std::memory_order_relaxed))
            {
                return true;
            }
        }

        return false;
    }

    const std::uint64_t maximum_;
    // This word only arbitrates credit; it does not publish payloads or replace
    // the scheduler's acquire/release lifetime and cancellation synchronization.
    std::atomic<std::uint64_t> remaining_;
    std::uint64_t exclusiveRemaining_ = 0;
    bool shared_ = true;
};
}
