#pragma once

#include "Cpp/HostExecution.h"

#include <concepts>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace litrity::cpp_runtime
{

// Compiler-owned exact-table selectors. No runtime signature parsing or lookup.
template <std::size_t Size> struct StaticHostKey
{
    consteval StaticHostKey(const char (&text)[Size])
    {
        for (std::size_t index = 0; index < Size; ++index)
        {
            bytes[index] = text[index];
        }
    }

    [[nodiscard]] constexpr std::string_view view() const noexcept
    {
        return {bytes, Size - 1};
    }

    char bytes[Size]{};
};

// One statically selected owner per generated object. The owner reaches its
// final address before bindings() can publish callback userdata pointing at it.
// Engine teardown joins all work before owner destruction; no shared global
// registration, generic VM context or per-invocation connection work is added.
template <typename Engine, auto Factory> class StaticHostInstance
{
    using FactoryResult = decltype(Factory());
    using Owner = typename FactoryResult::value_type;
    static_assert(std::same_as<FactoryResult, std::expected<Owner, DiagnosticCode>>);
    static_assert(std::is_nothrow_move_constructible_v<Owner>);
    static_assert(std::is_nothrow_destructible_v<Owner>);
    static_assert(noexcept(std::declval<Owner&>().bindings()));

public:
    template <typename... Arguments>
    explicit StaticHostInstance(Arguments&&... arguments) noexcept
        : owner_(std::unexpected(Failure{DiagnosticCode::None, {}, 0}))
    {
        runtime::FloatingEnvironment environment;
        if (!environment.capture())
        {
            owner_ = std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, 0});
            return;
        }
        try
        {
            auto owner = Factory();
            if (!owner)
            {
                owner_ = std::unexpected(Failure{
                    owner.error() == DiagnosticCode::None ? DiagnosticCode::ApiInvalidArgument : owner.error(), {}, 0});
            }
            else
            {
                owner_.emplace(std::move(*owner));
                using Bindings = decltype(owner_->bindings());
                static_assert(std::is_nothrow_constructible_v<Engine, Bindings, Arguments...>);
                engine_.emplace(owner_->bindings(), std::forward<Arguments>(arguments)...);
            }
        }
        catch (const std::bad_alloc&)
        {
            owner_ = std::unexpected(Failure{DiagnosticCode::OutOfMemory, {}, 0});
        }
        catch (const std::length_error&)
        {
            owner_ = std::unexpected(Failure{DiagnosticCode::ResourceLimitExceeded, {}, 0});
        }
        catch (...)
        {
            owner_ = std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, 0});
        }
        if (!environment.restore() && owner_)
        {
            engine_.reset();
            owner_ = std::unexpected(Failure{DiagnosticCode::InternalFailure, {}, 0});
            static_cast<void>(environment.restore());
        }
    }

    StaticHostInstance(const StaticHostInstance&) = delete;
    StaticHostInstance& operator=(const StaticHostInstance&) = delete;

    ~StaticHostInstance()
    {
        runtime::FloatingEnvironment environment;
        const bool captured = environment.capture();
        engine_.reset();
        owner_ = std::unexpected(Failure{DiagnosticCode::None, {}, 0});
        if (captured)
        {
            static_cast<void>(environment.restore());
        }
    }

    [[nodiscard]] std::expected<void, HostExecutionFailure> initialize() noexcept
    {
        if (!owner_)
        {
            return std::unexpected(HostExecutionFailure{owner_.error(), 0});
        }
        return engine_->initialize();
    }

    template <bool CanonicalEnvironment = true, bool KnownUnmetered = false, typename Callable>
    [[nodiscard]] auto invoke(Callable&& callable) noexcept
    {
        const auto execute = [&]() noexcept
        {
            if constexpr (KnownUnmetered)
            {
                return engine_->template invoke<CanonicalEnvironment, true>(std::forward<Callable>(callable));
            }
            else if constexpr (!CanonicalEnvironment)
            {
                return engine_->template invoke<false>(std::forward<Callable>(callable));
            }
            else
            {
                return engine_->invoke(std::forward<Callable>(callable));
            }
        };
        using Result = decltype(execute());
        if (!owner_)
        {
            return Result(std::unexpected(HostExecutionFailure{owner_.error(), 0}));
        }
        return execute();
    }

    [[nodiscard]] std::expected<std::int32_t, HostExecutionFailure>
    runEntry(std::span<const std::string_view> arguments = {}) noexcept
    {
        if (!owner_)
        {
            return std::unexpected(HostExecutionFailure{owner_.error(), 0});
        }
        return engine_->runEntry(arguments);
    }

    [[nodiscard]] std::expected<void, Failure> close() noexcept
    {
        return engine_ ? engine_->close() : std::expected<void, Failure>{};
    }

private:
    std::expected<Owner, Failure> owner_;
    std::optional<Engine> engine_;
};

}
