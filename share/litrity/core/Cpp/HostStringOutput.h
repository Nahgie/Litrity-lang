#pragma once

#include "Cpp/HostExecution.h"
#include "Cpp/StringValue.h"
#include "Runtime/UnicodeCore.h"

namespace litrity::cpp_runtime
{

// The synchronous owner keeps admission active while this helper temporarily
// restores canonical Litrity state. No managed owner leaves the foreign leaf.
template <typename Producer>
[[nodiscard]] HostResult<void>
prepareHostString(MemoryDomain& memory, HostExecution& execution, String& destination, Producer&& producer) noexcept
{
    static_assert(noexcept(producer()));
    const auto internalFailure = [&]() noexcept -> HostResult<void>
    {
        execution.poison();
        return std::unexpected(HostFailure{9, DiagnosticCode::InternalFailure});
    };
    if (!execution.beginHelper())
    {
        return internalFailure();
    }
    runtime::FloatingEnvironment callback;
    if (!callback.capture() || !runtime::FloatingEnvironment::installCanonical())
    {
        static_cast<void>(callback.restore());
        execution.endHelper();
        return internalFailure();
    }
    const auto result = [&]() noexcept -> HostResult<void>
    {
        auto prepared = producer();
        if (execution.poisoned())
        {
            return internalFailure();
        }
        if (!prepared)
        {
            switch (prepared.error())
            {
            case DiagnosticCode::ApiInvalidArgument:
                return std::unexpected(HostFailure{1, hostInvocationDiagnosticCode(1)});
            case DiagnosticCode::OutOfMemory:
            case DiagnosticCode::ResourceLimitExceeded:
                return std::unexpected(HostFailure{8, prepared.error()});
            default:
                return internalFailure();
            }
        }
        destination = std::move(*prepared);
        return {};
    }();
    // Discarded owners die before returning to the callback's environment.
    const bool restored = callback.restore();
    execution.endHelper();
    return restored && memory.valid() && !execution.poisoned() ? result : internalFailure();
}

// Private synchronous adapter staging. Arguments and their originating memory
// domain stay alive through finish/destruction. No owner crosses HostBoundary's
// foreign leaf; only a successful callback can publish the prepared string.
class HostStringOutput
{
public:
    HostStringOutput(MemoryDomain& memory,
                     HostExecution& execution,
                     std::span<const String* const> arguments = {}) noexcept
        : memory_(memory)
        , execution_(execution)
        , arguments_(arguments)
        , thread_(runtime::currentThreadIdentity())
    {
    }

    HostStringOutput(const HostStringOutput&) = delete;
    HostStringOutput& operator=(const HostStringOutput&) = delete;

    [[nodiscard]] HostResult<void> writeUtf8(std::string_view text) noexcept
    {
        return prepare(
            [&]() noexcept -> std::expected<String, DiagnosticCode>
            {
                if (!unicode::isValidUtf8(text))
                {
                    return std::unexpected(DiagnosticCode::ApiInvalidArgument);
                }
                // Host-owned bytes may cease to exist when the callback returns.
                // Construct an independent owner immediately, in the active domain.
                return String::copy(memory_, text);
            });
    }

    [[nodiscard]] HostResult<void> copyArgument(std::size_t index) noexcept
    {
        return prepare(
            [&]() noexcept -> std::expected<String, DiagnosticCode>
            {
                if (index >= arguments_.size() || arguments_[index] == nullptr)
                {
                    return std::unexpected(DiagnosticCode::ApiInvalidArgument);
                }
                // Verified strings already have valid UTF-8. Reuse local immutable
                // storage; copy foreign-domain bytes so no borrowed deleter escapes.
                return arguments_[index]->cloneTo(memory_);
            });
    }

    [[nodiscard]] HostResult<void> finish(const HostResult<void>& callback, String& destination) noexcept
    {
        if (thread_ != runtime::currentThreadIdentity())
        {
            return statusFailure(4);
        }
        if (finished_ || execution_.hostCallbackActive() || execution_.poisoned() || !memory_.valid())
        {
            return internalFailure();
        }
        finished_ = true;
        if (!callback)
        {
            return std::unexpected(callback.error());
        }
        if (!written_)
        {
            return internalFailure();
        }
        destination = std::move(value_);
        return memory_.valid() ? HostResult<void>{} : internalFailure();
    }

private:
    template <typename, bool> friend class HostStringReference;
    MemoryDomain& memory_;
    HostExecution& execution_;
    std::span<const String* const> arguments_;
    const std::uint64_t thread_;
    String value_;
    bool written_ = false;
    bool finished_ = false;

    [[nodiscard]] static HostResult<void> statusFailure(std::int32_t status) noexcept
    {
        return std::unexpected(HostFailure{status, hostInvocationDiagnosticCode(status)});
    }

    [[nodiscard]] HostResult<void> internalFailure() noexcept
    {
        execution_.poison();
        return statusFailure(9);
    }

    template <typename Producer> [[nodiscard]] HostResult<void> prepare(Producer&& producer) noexcept
    {
        static_assert(noexcept(producer()));
        // Reject another thread before accessing mutable slot/execution state.
        // Public carrier authority still belongs to the enclosing ABI adapter.
        if (thread_ != runtime::currentThreadIdentity())
        {
            return statusFailure(4);
        }
        if (thread_ == 0 || finished_ || !memory_.valid())
        {
            return internalFailure();
        }
        const auto result = prepareHostString(memory_, execution_, value_, std::forward<Producer>(producer));
        written_ |= result.has_value();
        return result;
    }
};

}
