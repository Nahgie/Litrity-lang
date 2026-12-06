#include "Concurrency/OperationControl.h"

namespace litrity::concurrency
{
namespace
{
bool terminal(OperationPhase phase) noexcept
{
    return phase == OperationPhase::Completed || phase == OperationPhase::Cancelled || phase == OperationPhase::Fatal;
}
} // namespace

OperationSnapshot OperationControl::snapshot() const noexcept
{
    const auto state = state_.load(std::memory_order_acquire);
    return {static_cast<OperationPhase>(state & kPhaseMask),
            static_cast<std::uint64_t>(state >> kEpochShift),
            (state & kCancellationBit) != 0,
            (state & kCancellationObservedBit) != 0,
            (state & kJoinedBit) != 0};
}

bool OperationControl::transition(OperationTicket ticket, OperationPhase from, OperationPhase to) noexcept
{
    if (ticket.owner != this)
    {
        return false;
    }
    auto state = state_.load(std::memory_order_acquire);
    for (;;)
    {
        if (static_cast<OperationPhase>(state & kPhaseMask) != from || (state >> kEpochShift) != ticket.epoch)
        {
            return false;
        }
        const std::uint64_t desired = (state & ~kPhaseMask) | static_cast<std::uint64_t>(to);
        if (state_.compare_exchange_weak(state, desired, std::memory_order_acq_rel))
        {
            return true;
        }
    }
}

bool OperationControl::schedule() noexcept
{
    return transition({this, 0}, OperationPhase::Created, OperationPhase::Scheduled);
}

std::expected<RunPermit, OperationControlError> OperationControl::acquireRun() noexcept
{
    auto state = state_.load(std::memory_order_acquire);
    for (;;)
    {
        if (static_cast<OperationPhase>(state & kPhaseMask) != OperationPhase::Scheduled)
        {
            return std::unexpected(OperationControlError::InvalidTransition);
        }
        const std::uint64_t epoch = state >> kEpochShift;
        if (!detail::runEpochAvailable(epoch))
        {
            return std::unexpected(OperationControlError::EpochExhausted);
        }
        const std::uint64_t nextEpoch = epoch + 1;
        const bool cancelled = (state & kCancellationBit) != 0;
        const std::uint64_t desired =
            (nextEpoch << kEpochShift) | (state & (kCancellationBit | kCancellationObservedBit)) |
            (cancelled ? kCancellationObservedBit : 0) | static_cast<std::uint64_t>(OperationPhase::Running);
        if (state_.compare_exchange_weak(state, desired, std::memory_order_acq_rel))
        {
            return RunPermit{{this, nextEpoch}, (desired & kCancellationBit) == 0};
        }
    }
}

bool OperationControl::suspend(OperationTicket ticket) noexcept
{
    return transition(ticket, OperationPhase::Running, OperationPhase::Suspended);
}

bool OperationControl::resume(OperationTicket ticket) noexcept
{
    return transition(ticket, OperationPhase::Suspended, OperationPhase::Scheduled);
}

bool OperationControl::signal() noexcept
{
    auto state = state_.load(std::memory_order_relaxed);
    for (;;)
    {
        const bool suspended = static_cast<OperationPhase>(state & kPhaseMask) == OperationPhase::Suspended;
        const std::uint64_t desired =
            suspended ? (state & ~kPhaseMask) | static_cast<std::uint64_t>(OperationPhase::Scheduled) : state;
        // A successful unchanged RMW is essential: it orders the producer's
        // completion before a later suspend and its subsequent child recheck.
        if (state_.compare_exchange_weak(state, desired, std::memory_order_acq_rel))
        {
            return suspended;
        }
    }
}

bool OperationControl::requestCancellation() noexcept
{
    auto state = state_.load(std::memory_order_acquire);
    for (;;)
    {
        if (terminal(static_cast<OperationPhase>(state & kPhaseMask)) || (state & kCancellationBit) != 0)
        {
            return false;
        }
        if (state_.compare_exchange_weak(state, state | kCancellationBit, std::memory_order_acq_rel))
        {
            return true;
        }
    }
}

bool OperationControl::cancellationRequested(OperationTicket ticket) const noexcept
{
    const auto state = snapshot();
    return ticket.owner == this && ticket.epoch == state.epoch && state.cancellationRequested;
}

std::expected<bool, OperationControlError> OperationControl::observeCancellation(OperationTicket ticket) noexcept
{
    if (ticket.owner != this)
    {
        return std::unexpected(OperationControlError::InvalidTransition);
    }
    auto state = state_.load(std::memory_order_acquire);
    for (;;)
    {
        if (static_cast<OperationPhase>(state & kPhaseMask) != OperationPhase::Running ||
            (state >> kEpochShift) != ticket.epoch)
        {
            return std::unexpected(OperationControlError::InvalidTransition);
        }
        if ((state & kCancellationBit) == 0)
        {
            return false;
        }
        if ((state & kCancellationObservedBit) != 0)
        {
            return true;
        }
        if (state_.compare_exchange_weak(state, state | kCancellationObservedBit, std::memory_order_acq_rel))
        {
            return true;
        }
    }
}

bool OperationControl::beginCleanup(OperationTicket ticket, OperationOutcome outcome) noexcept
{
    OperationPhase phase;
    switch (outcome)
    {
    case OperationOutcome::Completed:
        phase = OperationPhase::CleaningCompleted;
        break;
    case OperationOutcome::Cancelled:
        phase = OperationPhase::CleaningCancelled;
        break;
    case OperationOutcome::Fatal:
        phase = OperationPhase::CleaningFatal;
        break;
    default:
        return false;
    }
    if (ticket.owner != this)
    {
        return false;
    }
    auto state = state_.load(std::memory_order_acquire);
    for (;;)
    {
        if (static_cast<OperationPhase>(state & kPhaseMask) != OperationPhase::Running ||
            (state >> kEpochShift) != ticket.epoch)
        {
            return false;
        }
        const bool observed = (state & kCancellationObservedBit) != 0;
        // A request alone does not rewrite ordinary completion. Once observed
        // at a safe point, it cannot become normal completion or new user work.
        // A fatal event is never hidden as cancellation.
        if ((outcome == OperationOutcome::Completed && observed) ||
            (outcome == OperationOutcome::Cancelled && !observed))
        {
            return false;
        }
        const std::uint64_t desired = (state & ~kPhaseMask) | static_cast<std::uint64_t>(phase);
        if (state_.compare_exchange_weak(state, desired, std::memory_order_acq_rel))
        {
            return true;
        }
    }
}

bool OperationControl::publishCompletion(OperationTicket ticket) noexcept
{
    const auto state = snapshot();
    switch (state.phase)
    {
    case OperationPhase::CleaningCompleted:
        return transition(ticket, state.phase, OperationPhase::Completed);
    case OperationPhase::CleaningCancelled:
        return transition(ticket, state.phase, OperationPhase::Cancelled);
    case OperationPhase::CleaningFatal:
        return transition(ticket, state.phase, OperationPhase::Fatal);
    default:
        return false;
    }
}

std::expected<OperationOutcome, OperationControlError> OperationControl::join() noexcept
{
    auto state = state_.load(std::memory_order_acquire);
    for (;;)
    {
        const auto phase = static_cast<OperationPhase>(state & kPhaseMask);
        if (!terminal(phase) || (state & kJoinedBit) != 0)
        {
            return std::unexpected(OperationControlError::InvalidTransition);
        }
        if (state_.compare_exchange_weak(state, state | kJoinedBit, std::memory_order_acq_rel))
        {
            if (phase == OperationPhase::Completed)
            {
                return OperationOutcome::Completed;
            }
            if (phase == OperationPhase::Cancelled)
            {
                return OperationOutcome::Cancelled;
            }
            return OperationOutcome::Fatal;
        }
    }
}

} // namespace litrity::concurrency
