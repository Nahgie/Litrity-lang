#pragma once

#include "Concurrency/CacheIsolation.h"
#include <atomic>
#include <cstdint>
#include <expected>
#include <memory_resource>

namespace litrity::concurrency
{
enum class WorkQueueError : std::uint8_t
{
    InvalidCapacity,
    OutOfMemory,
    InternalFailure,
    ResourceLimit
};

// Cyclic cursors guide selection; only each cell's acquire CAS grants ownership.
// Serial use is FIFO. Concurrent selection may pass an unpublished reservation.
// Try paths add no mutex/spinlock/allocation; standard atomics need not be
// lock-free on the target, and these paths are not wait-free. False is not
// an exact concurrent size observation while publication/recycling is pending.
class WorkQueue
{
public:
    WorkQueue() noexcept = default;
    ~WorkQueue();
    WorkQueue(const WorkQueue&) = delete;
    WorkQueue& operator=(const WorkQueue&) = delete;
    [[nodiscard]] std::expected<void, WorkQueueError>
    initialize(std::uint32_t capacity, std::pmr::memory_resource* resource = std::pmr::get_default_resource()) noexcept;
    [[nodiscard]] bool tryPush(std::uint32_t value) noexcept;
    [[nodiscard]] bool tryPop(std::uint32_t& value) noexcept;

private:
    enum class Phase : std::uint32_t
    {
        Free,
        Writing,
        Ready,
        Reading
    };

    struct Cell
    {
        std::atomic<Phase> phase{Phase::Free};
        std::uint32_t value = 0;
    };

    struct alignas(kCacheIsolationAlignment) Cursor
    {
        std::atomic<std::uint32_t> position{0};
    };

    [[nodiscard]] static bool claimCell(Cell& cell, Phase observed, Phase available, Phase owned) noexcept;
    [[nodiscard]] Cell* claim(Cursor& cursor, Phase available, Phase owned) noexcept;
    Cell* cells_ = nullptr;
    std::pmr::memory_resource* resource_ = nullptr;
    std::uint32_t capacity_ = 0;
    Cursor write_;
    Cursor read_;
    friend struct WorkQueueTestAccess;
};
}
