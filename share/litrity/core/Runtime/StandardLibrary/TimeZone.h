#pragma once

#include "Runtime/StandardLibrary/Time.h"
#include "Runtime/StandardLibrary/TimeZoneData.h"
#include "Runtime/StandardLibrary/TimeZoneValue.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace litrity_time_zone_unavailable
{
// Some standard libraries implement calendars but have not shipped the C++20 timezone database yet.
// Overload resolution prefers the standard non-template function whenever the facility exists.
template <class... Arguments> constexpr std::nullptr_t current_zone(Arguments&&...) noexcept
{
    return nullptr;
}
}

namespace litrity::runtime::stdlib
{
enum class TimeOverlap : std::uint8_t
{
    Reject,
    Earlier,
    Later
};

template <class Checkpoint> [[nodiscard]] bool trySystemZone(TimeZone& output, Checkpoint checkpoint)
{
    using namespace std::chrono;
    using namespace ::litrity_time_zone_unavailable;
    checkpoint(1);
    const auto observe = []
    {
        using ZonePointer = decltype(current_zone());
        try
        {
            return current_zone();
        }
        catch (const std::runtime_error&)
        {
            return ZonePointer{};
        }
    };
    return [&]<class ZonePointer>(ZonePointer zone)
    {
        if constexpr (std::is_pointer_v<ZonePointer>)
        {
            return zone && TimeZone::tryFind(zone->name(), output, checkpoint);
        }
        else
        {
            return false;
        }
    }(observe());
}

struct ZonedDateTime
{
    DateTime local;
    std::int32_t offsetSeconds = 0;

    bool operator==(const ZonedDateTime&) const = default;
};

// An immutable identity in the checked-in release. No allocation, host lookup,
// environment setting or mutable shared state belongs to this value.
inline TimeZone TimeZone::utc() noexcept
{
    return TimeZone(time_zone_data::utcIndex());
}

inline bool TimeZone::valid() const noexcept
{
    return index_ < time_zone_data::zones().size();
}

inline const time_zone_data::Zone& TimeZone::table() const noexcept
{
    return time_zone_data::zones()[index_];
}

template <class Checkpoint> bool TimeZone::tryFind(std::string_view name, TimeZone& output, Checkpoint checkpoint)
{
    checkpoint(1);
    const auto names = time_zone_data::names();
    const auto found = std::ranges::lower_bound(
        names,
        name,
        [&](std::string_view left, std::string_view right)
        {
            checkpoint(static_cast<std::uint64_t>(std::min(left.size(), right.size())) + 1);
            return left < right;
        },
        &time_zone_data::Name::name);
    if (found == names.end() || found->name != name)
    {
        return false;
    }
    checkpoint(1);
    output = TimeZone(found->zone);
    return true;
}

namespace time_zone_detail
{
[[nodiscard]] inline std::int64_t periodic(std::int64_t epoch) noexcept
{
    return epoch >= time_zone_data::kCycleStart
               ? time_zone_data::kCycleStart + (epoch - time_zone_data::kCycleStart) % time_zone_data::kCycleSeconds
               : epoch;
}

[[nodiscard]] inline std::int64_t seconds(std::int64_t milliseconds) noexcept
{
    return milliseconds / 1000 - (milliseconds % 1000 < 0 ? 1 : 0);
}

[[nodiscard]] inline std::span<const time_zone_data::Transition> transitions(const TimeZone& zone) noexcept
{
    const auto& row = zone.table();
    return time_zone_data::transitions().subspan(row.first, row.count);
}
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] bool
tryLocalTime(std::int64_t milliseconds, const TimeZone& zone, ZonedDateTime& output, Checkpoint checkpoint = {})
{
    checkpoint(1);
    if (!zone.valid() || milliseconds < time_zone_data::kMinimumEpoch * 1000 ||
        milliseconds >= time_zone_data::kMaximumEpoch * 1000)
    {
        return false;
    }
    const auto epoch = time_zone_detail::periodic(time_zone_detail::seconds(milliseconds));
    const auto transitions = time_zone_detail::transitions(zone);
    const auto next = std::ranges::upper_bound(
        transitions,
        epoch,
        [&](std::int64_t left, std::int64_t right)
        {
            checkpoint(1);
            return left < right;
        },
        &time_zone_data::Transition::epochSeconds);
    const auto offset = next == transitions.begin() ? zone.table().initialSeconds : (next - 1)->afterSeconds;
    ZonedDateTime prepared;
    prepared.offsetSeconds = offset;
    // The admitted table interval is far inside i64; the generated offsets are
    // i32 seconds. This addition cannot overflow even at either interval edge.
    if (!tryFromUnixMilliseconds(milliseconds + static_cast<std::int64_t>(offset) * 1000, 0, prepared.local))
    {
        return false;
    }
    checkpoint(1);
    output = prepared;
    return true;
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] bool tryUnixTime(
    const DateTime& local, const TimeZone& zone, TimeOverlap overlap, std::int64_t& output, Checkpoint checkpoint = {})
{
    checkpoint(1);
    std::int64_t naive = 0;
    if (!zone.valid() || overlap > TimeOverlap::Later || !tryToUnixMilliseconds(local, 0, naive))
    {
        return false;
    }
    const auto wall = time_zone_detail::periodic(time_zone_detail::seconds(naive));
    const auto transitions = time_zone_detail::transitions(zone);
    // Generation proves the local gap/overlap windows sorted and disjoint for
    // every table, including the cycle boundary. One predecessor is sufficient.
    const auto next = std::ranges::upper_bound(
        transitions,
        wall,
        [&](std::int64_t left, std::int64_t right)
        {
            checkpoint(1);
            return left < right;
        },
        [](const time_zone_data::Transition& value)
        {
            return value.epochSeconds + std::min(value.beforeSeconds, value.afterSeconds);
        });
    std::int32_t offset = zone.table().initialSeconds;
    if (next != transitions.begin())
    {
        const auto& transition = *(next - 1);
        offset = transition.afterSeconds;
        const auto upper = transition.epochSeconds + std::max(transition.beforeSeconds, transition.afterSeconds);
        if (wall < upper)
        {
            if (transition.afterSeconds > transition.beforeSeconds || overlap == TimeOverlap::Reject)
            {
                return false;
            }
            offset = overlap == TimeOverlap::Earlier ? transition.beforeSeconds : transition.afterSeconds;
        }
    }
    const auto result = naive - static_cast<std::int64_t>(offset) * 1000;
    if (result < time_zone_data::kMinimumEpoch * 1000 || result >= time_zone_data::kMaximumEpoch * 1000)
    {
        return false;
    }
    checkpoint(1);
    output = result;
    return true;
}
}
