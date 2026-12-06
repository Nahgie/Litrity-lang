#pragma once

#include "Cpp/FrameStorage.h"
#include "Cpp/HostExecution.h"
#include "Cpp/InlineValue.h"
#include "Cpp/WorkerSnapshot.h"

#include <optional>

namespace litrity::cpp_runtime
{

// RC containers stage one small owner. Inline values use a lazy charged frame;
// no potentially large aggregate is returned by value or put on the native stack.
template <typename T, bool Inline = InlineValue<T>, bool Rehome = false> class HostAggregateStorage
{
public:
    template <typename Constructor>
    [[nodiscard]] std::expected<void, DiagnosticCode> construct(MemoryDomain&, Constructor&& constructor) noexcept
    {
        static_assert(std::is_nothrow_invocable_r_v<std::expected<void, DiagnosticCode>, Constructor&, T&>);
        return constructor(value_);
    }

    template <bool Transfer = Rehome>
    [[nodiscard]] std::expected<void, DiagnosticCode> prepare(MemoryDomain& memory, const T& source) noexcept
    {
        if constexpr (Transfer)
        {
            auto value = cloneElement(source);
            if (!value)
            {
                return std::unexpected(value.error());
            }
            TaskResultTransfer transfer(memory, memory);
            const auto prepared = transfer.prepare(*value);
            if (!prepared)
            {
                return prepared;
            }
            value_ = std::move(*value);
            return {};
        }
        else
        {
            return assignValue(value_, source);
        }
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> publish(T& destination) noexcept
    {
        static_assert(std::is_nothrow_move_assignable_v<T>);
        destination = std::move(value_);
        return {};
    }

    template <typename Consumer> [[nodiscard]] std::expected<void, DiagnosticCode> consume(Consumer&& consumer) noexcept
    {
        static_assert(noexcept(consumer(value_)));
        return consumer(value_);
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> replaceFrom(HostAggregateStorage&& source) noexcept
    {
        static_assert(std::is_nothrow_move_assignable_v<T>);
        value_ = std::move(source.value_);
        return {};
    }

private:
    T value_;
};

template <typename T, bool Rehome> using SelectedHostAggregateStorage = HostAggregateStorage<T, InlineValue<T>, Rehome>;

template <typename T, bool Rehome> class HostAggregateStorage<T, true, Rehome>
{
public:
    template <typename Constructor>
    [[nodiscard]] std::expected<void, DiagnosticCode> construct(MemoryDomain& memory,
                                                                Constructor&& constructor) noexcept
    {
        static_assert(std::is_nothrow_invocable_r_v<std::expected<void, DiagnosticCode>, Constructor&, T&>);
        auto prepared = FrameStorage<T>::create(memory);
        if (!prepared)
        {
            return std::unexpected(prepared.error());
        }
        const auto constructed = constructor(prepared->value());
        if (!constructed)
        {
            return constructed;
        }
        value_.emplace(std::move(*prepared));
        return {};
    }

    template <bool Transfer = Rehome>
    [[nodiscard]] std::expected<void, DiagnosticCode> prepare(MemoryDomain& memory, const T& source) noexcept
    {
        auto prepared = FrameStorage<T>::create(memory);
        if (!prepared)
        {
            return std::unexpected(prepared.error());
        }
        const auto copied = prepared->value().copyFrom(source);
        if (!copied)
        {
            return copied;
        }
        if constexpr (Transfer)
        {
            TaskResultTransfer transfer(memory, memory);
            const auto ready = transfer.prepare(prepared->value());
            if (!ready)
            {
                return ready;
            }
        }
        // A failed preparation preserves any previously staged value. Only the
        // final owner moves here; its inline payload stays in charged storage.
        value_.emplace(std::move(*prepared));
        return {};
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> publish(T& destination) noexcept
    {
        if (!value_)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        const auto moved = destination.moveFrom(value_->value());
        value_.reset();
        return moved;
    }

    template <typename Consumer> [[nodiscard]] std::expected<void, DiagnosticCode> consume(Consumer&& consumer) noexcept
    {
        static_assert(noexcept(consumer(value_->value())));
        if (!value_)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        return consumer(value_->value());
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> replaceFrom(HostAggregateStorage&& source) noexcept
    {
        if (!source.value_)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        static_assert(std::is_nothrow_move_constructible_v<FrameStorage<T>>);
        value_.emplace(std::move(*source.value_));
        source.value_.reset();
        return {};
    }

private:
    std::optional<FrameStorage<T>> value_;
};

template <typename T, std::uint64_t Identity, bool Rehome = false, typename Validator = void> class HostAggregateOutput;

// Exact verified type identity includes nominal elements even when their C++
// representation is identical. This private borrowed carrier exposes no layout,
// element reflection, mutable by-value access or retained public handle.
template <typename T, std::uint64_t Identity, bool Rehome = false> class HostAggregateArgument
{
public:
    HostAggregateArgument(HostExecution& execution, MemoryDomain& memory, const T& value) noexcept
        : execution_(execution)
        , memory_(memory)
        , value_(value)
        , thread_(runtime::currentThreadIdentity())
    {
    }

    HostAggregateArgument(const HostAggregateArgument&) = delete;
    HostAggregateArgument& operator=(const HostAggregateArgument&) = delete;

    [[nodiscard]] HostResult<void> close() noexcept
    {
        if (thread_ != runtime::currentThreadIdentity())
        {
            return std::unexpected(HostFailure{4, hostInvocationDiagnosticCode(4)});
        }
        if (execution_.hostCallbackActive())
        {
            execution_.poison();
            return std::unexpected(HostFailure{9, DiagnosticCode::InternalFailure});
        }
        closed_ = true;
        return {};
    }

private:
    template <typename, std::uint64_t, bool, typename> friend class HostAggregateOutput;
    template <typename, typename, bool, std::uint64_t, bool, typename> friend class HostAggregateReference;
    HostExecution& execution_;
    MemoryDomain& memory_;
    const T& value_;
    const std::uint64_t thread_;
    bool closed_ = false;
};

// A callback publishes only through this typed staging slot. All owning work
// runs in canonical state inside the common helper guard; the foreign boundary
// transports only void status and borrowed carrier addresses.
template <typename T, std::uint64_t Identity, bool Rehome, typename Validator> class HostAggregateOutput
{
public:
    HostAggregateOutput(HostExecution& execution, MemoryDomain& memory) noexcept
        : execution_(execution)
        , memory_(memory)
        , thread_(runtime::currentThreadIdentity())
    {
    }

    HostAggregateOutput(const HostAggregateOutput&) = delete;
    HostAggregateOutput& operator=(const HostAggregateOutput&) = delete;

    template <typename Constructor>
    [[nodiscard]] HostResult<void> construct(Constructor&& constructor) noexcept
        requires(!std::is_void_v<Validator>)
    {
        static_assert(
            std::is_nothrow_invocable_r_v<std::expected<void, DiagnosticCode>, Constructor&, T&, MemoryDomain&>);
        static_assert(noexcept(Validator::validate(memory_, std::declval<const T&>())));
        return prepare(
            true,
            false,
            [&]() noexcept -> std::expected<void, DiagnosticCode>
            {
                SelectedHostAggregateStorage<T, Rehome> prepared;
                const auto constructed =
                    prepared.construct(memory_,
                                       [&](T& value) noexcept -> std::expected<void, DiagnosticCode>
                                       {
                                           const auto result = constructor(value, memory_);
                                           return result ? Validator::validate(memory_, value) : result;
                                       });
                // Construction and exact nominal/shape validation precede
                // publication. A failed replacement keeps the prior result.
                if (!constructed)
                {
                    return constructed;
                }
                if (execution_.poisoned() || !memory_.valid())
                {
                    return std::unexpected(DiagnosticCode::InternalFailure);
                }
                return storage_.replaceFrom(std::move(prepared));
            },
            true);
    }

    [[nodiscard]] HostResult<void> copyFrom(const HostAggregateArgument<T, Identity, Rehome>& source) noexcept
    {
        // Keep the existing by-value leaf together. Producer factoring adds an
        // outlined call on the measured toolchain; references use prepare below.
        if (thread_ != runtime::currentThreadIdentity() || thread_ != source.thread_ ||
            &execution_ != &source.execution_ || &memory_ != &source.memory_)
        {
            return statusFailure(4);
        }
        if (thread_ == 0 || finished_ || source.closed_ || !memory_.valid() || !execution_.beginHelper())
        {
            return internalFailure();
        }
        runtime::FloatingEnvironment callback;
        if (!callback.capture() || !runtime::FloatingEnvironment::installCanonical())
        {
            static_cast<void>(callback.restore());
            execution_.endHelper();
            return internalFailure();
        }
        const auto prepared = storage_.prepare(memory_, source.value_);
        if (prepared)
        {
            written_ = true;
        }
        const bool restored = callback.restore();
        execution_.endHelper();
        if (!restored || execution_.poisoned() || !memory_.valid())
        {
            return internalFailure();
        }
        if (!prepared)
        {
            switch (prepared.error())
            {
            case DiagnosticCode::OutOfMemory:
            case DiagnosticCode::ResourceLimitExceeded:
                return std::unexpected(HostFailure{8, prepared.error()});
            default:
                return internalFailure();
            }
        }
        return {};
    }

    [[nodiscard]] HostResult<void> finish(const HostResult<void>& callback, T& destination) noexcept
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
        const auto published = storage_.publish(destination);
        return published && memory_.valid() ? HostResult<void>{} : internalFailure();
    }

private:
    template <typename, typename, bool, std::uint64_t, bool, typename> friend class HostAggregateReference;
    HostExecution& execution_;
    MemoryDomain& memory_;
    const std::uint64_t thread_;
    SelectedHostAggregateStorage<T, Rehome> storage_;
    bool written_ = false;
    bool finished_ = false;

    template <typename Producer>
    [[nodiscard]] HostResult<void>
    prepare(bool sameAuthority, const bool& sourceClosed, Producer&& producer, bool construction = false) noexcept
    {
        // Borrow the live slot flag without reading it at the call site. Only
        // its owning thread may inspect it after the authority check below.
        static_assert(noexcept(producer()));
        if (thread_ != runtime::currentThreadIdentity() || !sameAuthority)
        {
            return statusFailure(4);
        }
        if (thread_ == 0 || finished_ || sourceClosed || !memory_.valid() || !execution_.beginHelper())
        {
            return internalFailure();
        }
        runtime::FloatingEnvironment callback;
        if (!callback.capture() || !runtime::FloatingEnvironment::installCanonical())
        {
            static_cast<void>(callback.restore());
            execution_.endHelper();
            return internalFailure();
        }
        const auto prepared = producer();
        if (prepared)
        {
            written_ = true;
        }
        const bool restored = callback.restore();
        execution_.endHelper();
        if (!restored || execution_.poisoned() || !memory_.valid())
        {
            return internalFailure();
        }
        if (!prepared)
        {
            switch (prepared.error())
            {
            case DiagnosticCode::ApiInvalidArgument:
                return construction ? statusFailure(1) : internalFailure();
            case DiagnosticCode::OutOfMemory:
            case DiagnosticCode::ResourceLimitExceeded:
                return std::unexpected(HostFailure{8, prepared.error()});
            default:
                return internalFailure();
            }
        }
        return {};
    }

    [[nodiscard]] static HostResult<void> statusFailure(std::int32_t status) noexcept
    {
        return std::unexpected(HostFailure{status, hostInvocationDiagnosticCode(status)});
    }

    [[nodiscard]] HostResult<void> internalFailure() noexcept
    {
        execution_.poison();
        return statusFailure(9);
    }
};

}
