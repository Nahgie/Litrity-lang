#pragma once

#include "Cpp/HostStringOutput.h"

namespace litrity::cpp_runtime
{

// Private synchronous string borrow. read() keeps one checked value snapshot:
// its immutable byte view survives writes, until the next read or close. Public
// retained C string handles require their own lifetime/authority adapter.
template <typename Borrow, bool ReadOnly> class HostStringReference
{
public:
    static constexpr bool kReadOnly = ReadOnly;

    HostStringReference(HostExecution& execution, Borrow& borrow, MemoryDomain* memory) noexcept
        : execution_(execution)
        , borrow_(borrow)
        , memory_(memory)
        , thread_(runtime::currentThreadIdentity())
    {
    }

    HostStringReference(const HostStringReference&) = delete;
    HostStringReference& operator=(const HostStringReference&) = delete;

    [[nodiscard]] HostResult<std::string_view> read() noexcept
    {
        return access(
            [&]() noexcept -> std::expected<std::string_view, DiagnosticCode>
            {
                if (snapshotCurrent_)
                {
                    return snapshot_.view();
                }
                auto value = loadString();
                if (!value)
                {
                    return std::unexpected(value.error());
                }
                snapshot_ = std::move(*value);
                snapshotCurrent_ = true;
                return snapshot_.view();
            });
    }

    [[nodiscard]] HostResult<void> writeUtf8(std::string_view text) noexcept
        requires(!ReadOnly)
    {
        return access(
            [&]() noexcept -> std::expected<void, DiagnosticCode>
            {
                if (!unicode::isValidUtf8(text))
                {
                    return std::unexpected(DiagnosticCode::ApiInvalidArgument);
                }
                auto prepared = String::copy(*memory_, text);
                if (!prepared)
                {
                    return std::unexpected(prepared.error());
                }
                if (execution_.poisoned())
                {
                    return std::unexpected(DiagnosticCode::InternalFailure);
                }
                return storeString(std::move(*prepared));
            });
    }

    template <typename Other, bool OtherReadOnly>
    [[nodiscard]] HostResult<void> copyFrom(const HostStringReference<Other, OtherReadOnly>& source) noexcept
        requires(!ReadOnly)
    {
        if (&execution_ != &source.execution_ || memory_ != source.memory_ || thread_ != source.thread_)
        {
            return statusFailure(4);
        }
        return access(
            [&]() noexcept -> std::expected<void, DiagnosticCode>
            {
                if (source.closed_)
                {
                    return std::unexpected(DiagnosticCode::InternalFailure);
                }
                auto prepared = source.loadString();
                if (!prepared)
                {
                    return std::unexpected(prepared.error());
                }
                return storeString(std::move(*prepared));
            });
    }

    [[nodiscard]] HostResult<void> copyTo(HostStringOutput& output) const noexcept
    {
        if (&execution_ != &output.execution_ || memory_ != &output.memory_ || thread_ != output.thread_)
        {
            return statusFailure(4);
        }
        // One common guard covers source validation and destination preparation;
        // no managed owner is returned into the foreign callback's stack.
        return output.prepare(
            [&]() noexcept -> std::expected<String, DiagnosticCode>
            {
                if (closed_ || thread_ == 0)
                {
                    return std::unexpected(DiagnosticCode::InternalFailure);
                }
                return loadString();
            });
    }

    [[nodiscard]] HostResult<void> close() noexcept
    {
        if (thread_ != runtime::currentThreadIdentity())
        {
            return statusFailure(4);
        }
        if (execution_.hostCallbackActive())
        {
            return internalFailure();
        }
        closed_ = true;
        // Generated code closes before publishing a result/continuing source
        // execution, so a failed snapshot cleanup stops that invocation.
        snapshot_ = String{};
        return memory_ && memory_->valid() && !execution_.poisoned() ? HostResult<void>{} : internalFailure();
    }

private:
    template <typename, bool> friend class HostStringReference;
    HostExecution& execution_;
    Borrow& borrow_;
    MemoryDomain* memory_;
    const std::uint64_t thread_;
    String snapshot_;
    bool closed_ = false;
    // Verified alias rules exclude another writer to this target, and same-
    // context language reentry is forbidden. Only our successful stores can
    // invalidate this read cache; retain its owner until the next read/close.
    bool snapshotCurrent_ = false;

    [[nodiscard]] static std::unexpected<HostFailure> statusFailure(std::int32_t status) noexcept
    {
        return std::unexpected(HostFailure{status, hostInvocationDiagnosticCode(status)});
    }

    [[nodiscard]] std::unexpected<HostFailure> internalFailure() const noexcept
    {
        execution_.poison();
        return statusFailure(9);
    }

    [[nodiscard]] std::expected<String, DiagnosticCode> loadString() const noexcept
    {
        if constexpr (std::is_pointer_v<Borrow>)
        {
            if (!borrow_)
            {
                return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
            }
            return borrow_->clone();
        }
        else
        {
            return borrow_.load();
        }
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> storeString(String&& value) noexcept
        requires(!ReadOnly)
    {
        if constexpr (std::is_pointer_v<Borrow>)
        {
            if (!borrow_)
            {
                return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
            }
            *borrow_ = std::move(value);
            snapshotCurrent_ = false;
            return {};
        }
        else
        {
            const auto stored = borrow_.storeOwned(*memory_, std::move(value));
            if (stored)
            {
                snapshotCurrent_ = false;
            }
            return stored;
        }
    }

    template <typename Operation> [[nodiscard]] auto access(Operation&& operation) noexcept
    {
        static_assert(noexcept(operation()));
        using Result = HostResult<typename std::invoke_result_t<Operation>::value_type>;
        if (thread_ != runtime::currentThreadIdentity())
        {
            return Result(statusFailure(4));
        }
        if (thread_ == 0 || closed_ || !memory_ || !memory_->valid() || !execution_.beginHelper())
        {
            return Result(internalFailure());
        }
        runtime::FloatingEnvironment callback;
        if (!callback.capture() || !runtime::FloatingEnvironment::installCanonical())
        {
            static_cast<void>(callback.restore());
            execution_.endHelper();
            return Result(internalFailure());
        }
        // All owning temporaries die within operation, before restoring foreign
        // state. Only a trivial byte view or void status crosses this helper.
        const auto value = operation();
        const bool restored = callback.restore();
        execution_.endHelper();
        if (!restored || execution_.poisoned() || !memory_->valid())
        {
            return Result(internalFailure());
        }
        if (!value)
        {
            switch (value.error())
            {
            case DiagnosticCode::ApiInvalidArgument:
                return Result(statusFailure(1));
            case DiagnosticCode::OutOfMemory:
            case DiagnosticCode::ResourceLimitExceeded:
                return Result(std::unexpected(HostFailure{8, value.error()}));
            default:
                return Result(internalFailure());
            }
        }
        if constexpr (std::is_void_v<typename Result::value_type>)
        {
            return Result{};
        }
        else
        {
            return Result{*value};
        }
    }
};

}
