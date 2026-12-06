#pragma once

#include "Cpp/MemoryDomain.h"
#include "Runtime/WorkerSnapshotLimits.h"

#include <utility>

namespace litrity::cpp_runtime
{

class HostObjectTransfers;

// Typed traversal of one captured argument. Reservations span all arguments;
// traversal limits reset for each argument, matching the VM snapshot boundary.
// Same-domain transfers retain safe COW storage; independent domains rehome it.
template <bool Captured, typename Transfers = void> class TaskValueTransfer
{
public:
    class Children
    {
    public:
        Children(const Children&) = delete;
        Children& operator=(const Children&) = delete;

        Children(Children&& other) noexcept
            : snapshot_(std::exchange(other.snapshot_, nullptr))
        {
        }

        ~Children()
        {
            if constexpr (Captured)
            {
                if (snapshot_ != nullptr)
                {
                    --snapshot_->depth_;
                }
            }
        }

    private:
        friend class TaskValueTransfer;

        explicit Children(TaskValueTransfer& snapshot) noexcept
            : snapshot_(&snapshot)
        {
        }

        TaskValueTransfer* snapshot_;
    };

    template <typename Transfer>
        requires std::same_as<Transfer, Transfers>
    TaskValueTransfer(Transfer& transfers, MemoryDomain& memory) noexcept
        : memory(memory)
        , source_(transfers.sourceMemory())
        , transfers_(&transfers)
    {
    }

    TaskValueTransfer(MemoryDomain& source, MemoryDomain& target) noexcept
        : memory(target)
        , source_(source)
    {
    }

    TaskValueTransfer(const TaskValueTransfer&) = delete;
    TaskValueTransfer& operator=(const TaskValueTransfer&) = delete;

    template <typename T>
    static constexpr bool kNeedsVisit = requires(T& value, TaskValueTransfer& context) {
        value.snapshotWorker(context);
    } || requires(T& value, Transfers& transfers) { value.prepareWorker(transfers); };

    template <typename T> [[nodiscard]] std::expected<void, DiagnosticCode> prepare(T& value) noexcept
    {
        if constexpr (Captured)
        {
            if (depth_ != 0)
            {
                return std::unexpected(DiagnosticCode::InternalFailure);
            }
            remaining_ = runtime::kMaximumWorkerSnapshotValues - 1;
        }
        const auto* host = &source_ != &memory && memory.activeHost() == nullptr ? source_.activeHost() : nullptr;
        if (host == nullptr)
        {
            return visit(value);
        }
        return prepareWithHost(value, *host);
    }

    [[nodiscard]] std::expected<Children, DiagnosticCode> children(std::size_t count) noexcept
    {
        if constexpr (Captured)
        {
            if (count > remaining_ || (count != 0 && depth_ >= runtime::kMaximumWorkerSnapshotDepth))
            {
                return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
            }
            remaining_ -= count;
            ++depth_;
        }
        return Children(*this);
    }

    template <typename T> [[nodiscard]] std::expected<void, DiagnosticCode> visit(T& value) noexcept
    {
        if constexpr (requires { value.snapshotWorker(*this); })
        {
            return value.snapshotWorker(*this);
        }
        else if constexpr (!std::is_void_v<Transfers> && requires { value.prepareWorker(*transfers_); })
        {
            return transfers_ != nullptr ? value.prepareWorker(*transfers_)
                                         : std::unexpected(DiagnosticCode::InternalFailure);
        }
        else
        {
            return {};
        }
    }

    MemoryDomain& memory;

private:
    // Keep the uncommon environment handoff separate from same-domain typed
    // traversal. Both paths retain identical quotas and checked preparation.
    template <typename T>
    [[nodiscard]] std::expected<void, DiagnosticCode> prepareWithHost(T& value,
                                                                      const runtime::FloatingEnvironment& host) noexcept
    {
        runtime::FloatingEnvironment suspended;
        if (!suspended.capture() || !host.restore())
        {
            static_cast<void>(suspended.restore());
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        const auto result = visit(value);
        if (!suspended.restore())
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        return result;
    }

    MemoryDomain& source_;
    Transfers* transfers_ = nullptr;
    std::size_t remaining_ = 0;
    std::size_t depth_ = 0;
};

using WorkerSnapshot = TaskValueTransfer<true, HostObjectTransfers>;
// Captured-argument quotas do not become a new limit on completed return values.
// Both variants preserve checked allocation and each value's own size validation.
using TaskResultTransfer = TaskValueTransfer<false>;

}
