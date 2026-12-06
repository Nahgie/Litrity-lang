#pragma once

#include "Runtime/StandardLibrary/Kernel.h"

#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <expected>
#include <limits>
#include <mutex>
#include <numeric>
#include <type_traits>

namespace litrity::runtime::stdlib
{
namespace time_detail
{
// Exact floor(value * numerator / denominator), without a wider integer type.
// Ordinary clock periods take the direct division/multiplication branches.
[[nodiscard]] inline bool scale(std::uint64_t value,
                                std::uint64_t numerator,
                                std::uint64_t denominator,
                                std::uint64_t& result,
                                bool& fractional) noexcept
{
    const auto whole = value / denominator;
    const auto remainder = value % denominator;
    if (whole > std::numeric_limits<std::uint64_t>::max() / numerator)
    {
        return false;
    }
    std::uint64_t extra = 0;
    std::uint64_t residual = 0;
    if (remainder <= std::numeric_limits<std::uint64_t>::max() / numerator)
    {
        const auto product = remainder * numerator;
        extra = product / denominator;
        residual = product % denominator;
    }
    else
    {
        for (std::uint32_t bit = 64; bit != 0; --bit)
        {
            extra *= 2;
            if (residual >= denominator - residual)
            {
                residual -= denominator - residual;
                ++extra;
            }
            else
            {
                residual *= 2;
            }
            if (((numerator >> (bit - 1)) & 1U) != 0)
            {
                if (residual >= denominator - remainder)
                {
                    residual -= denominator - remainder;
                    ++extra;
                }
                else
                {
                    residual += remainder;
                }
            }
        }
    }
    const auto integral = whole * numerator;
    if (integral > std::numeric_limits<std::uint64_t>::max() - extra)
    {
        return false;
    }
    result = integral + extra;
    fractional = residual != 0;
    return true;
}

template <class Duration> [[nodiscard]] bool milliseconds(Duration duration, std::int64_t& output) noexcept
{
    using Representation = typename Duration::rep;
    if constexpr (std::is_integral_v<Representation> && sizeof(Representation) <= sizeof(std::uint64_t))
    {
        using Ratio = std::ratio_divide<typename Duration::period, std::milli>;
        const auto count = duration.count();
        const bool negative = [&]
        {
            if constexpr (std::is_signed_v<Representation>)
            {
                return count < 0;
            }
            else
            {
                return false;
            }
        }();
        const auto encoded = static_cast<std::uint64_t>(count);
        const auto magnitude = negative ? std::uint64_t{0} - encoded : encoded;
        std::uint64_t result = 0;
        bool fractional = false;
        if (!scale(magnitude, Ratio::num, Ratio::den, result, fractional))
        {
            return false;
        }
        constexpr auto kSign = std::uint64_t{1} << 63;
        if (negative)
        {
            if (result > kSign || (result == kSign && fractional))
            {
                return false;
            }
            result += fractional ? 1U : 0U;
            output = result == kSign ? std::numeric_limits<std::int64_t>::min() : -static_cast<std::int64_t>(result);
        }
        else
        {
            if (result >= kSign)
            {
                return false;
            }
            output = static_cast<std::int64_t>(result);
        }
        return true;
    }
    else
    {
        const auto result = std::floor(std::chrono::duration<long double, std::milli>(duration).count());
        constexpr long double kLimit = 9223372036854775808.0L;
        if (!std::isfinite(result) || result < -kLimit || result >= kLimit)
        {
            return false;
        }
        output = static_cast<std::int64_t>(result);
        return true;
    }
}
}
enum class TimeUnit : std::uint8_t
{
    Nanosecond,
    Microsecond,
    Millisecond,
    Second,
    Minute,
    Hour,
    Day
};

struct DateTime
{
    std::int32_t year = 1970;
    std::uint32_t month = 1;
    std::uint32_t day = 1;
    std::uint32_t hour = 0;
    std::uint32_t minute = 0;
    std::uint32_t second = 0;
    std::uint32_t millisecond = 0;

    bool operator==(const DateTime&) const = default;
};

[[nodiscard]] inline constexpr bool
tryConvertTime(std::int64_t value, TimeUnit from, TimeUnit to, std::int64_t& output) noexcept
{
    constexpr std::array<std::int64_t, 7> kNanoseconds{
        1, 1000, 1000000, 1000000000, 60000000000, 3600000000000, 86400000000000};
    const auto source = static_cast<std::uint8_t>(from);
    const auto target = static_cast<std::uint8_t>(to);
    if (source >= kNanoseconds.size() || target >= kNanoseconds.size())
    {
        return false;
    }
    const std::int64_t common = std::gcd(kNanoseconds[source], kNanoseconds[target]);
    const std::int64_t numerator = kNanoseconds[source] / common;
    const std::int64_t denominator = kNanoseconds[target] / common;
    if (value % denominator != 0)
    {
        return false;
    }
    const std::int64_t quotient = value / denominator;
    if (quotient > std::numeric_limits<std::int64_t>::max() / numerator ||
        quotient < std::numeric_limits<std::int64_t>::min() / numerator)
    {
        return false;
    }
    output = quotient * numerator;
    return true;
}

[[nodiscard]] inline constexpr bool
tryToUnixMilliseconds(const DateTime& value, std::int32_t offsetMinutes, std::int64_t& output) noexcept
{
    if (value.year < 1 || value.year > 9999 || value.month < 1 || value.month > 12 || value.day < 1 || value.day > 31 ||
        value.hour > 23 || value.minute > 59 || value.second > 59 || value.millisecond > 999 || offsetMinutes < -1439 ||
        offsetMinutes > 1439)
    {
        return false;
    }
    const std::chrono::year_month_day date(
        std::chrono::year{value.year}, std::chrono::month{value.month}, std::chrono::day{value.day});
    if (!date.ok())
    {
        return false;
    }
    const std::int64_t days = std::chrono::sys_days{date}.time_since_epoch().count();
    output = days * 86400000 + static_cast<std::int64_t>(value.hour) * 3600000 +
             static_cast<std::int64_t>(value.minute) * 60000 + static_cast<std::int64_t>(value.second) * 1000 +
             value.millisecond - static_cast<std::int64_t>(offsetMinutes) * 60000;
    return true;
}

namespace time_detail
{
[[nodiscard]] inline constexpr bool fromDays(std::int64_t days, std::int64_t withinDay, DateTime& output) noexcept
{
    constexpr std::int64_t kFirst = std::chrono::sys_days{std::chrono::year{1} / 1 / 1}.time_since_epoch().count();
    constexpr std::int64_t kAfterLast =
        std::chrono::sys_days{std::chrono::year{10000} / 1 / 1}.time_since_epoch().count();
    if (days < kFirst || days >= kAfterLast)
    {
        return false;
    }
    const std::chrono::year_month_day date{std::chrono::sys_days{std::chrono::days{days}}};
    DateTime result;
    result.year = static_cast<std::int32_t>(static_cast<int>(date.year()));
    result.month = static_cast<std::uint32_t>(static_cast<unsigned>(date.month()));
    result.day = static_cast<std::uint32_t>(static_cast<unsigned>(date.day()));
    result.hour = static_cast<std::uint32_t>(withinDay / 3600000);
    result.minute = static_cast<std::uint32_t>(withinDay / 60000 % 60);
    result.second = static_cast<std::uint32_t>(withinDay / 1000 % 60);
    result.millisecond = static_cast<std::uint32_t>(withinDay % 1000);
    output = result;
    return true;
}

[[nodiscard]] inline constexpr std::int64_t floorDivide(std::int64_t value, std::int64_t divisor) noexcept
{
    return value / divisor - (value % divisor < 0 ? 1 : 0);
}
}

[[nodiscard]] inline constexpr bool
tryFromUnixMilliseconds(std::int64_t value, std::int32_t offsetMinutes, DateTime& output) noexcept
{
    if (offsetMinutes < -1439 || offsetMinutes > 1439)
    {
        return false;
    }
    const std::int64_t offset = static_cast<std::int64_t>(offsetMinutes) * 60000;
    if ((offset > 0 && value > std::numeric_limits<std::int64_t>::max() - offset) ||
        (offset < 0 && value < std::numeric_limits<std::int64_t>::min() - offset))
    {
        return false;
    }
    const std::int64_t local = value + offset;
    const auto remainder = local % 86400000;
    return time_detail::fromDays(
        time_detail::floorDivide(local, 86400000), remainder < 0 ? remainder + 86400000 : remainder, output);
}

[[nodiscard]] inline constexpr bool tryNormalizeCalendar(std::int32_t year,
                                                         std::int32_t month,
                                                         std::int32_t day,
                                                         std::int32_t hour,
                                                         std::int32_t minute,
                                                         std::int32_t second,
                                                         std::int32_t millisecond,
                                                         DateTime& output) noexcept
{
    const std::int64_t months = static_cast<std::int64_t>(month) - 1;
    const auto yearCarry = time_detail::floorDivide(months, 12);
    const auto fullYear = year + yearCarry;
    // Keep the chrono year inside 2000..2399. Whole Gregorian eras and the
    // carry from any i32 clock fields fit in i64 days, even before cancellation.
    const auto era = time_detail::floorDivide(fullYear - 2000, 400);
    const std::chrono::year anchorYear{static_cast<int>(fullYear - era * 400)};
    const std::chrono::month anchorMonth{static_cast<unsigned>(months - yearCarry * 12 + 1)};
    const auto anchor = std::chrono::sys_days{anchorYear / anchorMonth / 1}.time_since_epoch().count();
    const auto clock = ((static_cast<std::int64_t>(hour) * 60 + minute) * 60 + second) * 1000 + millisecond;
    const auto dayCarry = time_detail::floorDivide(clock, 86400000);
    return time_detail::fromDays(anchor + era * 146097 + day - 1 + dayCarry, clock - dayCarry * 86400000, output);
}

// Clock reading is environmental; the integer unit does not promise resolution.
[[nodiscard]] inline bool tryUnixMilliseconds(std::int64_t& output) noexcept
{
    return time_detail::milliseconds(std::chrono::system_clock::now().time_since_epoch(), output);
}

// One clock belongs to one runtime instance; copies and cross-instance epochs are absent.
class MonotonicClock
{
public:
    [[nodiscard]] std::expected<std::uint64_t, ParseError> nanoseconds()
    {
        const std::lock_guard lock(mutex_);
        const auto now = std::chrono::steady_clock::now();
        if (!started_)
        {
            origin_ = now;
            started_ = true;
            return 0;
        }
        using Duration = std::chrono::steady_clock::duration;
        using Representation = Duration::rep;
        if constexpr (std::is_integral_v<Representation> && sizeof(Representation) <= sizeof(std::uint64_t))
        {
            if (now < origin_)
            {
                return std::unexpected(ParseError::OutOfRange);
            }
            const auto difference = static_cast<std::uint64_t>(now.time_since_epoch().count()) -
                                    static_cast<std::uint64_t>(origin_.time_since_epoch().count());
            using Ratio = std::ratio_divide<Duration::period, std::nano>;
            std::uint64_t result = 0;
            bool fractional = false;
            if (!time_detail::scale(difference, Ratio::num, Ratio::den, result, fractional))
            {
                return std::unexpected(ParseError::OutOfRange);
            }
            return result;
        }
        else
        {
            // Convert separately before subtraction so an unusual clock epoch cannot
            // overflow its native duration representation when taking a difference.
            const long double current = std::chrono::duration<long double, std::nano>(now.time_since_epoch()).count();
            const long double origin =
                std::chrono::duration<long double, std::nano>(origin_.time_since_epoch()).count();
            const long double elapsed = current - origin;
            constexpr long double kLimit = 18446744073709551616.0L;
            if (!std::isfinite(elapsed) || elapsed < 0 || elapsed >= kLimit)
            {
                return std::unexpected(ParseError::OutOfRange);
            }
            return static_cast<std::uint64_t>(elapsed);
        }
    }

private:
    std::mutex mutex_;
    std::chrono::steady_clock::time_point origin_{};
    bool started_ = false;
};
}
