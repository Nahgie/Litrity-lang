#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <limits>

namespace litrity::concurrency
{

// Internal lifecycle arbitration, not a source-visible task/result type.
enum class OperationPhase : std::uint8_t
{
    Created,
    Scheduled,
    Running,
    Suspended,
    CleaningCompleted,
    CleaningCancelled,
    CleaningFatal,
    Completed,
    Cancelled,
    Fatal,
};

enum class OperationOutcome : std::uint8_t
{
    Completed,
    Cancelled,
    Fatal
};
enum class OperationControlError : std::uint8_t
{
    InvalidTransition,
    EpochExhausted
};

struct OperationTicket
{
    // Non-owning identity. The scheduler must retain the control through all
    // event/worker references; joining alone does not prove those references dead.
    const class OperationControl* owner = nullptr;
    std::uint64_t epoch = 0;
};

struct RunPermit
{
    OperationTicket ticket;
    // A cancellation observed at this resumption boundary must run generated
    // cancellation cleanup without entering a new user block.
    bool enterUserCode = false;
};

struct OperationSnapshot
{
    OperationPhase phase;
    std::uint64_t epoch;
    bool cancellationRequested;
    bool cancellationObserved;
    bool joined;
};

// Allocation-free. Only actual concurrent operations pay atomic state costs;
// the synchronous VM does not contain or link this component.
class OperationControl
{
public:
    OperationControl() noexcept = default;
    OperationControl(const OperationControl&) = delete;
    OperationControl& operator=(const OperationControl&) = delete;

    [[nodiscard]] bool schedule() noexcept;
    [[nodiscard]] std::expected<RunPermit, OperationControlError> acquireRun() noexcept;
    [[nodiscard]] bool suspend(OperationTicket ticket) noexcept;
    [[nodiscard]] bool resume(OperationTicket ticket) noexcept;
    // Owner-held notification: publish even while running so suspend/recheck
    // cannot miss a completion or final lease release. True needs queueing.
    [[nodiscard]] bool signal() noexcept;
    [[nodiscard]] bool requestCancellation() noexcept;
    [[nodiscard]] bool cancellationRequested(OperationTicket ticket) const noexcept;
    [[nodiscard]] std::expected<bool, OperationControlError> observeCancellation(OperationTicket ticket) noexcept;
    // A successful call exclusively claims cleanup; duplicate/stale calls fail.
    // Fatal cleanup is runtime-owned teardown, never arbitrary language unwinding.
    [[nodiscard]] bool beginCleanup(OperationTicket ticket, OperationOutcome outcome) noexcept;
    // Publish only AFTER result writes and the claimed cleanup are complete.
    [[nodiscard]] bool publishCompletion(OperationTicket ticket) noexcept;
    [[nodiscard]] std::expected<OperationOutcome, OperationControlError> join() noexcept;
    [[nodiscard]] OperationSnapshot snapshot() const noexcept;

private:
    static constexpr std::uint64_t kPhaseMask = 15;
    static constexpr std::uint64_t kCancellationBit = 16;
    static constexpr std::uint64_t kJoinedBit = 32;
    static constexpr std::uint64_t kCancellationObservedBit = 64;
    static constexpr std::uint32_t kEpochShift = 8;
    [[nodiscard]] bool transition(OperationTicket ticket, OperationPhase from, OperationPhase to) noexcept;
    std::atomic<std::uint64_t> state_{0};
};

namespace detail
{
[[nodiscard]] constexpr bool runEpochAvailable(std::uint64_t epoch) noexcept
{
    return epoch < (std::numeric_limits<std::uint64_t>::max() >> 8);
}
} // namespace detail

} // namespace litrity::concurrency
