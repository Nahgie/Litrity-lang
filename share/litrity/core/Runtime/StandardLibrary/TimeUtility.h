#pragma once

#include "Runtime/StandardLibrary/HostLocale.h"
#include "Runtime/StandardLibrary/Text.h"
#include "Runtime/StandardLibrary/Time.h"

#include <ctime>
#include <iterator>
#include <sstream>

namespace litrity::runtime::stdlib
{
namespace calendar_detail
{
struct Calendar
{
    DateTime value;
    std::uint32_t weekday = 0;
    std::uint32_t yearDay = 0;
    std::uint32_t isoYear = 0;
    std::uint32_t isoWeek = 0;
    std::int32_t offset = 0;
};

[[nodiscard]] inline constexpr bool validate(const DateTime& value) noexcept
{
    std::int64_t ignored = 0;
    return tryToUnixMilliseconds(value, 0, ignored);
}

[[nodiscard]] inline constexpr std::chrono::sys_days days(const DateTime& value) noexcept
{
    return std::chrono::sys_days{std::chrono::year{value.year} / value.month / value.day};
}

[[nodiscard]] inline constexpr Calendar prepare(const DateTime& value, std::int32_t offset) noexcept
{
    const auto date = days(value);
    const auto weekday = std::chrono::weekday{date}.iso_encoding();
    const auto thursday = date + std::chrono::days{4 - static_cast<int>(weekday)};
    const auto isoYear = std::chrono::year_month_day{thursday}.year();
    return {value,
            weekday,
            static_cast<std::uint32_t>((date - std::chrono::sys_days{std::chrono::year{value.year} / 1 / 1}).count()) +
                1,
            static_cast<std::uint32_t>(static_cast<int>(isoYear)),
            static_cast<std::uint32_t>((thursday - std::chrono::sys_days{isoYear / 1 / 1}).count() / 7) + 1,
            offset};
}

class SizeWriter
{
public:
    std::size_t size = 0;

    void text(std::string_view value)
    {
        size = text_detail::addSize(size, value.size());
    }

    void number(std::uint32_t value, std::size_t width, char = '0')
    {
        std::size_t digits = 1;
        while (value >= 10)
        {
            value /= 10;
            ++digits;
        }
        size = text_detail::addSize(size, std::max(width, digits));
    }
};

class BufferWriter
{
public:
    explicit BufferWriter(std::span<char> target) noexcept
        : target_(target)
    {
    }

    void text(std::string_view value)
    {
        if (value.size() > target_.size() - position_)
        {
            throw std::length_error("calendar format destination is too small");
        }
        std::copy(value.begin(), value.end(), target_.begin() + static_cast<std::ptrdiff_t>(position_));
        position_ += value.size();
    }

    void number(std::uint32_t value, std::size_t width, char padding = '0')
    {
        std::array<char, 10> digits{};
        auto start = digits.size();
        do
        {
            digits[--start] = static_cast<char>('0' + value % 10);
            value /= 10;
        } while (value != 0);
        const auto count = digits.size() - start;
        while (width > count)
        {
            text(std::string_view(&padding, 1));
            --width;
        }
        text(std::string_view(digits.data() + start, count));
    }

private:
    std::span<char> target_;
    std::size_t position_ = 0;
};

template <class Writer, class Checkpoint>
[[nodiscard]] bool render(const Calendar& calendar, std::string_view format, Writer& writer, Checkpoint checkpoint)
{
    constexpr std::array<std::string_view, 7> kDays{
        "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday"};
    constexpr std::array<std::string_view, 12> kMonths{"January",
                                                       "February",
                                                       "March",
                                                       "April",
                                                       "May",
                                                       "June",
                                                       "July",
                                                       "August",
                                                       "September",
                                                       "October",
                                                       "November",
                                                       "December"};
    const auto& value = calendar.value;
    const auto composite = [&](std::string_view pattern)
    {
        return render(calendar, pattern, writer, checkpoint);
    };
    for (std::size_t index = 0; index < format.size();)
    {
        if (format[index] != '%')
        {
            const auto start = index;
            const auto limit = std::min(format.size() - index, text_detail::kWorkChunk) + index;
            while (index < limit && format[index] != '%')
            {
                if (static_cast<unsigned char>(format[index]) < 0x80U)
                {
                    ++index;
                }
                else
                {
                    const auto scalar = unicode::decodeUtf8(format, index);
                    if (!scalar)
                    {
                        return false;
                    }
                    index += scalar->width;
                }
            }
            checkpoint(static_cast<std::uint64_t>(index - start));
            writer.text(format.substr(start, index - start));
            continue;
        }
        checkpoint(1);
        if (++index == format.size())
        {
            return false;
        }
        auto token = format[index++];
        if (token == 'E' || token == 'O')
        {
            const auto permitted = token == 'E' ? std::string_view("cCxXyY") : std::string_view("deHImMSuUVwWy");
            if (index == format.size() || permitted.find(format[index]) == std::string_view::npos)
            {
                return false;
            }
            token = format[index++];
        }
        switch (token)
        {
        case 'a':
            writer.text(kDays[calendar.weekday - 1].substr(0, 3));
            break;
        case 'A':
            writer.text(kDays[calendar.weekday - 1]);
            break;
        case 'b':
        case 'h':
            writer.text(kMonths[value.month - 1].substr(0, 3));
            break;
        case 'B':
            writer.text(kMonths[value.month - 1]);
            break;
        case 'c':
            if (!composite("%a %b %e %T %Y"))
            {
                return false;
            }
            break;
        case 'C':
            writer.number(static_cast<std::uint32_t>(value.year) / 100, 2);
            break;
        case 'd':
            writer.number(value.day, 2);
            break;
        case 'D':
        case 'x':
            if (!composite("%m/%d/%y"))
            {
                return false;
            }
            break;
        case 'e':
            writer.number(value.day, 2, ' ');
            break;
        case 'F':
            if (!composite("%Y-%m-%d"))
            {
                return false;
            }
            break;
        case 'g':
            writer.number(calendar.isoYear % 100, 2);
            break;
        case 'G':
            writer.number(calendar.isoYear, 4);
            break;
        case 'H':
            writer.number(value.hour, 2);
            break;
        case 'I':
            writer.number(value.hour % 12 == 0 ? 12 : value.hour % 12, 2);
            break;
        case 'j':
            writer.number(calendar.yearDay, 3);
            break;
        case 'm':
            writer.number(value.month, 2);
            break;
        case 'M':
            writer.number(value.minute, 2);
            break;
        case 'n':
            writer.text("\n");
            break;
        case 'p':
            writer.text(value.hour < 12 ? "AM" : "PM");
            break;
        case 'r':
            if (!composite("%I:%M:%S %p"))
            {
                return false;
            }
            break;
        case 'R':
            if (!composite("%H:%M"))
            {
                return false;
            }
            break;
        case 'S':
            writer.number(value.second, 2);
            break;
        case 't':
            writer.text("\t");
            break;
        case 'T':
        case 'X':
            if (!composite("%H:%M:%S"))
            {
                return false;
            }
            break;
        case 'u':
            writer.number(calendar.weekday, 1);
            break;
        case 'U':
            writer.number((calendar.yearDay + 6 - calendar.weekday % 7) / 7, 2);
            break;
        case 'V':
            writer.number(calendar.isoWeek, 2);
            break;
        case 'w':
            writer.number(calendar.weekday % 7, 1);
            break;
        case 'W':
            writer.number((calendar.yearDay + 7 - calendar.weekday) / 7, 2);
            break;
        case 'y':
            writer.number(static_cast<std::uint32_t>(value.year) % 100, 2);
            break;
        case 'Y':
            writer.number(static_cast<std::uint32_t>(value.year), 4);
            break;
        case 'z':
        case 'Z':
        {
            if (token == 'Z')
            {
                writer.text("UTC");
                if (calendar.offset == 0)
                {
                    break;
                }
            }
            writer.text(calendar.offset < 0 ? "-" : "+");
            const auto magnitude = static_cast<std::uint32_t>(calendar.offset < 0 ? -calendar.offset : calendar.offset);
            writer.number(magnitude / 60, 2);
            if (token == 'Z')
            {
                writer.text(":");
            }
            writer.number(magnitude % 60, 2);
            break;
        }
        case '%':
            writer.text("%");
            break;
        default:
            return false;
        }
    }
    return true;
}
}

[[nodiscard]] inline constexpr bool tryWeekday(const DateTime& value, std::uint32_t& output) noexcept
{
    if (!calendar_detail::validate(value))
    {
        return false;
    }
    output = std::chrono::weekday{calendar_detail::days(value)}.iso_encoding();
    return true;
}

// C permits an implementation-defined clock epoch. Some CRTs implement clock() with elapsed wall time.
// The public name therefore makes no claim of process CPU accounting.
[[nodiscard]] inline bool tryRuntimeClockNanoseconds(std::uint64_t& output) noexcept
{
    const std::clock_t ticks = std::clock();
    if (ticks == static_cast<std::clock_t>(-1))
    {
        return false;
    }
    if constexpr (std::is_integral_v<std::clock_t> && sizeof(std::clock_t) <= sizeof(std::uint64_t))
    {
        if (ticks < 0 || CLOCKS_PER_SEC <= 0)
        {
            return false;
        }
        bool fractional = false;
        return time_detail::scale(static_cast<std::uint64_t>(ticks),
                                  1000000000,
                                  static_cast<std::uint64_t>(CLOCKS_PER_SEC),
                                  output,
                                  fractional);
    }
    else
    {
        return false;
    }
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] bool tryFormatLocalized(const DateTime& value,
                                      std::string_view format,
                                      std::string_view localeName,
                                      std::pmr::string& output,
                                      Checkpoint checkpoint = {})
{
    checkpoint(localeName.size());
    if (!calendar_detail::validate(value))
    {
        return false;
    }
    const auto selected = tryHostLocale(localeName, output.get_allocator().resource());
    if (!selected)
    {
        return false;
    }
    const auto calendar = calendar_detail::prepare(value, 0);
    std::tm date{};
    date.tm_year = value.year - 1900;
    date.tm_mon = static_cast<int>(value.month) - 1;
    date.tm_mday = static_cast<int>(value.day);
    date.tm_hour = static_cast<int>(value.hour);
    date.tm_min = static_cast<int>(value.minute);
    date.tm_sec = static_cast<int>(value.second);
    date.tm_wday = static_cast<int>(calendar.weekday % 7);
    date.tm_yday = static_cast<int>(calendar.yearDay - 1);
    auto* memory = output.get_allocator().resource();
    using NameStream =
        std::basic_ostringstream<wchar_t, std::char_traits<wchar_t>, std::pmr::polymorphic_allocator<wchar_t>>;
    NameStream names(std::ios::out, std::pmr::polymorphic_allocator<wchar_t>(memory));
    names.exceptions(std::ios::badbit);
    names.imbue(*selected);
    const auto& facet = std::use_facet<std::time_put<wchar_t>>(*selected);
    std::pmr::string prepared(memory);
    for (std::size_t position = 0; position < format.size();)
    {
        if (format[position] != '%')
        {
            const auto block = format.substr(position, text_detail::kWorkChunk);
            const auto next = block.find('%');
            const auto literal = block.substr(0, next);
            checkpoint(literal.size());
            prepared.append(literal);
            position += literal.size();
            continue;
        }
        const auto start = position++;
        if (position == format.size())
        {
            return false;
        }
        char token = format[position++];
        char modifier = 0;
        if (token == 'E' || token == 'O')
        {
            modifier = token;
            const std::string_view allowed = modifier == 'E' ? "cCxXyY" : "deHImMSuUVwWy";
            if (position == format.size() || allowed.find(format[position]) == allowed.npos)
            {
                return false;
            }
            token = format[position++];
        }
        if (modifier != 0 || std::string_view("aAbBhpcxXr").find(token) != std::string_view::npos)
        {
            checkpoint(1);
            names.str(L"");
            if (facet
                    .put(std::ostreambuf_iterator<wchar_t>(names),
                         names,
                         L' ',
                         &date,
                         token == 'h' ? 'b' : token,
                         modifier)
                    .failed())
            {
                return false;
            }
            try
            {
                const auto utf8 =
                    std::filesystem::path(names.view())
                        .string<char8_t, std::char_traits<char8_t>>(std::pmr::polymorphic_allocator<char8_t>(memory));
                prepared.append(utf8.begin(), utf8.end());
            }
            catch (const std::filesystem::filesystem_error&)
            {
                return false;
            }
            continue;
        }
        const auto field = format.substr(start, position - start);
        calendar_detail::SizeWriter size;
        if (!calendar_detail::render(calendar, field, size, checkpoint))
        {
            return false;
        }
        // All locale-independent calendar directives fit in a fixed buffer (the longest is %F).
        std::array<char, 32> bytes{};
        if (size.size > bytes.size())
        {
            return false;
        }
        calendar_detail::BufferWriter buffer(bytes);
        if (!calendar_detail::render(calendar, field, buffer, checkpoint))
        {
            return false;
        }
        prepared.append(bytes.data(), size.size);
    }
    if (!unicode::isValidUtf8(prepared))
    {
        return false;
    }
    checkpoint(prepared.size());
    output = std::move(prepared);
    return true;
}

[[nodiscard]] inline constexpr bool tryDayOfYear(const DateTime& value, std::uint32_t& output) noexcept
{
    if (!calendar_detail::validate(value))
    {
        return false;
    }
    output =
        static_cast<std::uint32_t>(
            (calendar_detail::days(value) - std::chrono::sys_days{std::chrono::year{value.year} / 1 / 1}).count()) +
        1;
    return true;
}

struct TimeFormatPlan
{
    calendar_detail::Calendar calendar;
    std::size_t bytes = 0;
};

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] bool planTimeFormat(const DateTime& value,
                                  std::string_view format,
                                  std::int32_t offsetMinutes,
                                  TimeFormatPlan& output,
                                  Checkpoint checkpoint = {})
{
    if (!calendar_detail::validate(value) || offsetMinutes < -1439 || offsetMinutes > 1439)
    {
        return false;
    }
    const auto calendar = calendar_detail::prepare(value, offsetMinutes);
    calendar_detail::SizeWriter writer;
    if (!calendar_detail::render(calendar, format, writer, checkpoint))
    {
        return false;
    }
    output = {calendar, writer.size};
    return true;
}

template <class Checkpoint = UnmeteredWork>
void formatTimeTo(const TimeFormatPlan& plan,
                  std::string_view format,
                  std::span<char> output,
                  Checkpoint checkpoint = {})
{
    calendar_detail::BufferWriter writer(output);
    if (!calendar_detail::render(plan.calendar, format, writer, checkpoint))
    {
        throw std::invalid_argument("calendar format changed after validation");
    }
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] bool tryFormatTime(const DateTime& value,
                                 std::string_view format,
                                 std::int32_t offsetMinutes,
                                 std::pmr::string& output,
                                 Checkpoint checkpoint = {})
{
    TimeFormatPlan plan;
    if (!planTimeFormat(value, format, offsetMinutes, plan, checkpoint))
    {
        return false;
    }
    auto prepared = text_detail::create(plan.bytes,
                                        output.get_allocator().resource(),
                                        [&](std::span<char> target)
                                        {
                                            formatTimeTo(plan, format, target, checkpoint);
                                        });
    output = std::move(prepared);
    return true;
}
}
