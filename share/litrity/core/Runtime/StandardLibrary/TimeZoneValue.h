#pragma once

#include "Runtime/StandardLibrary/Kernel.h"

#include <cstdint>
#include <limits>
#include <string_view>

namespace litrity::runtime::stdlib
{
namespace time_zone_data
{
struct Zone;
}

// Storage and transfer do not depend on the tables. The shared closed-value
// wrapper includes this file without pulling unused timezone data into a bundle.
class TimeZone
{
public:
    TimeZone() noexcept = default;

    [[nodiscard]] static TimeZone utc() noexcept;
    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] const time_zone_data::Zone& table() const noexcept;

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] static bool tryFind(std::string_view name, TimeZone& output, Checkpoint checkpoint = {});

    bool operator==(const TimeZone&) const = default;

private:
    explicit TimeZone(std::uint32_t index) noexcept
        : index_(index)
    {
    }

    std::uint32_t index_ = std::numeric_limits<std::uint32_t>::max();
};
}
