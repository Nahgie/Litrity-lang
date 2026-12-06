#pragma once

#include "Cpp/LibraryRuntime.h"

namespace litrity::cpp_runtime
{

template <typename T> class LibraryBuffer;
template <typename View> class LibraryStrings;

// Positive qualification prevents an accidentally staged internal String,
// DynamicArray, borrowed view or pointer from outliving its engine domain.
// Future compiler-owned aggregates must prove each member independent before
// specializing this private trait; moveability alone is no lifetime proof.
template <typename T>
inline constexpr bool kIndependentLibraryValue = std::is_void_v<T> || std::is_arithmetic_v<T> || std::is_enum_v<T>;
template <typename T>
inline constexpr bool kIndependentLibraryValue<LibraryBuffer<T>> = !std::is_void_v<T> && kIndependentLibraryValue<T>;
template <typename View> inline constexpr bool kIndependentLibraryValue<LibraryStrings<View>> = true;

// Stage outside the engine invocation: its callback returns only void/status,
// and every internal managed value dies before the engine suspends its domain.
// A boundary-only failure leaves the engine healthy. Engine/cleanup failure
// takes precedence and keeps LibraryInstance's permanent fatal transition.
template <typename T> class LibraryOutput
{
    static_assert(kIndependentLibraryValue<T>);

public:
    void stage(std::expected<T, DiagnosticCode> value) noexcept
    {
        static_assert(std::is_void_v<T> || (std::is_nothrow_move_constructible_v<T> &&
                                            std::is_nothrow_move_assignable_v<T> && std::is_nothrow_destructible_v<T>));
        if (written_)
        {
            value_ = std::unexpected(DiagnosticCode::InternalFailure);
            return;
        }
        written_ = true;
        if (!value && value.error() == DiagnosticCode::None)
        {
            value_ = std::unexpected(DiagnosticCode::InternalFailure);
            return;
        }
        value_ = std::move(value);
    }

    template <typename Instance, typename Callable>
    [[nodiscard]] static std::expected<T, LibraryFailure> invoke(Instance& instance, Callable&& callable) noexcept
    {
        LibraryOutput output;
        const auto executed = instance.invoke(
            [&]<bool Metered>(auto& state) noexcept -> std::expected<void, Failure>
            {
                static_assert(noexcept(callable.template operator()<Metered>(state, output)));
                const auto called = callable.template operator()<Metered>(state, output);
                if (!called)
                {
                    return called;
                }
                if (!output.value_)
                {
                    switch (output.value_.error())
                    {
                    case DiagnosticCode::ApiInvalidArgument:
                    case DiagnosticCode::OutOfMemory:
                    case DiagnosticCode::ResourceLimitExceeded:
                        return {};
                    default:
                        // Missing/double publication and invariant corruption are
                        // never reclassified as reusable C++ argument/storage errors.
                        return std::unexpected(Failure{output.value_.error(), {}, 0});
                    }
                }
                return {};
            });
        if (!executed)
        {
            return std::unexpected(executed.error());
        }
        if (!output.value_)
        {
            return std::unexpected(LibraryFailure{LibraryFailureKind::Boundary, {output.value_.error(), {}, 0}});
        }
        if constexpr (std::is_void_v<T>)
        {
            return {};
        }
        else
        {
            return std::move(*output.value_);
        }
    }

private:
    LibraryOutput() noexcept = default;
    bool written_ = false;
    std::expected<T, DiagnosticCode> value_{std::unexpect, DiagnosticCode::InternalFailure};
};

}
