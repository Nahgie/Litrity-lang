#pragma once

#include "Diagnostics/DiagnosticRegistry.h"
#include "Runtime/CallLimits.h"
#include "Runtime/ExecutionWorkBudget.h"
#include "Runtime/IntegerWrapping.h"

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>

namespace litrity::cpp_runtime
{

// Private generated-code transport. No compiler, VM, allocator or platform state
// crosses this boundary. Errors stop the invocation through explicit returns.
struct Location
{
    // Boundary validation can fail without a source expression. Match SourceRange's
    // absent-source sentinel instead of attributing such a failure to source zero.
    std::uint32_t source = std::numeric_limits<std::uint32_t>::max();
    std::size_t begin = 0;
    std::size_t end = 0;
};

struct Failure
{
    DiagnosticCode code;
    Location location;
    std::uint32_t function;
};

// Registers have a C++ object even before their language value is initialized.
// Reconstruct only that contained value: frame storage and its memory domain
// keep their identity, and an empty or already ended register is safe to reuse.
template <typename T> void endValueLifetime(T& value) noexcept
{
    static_assert(std::is_nothrow_default_constructible_v<T> && std::is_nothrow_destructible_v<T>);
    std::destroy_at(std::addressof(value));
    ::new (static_cast<void*>(std::addressof(value))) T;
}

template <typename T>
[[nodiscard]] std::expected<T, Failure> workExhausted(Location location, std::uint32_t function) noexcept
{
    // Return the final expected object directly into the caller's return slot.
    // Failure construction must not enlarge every active recursive body with
    // otherwise unused unexpected/Failure temporaries (notably under ASan).
    return std::unexpected(Failure{DiagnosticCode::ResourceLimitExceeded, location, function});
}

class Invocation
{
public:
    explicit Invocation(runtime::CallLimits limits = {}, std::uint64_t maximumWork = 0) noexcept
        : limits_(normalizedLimits(limits))
        , work_(maximumWork)
        , selectedWork_(work_)
    {
        work_.resetExclusive();
    }

    Invocation(const Invocation&) = delete;
    Invocation& operator=(const Invocation&) = delete;

    // Capture the logical ancestry before publishing a child. The parent's
    // counters remain local; only the already-promoted exact work credit is shared.
    explicit Invocation(Invocation& parent) noexcept
        : limits_(parent.limits_)
        , selectedWork_(parent.selectedWork_)
        , bytes_(parent.bytes_)
        , remainingDepth_(parent.remainingDepth_)
        , ancestorBytes_(bytes_)
    {
        selectedWork_.share();
    }

    // A leaf with no observable frame can discharge admission immediately.
    // Byte-limited and exhausted invocations retain the precise entry diagnostic.
    [[nodiscard]] bool admitsUnboundedLeaf() const noexcept
    {
        return static_cast<std::int32_t>(remainingDepth_) > 0;
    }

    [[nodiscard]] DiagnosticCode enter(std::uint64_t bytes) noexcept
    {
        // The immutable limit is normalized once. Invalid input remains at
        // depth zero; valid depths cannot pass their admitted maximum.
        if (remainingDepth() == 0)
        {
            return limits_.maximumCallDepth == 0 ? DiagnosticCode::ApiInvalidArgument
                                                 : DiagnosticCode::CallDepthExceeded;
        }
        if (!runtime::callFrameFits(limits_.maximumStackBytes, bytes_, bytes))
        {
            return DiagnosticCode::ResourceLimitExceeded;
        }
        --remainingDepth_;
        bytes_ += bytes;
        return DiagnosticCode::None;
    }

    void leave(std::uint64_t bytes) noexcept
    {
        ++remainingDepth_;
        bytes_ -= bytes;
    }

    struct TailQuota
    {
        std::uint32_t remaining;
        DiagnosticCode exhausted;
    };

    // After a successful entry, a self-only scalar body can observe neither
    // the invocation counters nor a change of limits. Each subsequent self
    // call spends one unit at its original site. A tie fails on depth first.
    [[nodiscard]] TailQuota tailQuota(std::uint64_t frameBytes) const noexcept
    {
        const std::uint32_t depth = remainingDepth();
        if (limits_.maximumStackBytes != 0 && frameBytes != 0)
        {
            const std::uint64_t frames = (limits_.maximumStackBytes - bytes_) / frameBytes;
            if (frames < depth)
            {
                return {static_cast<std::uint32_t>(frames), DiagnosticCode::ResourceLimitExceeded};
            }
        }
        return {depth, DiagnosticCode::CallDepthExceeded};
    }

    [[nodiscard]] bool idle() const noexcept
    {
        return remainingDepth_ == ancestorRemainingDepth_ && bytes_ == ancestorBytes_;
    }

    [[nodiscard]] bool hasNoFrames() const noexcept
    {
        return remainingDepth() == limits_.maximumCallDepth && bytes_ == 0;
    }

    [[nodiscard]] bool consumeWork(std::uint64_t amount = 1) noexcept
    {
        return selectedWork_.consume(amount);
    }

    [[nodiscard]] bool metered() const noexcept
    {
        return selectedWork_.enabled();
    }

    // Called by the root only after initializer frames and cleanup have joined.
    // Entry is a new invocation; individual calls/branches never refill credit.
    void resetWork() noexcept
    {
        work_.resetExclusive();
    }

private:
    [[nodiscard]] std::uint32_t remainingDepth() const noexcept
    {
        return remainingDepth_ & ~kByteLimited;
    }

    [[nodiscard]] static constexpr runtime::CallLimits normalizedLimits(runtime::CallLimits limits) noexcept
    {
        limits.maximumCallDepth = limits.valid() ? limits.selectedCallDepth() : 0;
        return limits;
    }

    runtime::CallLimits limits_;
    runtime::ExecutionWorkBudget work_;
    runtime::ExecutionWorkBudget& selectedWork_;
    std::uint64_t bytes_ = 0;
    // The high bit selects the ordinary byte-limit check. Admitted depth never
    // exceeds 65536, so decrement/increment preserves that bit across each frame.
    static constexpr std::uint32_t kByteLimited = std::uint32_t{1} << 31;
    static_assert(runtime::kMaximumCallDepth < kByteLimited);
    std::uint32_t remainingDepth_ = limits_.maximumCallDepth | (limits_.maximumStackBytes ? kByteLimited : 0U);
    const std::uint64_t ancestorBytes_ = 0;
    const std::uint32_t ancestorRemainingDepth_ = remainingDepth_;
};

// Compose the remaining nonnegative steps of a closed affine descent.
// The first multiply/add keeps the language's signed wrapping semantics.
template <std::int32_t Factor, std::int32_t Divisor>
[[nodiscard]] constexpr std::optional<std::int32_t>
affineTailResult(std::int32_t seed, std::int32_t depth, Invocation::TailQuota quota) noexcept
{
    constexpr std::uint32_t kMaximumSteps = 64;
    static_assert(Factor > 0 && Divisor >= 2);
    static_assert(std::int64_t{Divisor - 1} * Factor + kMaximumSteps <= std::numeric_limits<std::int32_t>::max());
    const auto steps = static_cast<std::uint32_t>(depth);
    if (steps == 0 || steps > kMaximumSteps || steps > quota.remaining)
    {
        return {};
    }
    const auto first = runtime::wrappingAdd(runtime::wrappingMultiply(seed, Factor), depth);
    if (first < 0)
    {
        return {};
    }

    struct Transform
    {
        std::uint32_t scale;
        std::uint32_t offset;
    };

    static constexpr auto coefficients = []
    {
        std::array<Transform, kMaximumSteps> result{};
        result[0] = {1, 0};
        for (std::uint32_t n = 1; n < result.size(); ++n)
        {
            // Apply the (Factor*x+n) step before the transform for n-1.
            const auto [scale, offset] = result[n - 1];
            result[n] = {static_cast<std::uint32_t>(std::uint64_t{scale} * Factor % Divisor),
                         static_cast<std::uint32_t>((std::uint64_t{scale} * n + offset) % Divisor)};
        }
        return result;
    }();
    const auto [scale, offset] = coefficients[steps - 1];
    return static_cast<std::int32_t>((std::uint64_t{static_cast<std::uint32_t>(first)} * scale + offset) % Divisor);
}

// Created only after enter succeeds. Every return, including a nested fatal
// error, releases exactly this frame's logical stack charge without allocation.
class Frame
{
public:
    Frame(Invocation& invocation, std::uint64_t bytes) noexcept
        : invocation_(invocation)
        , bytes_(bytes)
    {
    }

    ~Frame()
    {
        invocation_.leave(bytes_);
    }

    Frame(const Frame&) = delete;
    Frame& operator=(const Frame&) = delete;

private:
    Invocation& invocation_;
    std::uint64_t bytes_;
};

template <typename T>
concept Integer = std::integral<T> && !std::same_as<T, bool> && sizeof(T) <= sizeof(std::uint64_t);

template <Integer T> using Checked = std::expected<T, DiagnosticCode>;

template <Integer T> [[nodiscard]] constexpr Checked<T> add(T lhs, T rhs) noexcept
{
    constexpr auto kMaximum = std::numeric_limits<T>::max();
    if constexpr (std::is_signed_v<T>)
    {
        constexpr auto kMinimum = std::numeric_limits<T>::min();
        if (rhs < 0 && lhs < kMinimum - rhs)
        {
            return std::unexpected(DiagnosticCode::IntegerUnderflow);
        }
        if (rhs > 0 && lhs > kMaximum - rhs)
        {
            return std::unexpected(DiagnosticCode::IntegerOverflow);
        }
    }
    else if (lhs > kMaximum - rhs)
    {
        return std::unexpected(DiagnosticCode::IntegerOverflow);
    }
    return static_cast<T>(lhs + rhs);
}

template <Integer T> [[nodiscard]] constexpr Checked<T> subtract(T lhs, T rhs) noexcept
{
    if constexpr (std::is_signed_v<T>)
    {
        if (rhs < 0 && lhs > std::numeric_limits<T>::max() + rhs)
        {
            return std::unexpected(DiagnosticCode::IntegerOverflow);
        }
        if (rhs > 0 && lhs < std::numeric_limits<T>::min() + rhs)
        {
            return std::unexpected(DiagnosticCode::IntegerUnderflow);
        }
    }
    else if (lhs < rhs)
    {
        return std::unexpected(DiagnosticCode::IntegerUnderflow);
    }
    return static_cast<T>(lhs - rhs);
}

template <Integer T> [[nodiscard]] constexpr Checked<T> multiply(T lhs, T rhs) noexcept
{
    constexpr auto kMaximum = std::numeric_limits<T>::max();
    if constexpr (std::is_signed_v<T>)
    {
        constexpr auto kMinimum = std::numeric_limits<T>::min();
        if ((lhs > 0 && rhs > 0 && lhs > kMaximum / rhs) || (lhs < 0 && rhs < 0 && lhs < kMaximum / rhs))
        {
            return std::unexpected(DiagnosticCode::IntegerOverflow);
        }
        if ((lhs > 0 && rhs < 0 && rhs < kMinimum / lhs) || (lhs < 0 && rhs > 0 && lhs < kMinimum / rhs))
        {
            return std::unexpected(DiagnosticCode::IntegerUnderflow);
        }
        return static_cast<T>(lhs * rhs);
    }
    else
    {
        if (rhs != 0 && lhs > kMaximum / rhs)
        {
            return std::unexpected(DiagnosticCode::IntegerOverflow);
        }
        // The product fits T, so it also fits any integral promotion of T.
        return static_cast<T>(lhs * rhs);
    }
}

template <Integer T> [[nodiscard]] constexpr Checked<T> divide(T lhs, T rhs) noexcept
{
    if (rhs == 0)
    {
        return std::unexpected(DiagnosticCode::DivisionByZero);
    }
    if constexpr (std::is_signed_v<T>)
    {
        if (lhs == std::numeric_limits<T>::min() && rhs == -1)
        {
            return std::unexpected(DiagnosticCode::IntegerOverflow);
        }
    }
    return static_cast<T>(lhs / rhs);
}

template <Integer T> [[nodiscard]] constexpr Checked<T> remainder(T lhs, T rhs) noexcept
{
    if (rhs == 0)
    {
        return std::unexpected(DiagnosticCode::DivisionByZero);
    }
    if constexpr (std::is_signed_v<T>)
    {
        if (lhs == std::numeric_limits<T>::min() && rhs == -1)
        {
            return T{0};
        }
    }
    return static_cast<T>(lhs % rhs);
}

template <std::signed_integral T> [[nodiscard]] constexpr Checked<T> negate(T value) noexcept
{
    if (value == std::numeric_limits<T>::min())
    {
        return std::unexpected(DiagnosticCode::IntegerOverflow);
    }
    return static_cast<T>(-value);
}

template <Integer To, Integer From> [[nodiscard]] constexpr Checked<To> convert(From value) noexcept
{
    if (!std::in_range<To>(value))
    {
        return std::unexpected(DiagnosticCode::InvalidConversion);
    }
    return static_cast<To>(value);
}

template <Integer T> [[nodiscard]] constexpr Checked<std::uint32_t> character(T value) noexcept
{
    if (std::cmp_less(value, 0) || std::cmp_greater(value, 0x10ffffU) ||
        (std::cmp_greater_equal(value, 0xd800U) && std::cmp_less_equal(value, 0xdfffU)))
    {
        return std::unexpected(DiagnosticCode::InvalidUnicodeScalar);
    }
    return static_cast<std::uint32_t>(value);
}

template <Integer T, Integer Count> [[nodiscard]] constexpr Checked<T> shiftLeft(T value, Count count) noexcept
{
    constexpr auto kWidth = std::numeric_limits<std::make_unsigned_t<T>>::digits;
    if (std::cmp_less(count, 0) || std::cmp_greater_equal(count, kWidth))
    {
        return std::unexpected(DiagnosticCode::InvalidShiftCount);
    }
    const auto shift = static_cast<std::uint32_t>(count);
    if constexpr (std::is_signed_v<T>)
    {
        const auto raw = static_cast<std::uint64_t>(value);
        const bool negative = value < 0;
        const std::uint64_t magnitude = negative ? std::uint64_t{0} - raw : raw;
        const std::uint64_t limit = negative
                                        ? std::uint64_t{0} - static_cast<std::uint64_t>(std::numeric_limits<T>::min())
                                        : static_cast<std::uint64_t>(std::numeric_limits<T>::max());
        if (magnitude > (limit >> shift))
        {
            return std::unexpected(negative ? DiagnosticCode::IntegerUnderflow : DiagnosticCode::IntegerOverflow);
        }
        const std::uint64_t shifted = magnitude << shift;
        // The unsigned-to-signed conversion is specified modulo 2^N in C++23.
        return static_cast<T>(negative ? std::uint64_t{0} - shifted : shifted);
    }
    else
    {
        if (value > (std::numeric_limits<T>::max() >> shift))
        {
            return std::unexpected(DiagnosticCode::IntegerOverflow);
        }
        return static_cast<T>(static_cast<std::uint64_t>(value) << shift);
    }
}

template <Integer T, Integer Count> [[nodiscard]] constexpr Checked<T> shiftRight(T value, Count count) noexcept
{
    constexpr auto kWidth = std::numeric_limits<std::make_unsigned_t<T>>::digits;
    if (std::cmp_less(count, 0) || std::cmp_greater_equal(count, kWidth))
    {
        return std::unexpected(DiagnosticCode::InvalidShiftCount);
    }
    // C++23 defines signed right shift as division rounded toward -infinity.
    return static_cast<T>(value >> static_cast<std::uint32_t>(count));
}

} // namespace litrity::cpp_runtime
