#pragma once

#include "Cpp/HostExecution.h"
#include "Cpp/MemoryDomain.h"

namespace litrity::cpp_runtime
{

// Borrow the verified reference register, not its potentially relocating COW
// element. Concrete Borrow preserves direct/inlinable access without type erasure.
template <typename T, typename Borrow, bool ReadOnly, auto Validate = nullptr> class HostScalarReference
{
public:
    using Value = T;
    static constexpr bool kReadOnly = ReadOnly;
    static_assert(std::is_arithmetic_v<T>);

    HostScalarReference(HostExecution& execution, Borrow& borrow, MemoryDomain* memory = nullptr) noexcept
        : execution_(execution)
        , borrow_(borrow)
        , memory_(memory)
        , thread_(runtime::currentThreadIdentity())
    {
    }

    HostScalarReference(const HostScalarReference&) = delete;
    HostScalarReference& operator=(const HostScalarReference&) = delete;

    [[nodiscard]] HostResult<T> read() noexcept
    {
        return access(
            [&]() noexcept -> std::expected<T, DiagnosticCode>
            {
                if constexpr (std::is_pointer_v<Borrow>)
                {
                    if (!borrow_)
                    {
                        return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
                    }
                    return *borrow_;
                }
                else
                {
                    return borrow_.load();
                }
            });
    }

    [[nodiscard]] HostResult<void> write(T value) noexcept
        requires(!ReadOnly)
    {
        return access(
            [&]() noexcept -> std::expected<void, DiagnosticCode>
            {
                if constexpr (!std::same_as<decltype(Validate), std::nullptr_t>)
                {
                    if (!Validate(value))
                    {
                        return std::unexpected(DiagnosticCode::ApiInvalidArgument);
                    }
                }
                if constexpr (std::is_pointer_v<Borrow>)
                {
                    if (!borrow_)
                    {
                        return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
                    }
                    *borrow_ = value;
                    return {};
                }
                else
                {
                    if (!memory_)
                    {
                        return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
                    }
                    return borrow_.store(*memory_, value);
                }
            });
    }

    void close() noexcept
    {
        if (thread_ != runtime::currentThreadIdentity())
        {
            return;
        }
        if (execution_.hostCallbackActive())
        {
            execution_.poison();
        }
        closed_ = true;
    }

private:
    HostExecution& execution_;
    Borrow& borrow_;
    MemoryDomain* memory_;
    const std::uint64_t thread_;
    bool closed_ = false;

    [[nodiscard]] std::unexpected<HostFailure> internalFailure() noexcept
    {
        execution_.poison();
        return std::unexpected(HostFailure{9, DiagnosticCode::InternalFailure});
    }

    [[nodiscard]] std::unexpected<HostFailure> failure(DiagnosticCode code) noexcept
    {
        switch (code)
        {
        case DiagnosticCode::ApiInvalidArgument:
            return std::unexpected(HostFailure{1, code});
        case DiagnosticCode::OutOfMemory:
        case DiagnosticCode::ResourceLimitExceeded:
            return std::unexpected(HostFailure{8, code});
        default:
            return internalFailure();
        }
    }

    template <typename Operation> [[nodiscard]] auto access(Operation&& operation) noexcept
    {
        static_assert(noexcept(operation()));
        using Result = HostResult<typename std::invoke_result_t<Operation>::value_type>;
        if (thread_ != runtime::currentThreadIdentity())
        {
            return Result(std::unexpected(HostFailure{4, hostInvocationDiagnosticCode(4)}));
        }
        if (thread_ == 0 || closed_ || (memory_ && !memory_->valid()))
        {
            return Result(internalFailure());
        }
        if (!execution_.beginHelper())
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
        // COW allocation/cleanup stays canonical. A successful store commits
        // immediately; callback failure later cannot roll back that write.
        const auto value = operation();
        const bool restored = callback.restore();
        execution_.endHelper();
        if (!restored || execution_.poisoned() || (memory_ && !memory_->valid()))
        {
            return Result(internalFailure());
        }
        if (!value)
        {
            return Result(failure(value.error()));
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

[[nodiscard]] constexpr bool hostCharacterDomain(std::uint32_t value) noexcept
{
    return value <= 0x10ffffU && (value < 0xd800U || value > 0xdfffU);
}

}
