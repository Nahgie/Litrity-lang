#pragma once

#include <atomic>

namespace litrity::concurrency
{
// One designated waiter, any number of producers. Arm before rechecking the
// work condition. Both sides modify this word even when no wake is needed,
// ordering publication against registration without a wrapping event counter.
class ParkEvent
{
public:
    void arm() noexcept
    {
        armed_.exchange(true, std::memory_order_acq_rel);
    }

    void disarm() noexcept
    {
        armed_.exchange(false, std::memory_order_acq_rel);
    }

    void signal() noexcept
    {
        if (armed_.exchange(false, std::memory_order_acq_rel))
        {
            armed_.notify_one();
        }
    }

    void wait() const noexcept
    {
        while (armed_.load(std::memory_order_acquire))
        {
            armed_.wait(true, std::memory_order_acquire);
        }
    }

private:
    std::atomic<bool> armed_{false};
};
}
