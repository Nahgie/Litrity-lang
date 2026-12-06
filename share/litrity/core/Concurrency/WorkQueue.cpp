#include "Concurrency/WorkQueue.h"
#include "Runtime/OperationFailure.h"
#include <cstdint>
#include <bit>
#include <limits>
#include <memory>
#include <utility>

namespace litrity::concurrency
{
WorkQueue::~WorkQueue()
{
    if (!cells_)
    {
        return;
    }

    std::destroy_n(cells_, capacity_);
    resource_->deallocate(cells_, sizeof(Cell) * capacity_, alignof(Cell));
}

std::expected<void, WorkQueueError> WorkQueue::initialize(std::uint32_t capacity,
                                                          std::pmr::memory_resource* resource) noexcept
{
    if (cells_ || !resource || capacity < 2 || capacity > (std::uint32_t{1} << 30) || !std::has_single_bit(capacity) ||
        std::cmp_greater(capacity, std::numeric_limits<std::size_t>::max() / sizeof(Cell)))
    {
        return std::unexpected(WorkQueueError::InvalidCapacity);
    }

    void* storage = nullptr;
    try
    {
        storage = resource->allocate(sizeof(Cell) * capacity, alignof(Cell));
    }
    catch (const runtime::OperationFailure& failure)
    {
        switch (failure.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            return std::unexpected(WorkQueueError::OutOfMemory);
        case runtime::OperationFailureKind::ResourceLimit:
            return std::unexpected(WorkQueueError::ResourceLimit);
        default:
            return std::unexpected(WorkQueueError::InternalFailure);
        }
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(WorkQueueError::OutOfMemory);
    }
    catch (...)
    {
        return std::unexpected(WorkQueueError::InternalFailure);
    }

    cells_ = static_cast<Cell*>(storage);
    resource_ = resource;
    capacity_ = capacity;
    std::uninitialized_value_construct_n(cells_, capacity);
    return {};
}

bool WorkQueue::claimCell(Cell& cell, Phase observed, Phase available, Phase owned) noexcept
{
    while (observed == available)
    {
        if (cell.phase.compare_exchange_weak(observed, owned, std::memory_order_acquire, std::memory_order_relaxed))
        {
            return true;
        }
    }
    return false;
}

WorkQueue::Cell* WorkQueue::claim(Cursor& cursor, Phase available, Phase owned) noexcept
{
    if (!cells_)
    {
        return nullptr;
    }

    const auto start = cursor.position.load(std::memory_order_relaxed);
    for (std::uint32_t offset = 0; offset < capacity_; ++offset)
    {
        const auto index = (start + offset) & (capacity_ - 1);
        auto& cell = cells_[index];

        // A repeated phase value is safe: the successful RMW acquires the current
        // release, not the publication observed before another ownership cycle.
        if (claimCell(cell, cell.phase.load(std::memory_order_relaxed), available, owned))
        {
            cursor.position.store(index + 1, std::memory_order_relaxed);
            return &cell;
        }
    }

    return nullptr;
}

bool WorkQueue::tryPush(std::uint32_t value) noexcept
{
    auto* cell = claim(write_, Phase::Free, Phase::Writing);
    if (!cell)
    {
        return false;
    }

    cell->value = value;
    cell->phase.store(Phase::Ready, std::memory_order_release);
    return true;
}

bool WorkQueue::tryPop(std::uint32_t& value) noexcept
{
    auto* cell = claim(read_, Phase::Ready, Phase::Reading);
    if (!cell)
    {
        return false;
    }

    const auto result = cell->value;
    cell->phase.store(Phase::Free, std::memory_order_release);

    value = result;
    return true;
}
}
