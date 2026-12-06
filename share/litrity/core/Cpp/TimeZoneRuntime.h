#pragma once

#include "Cpp/ClosedNumericRuntime.h"
#include "Runtime/StandardLibrary/CppAdapter.h"
#include "Runtime/StandardLibrary/TimeZone.h"

#include <tuple>

namespace litrity::cpp_runtime
{
namespace time_zone_detail
{
template <class Reference, class Value>
[[nodiscard]] std::expected<void, DiagnosticCode>
store(MemoryDomain& memory, const Reference& reference, Value& prepared) noexcept
{
    if constexpr (std::is_pointer_v<Reference>)
    {
        return reference ? reference->moveFrom(prepared) : std::unexpected(DiagnosticCode::InvalidReferenceAccess);
    }
    else if constexpr (requires { reference.storeOwned(memory, std::move(prepared)); })
    {
        return reference.storeOwned(memory, std::move(prepared));
    }
    else
    {
        return reference.store(memory, prepared);
    }
}
}

template <runtime::LibraryOperation Operation, class Result, class Checkpoint, class... Arguments>
[[nodiscard]] std::expected<void, DiagnosticCode>
timeZone(MemoryDomain& memory, Result& result, Checkpoint checkpoint, const Arguments&... arguments) noexcept
{
    namespace library = runtime::stdlib;
    return containAllocation(
        [&]() -> std::expected<void, DiagnosticCode>
        {
            const auto args = std::forward_as_tuple(arguments...);
            if constexpr (Operation == runtime::LibraryOperation::TimeUtcZone)
            {
                checkpoint(1);
                return result.initialize(library::TimeZone::utc());
            }
            else if constexpr (Operation == runtime::LibraryOperation::TimeTryZone ||
                               Operation == runtime::LibraryOperation::TimeTrySystemZone)
            {
                library::TimeZone value;
                const bool found = [&]
                {
                    if constexpr (Operation == runtime::LibraryOperation::TimeTrySystemZone)
                    {
                        return library::trySystemZone(value, checkpoint);
                    }
                    else
                    {
                        return library::TimeZone::tryFind(std::get<0>(args).view(), value, checkpoint);
                    }
                }();
                if (!found)
                {
                    result = false;
                    return {};
                }
                TimeZone prepared;
                const auto initialized = prepared.initialize(value);
                if (!initialized)
                {
                    return initialized;
                }
                const auto stored = time_zone_detail::store(memory, std::get<sizeof...(Arguments) - 1>(args), prepared);
                if (!stored)
                {
                    return stored;
                }
                result = true;
                return {};
            }
            else
            {
                const auto source = closed_numeric_detail::pointer<false>(memory, std::get<1>(args));
                if (!source)
                {
                    return std::unexpected(source.error());
                }
                const auto zone = (*source)->get();
                if (!zone)
                {
                    return std::unexpected(zone.error());
                }
                if (!(**zone).valid())
                {
                    return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
                }
                if constexpr (Operation == runtime::LibraryOperation::TimeTryLocal)
                {
                    library::ZonedDateTime value;
                    if (!library::tryLocalTime(std::get<0>(args), **zone, value, checkpoint))
                    {
                        result = false;
                        return {};
                    }
                    using Pointer =
                        typename decltype(closed_numeric_detail::pointer<false>(memory, std::get<2>(args)))::value_type;
                    using Zoned = std::remove_cv_t<std::remove_pointer_t<Pointer>>;
                    Zoned prepared;
                    const auto initialized = prepared.initialize(
                        [&](auto& target) noexcept -> std::expected<void, DiagnosticCode>
                        {
                            const auto date = target.template appendFieldConstruct<0>();
                            if (!date)
                            {
                                return std::unexpected(date.error());
                            }
                            const auto& local = value.local;
                            const auto populated = (*date)->initializeScalars(local.year,
                                                                              local.month,
                                                                              local.day,
                                                                              local.hour,
                                                                              local.minute,
                                                                              local.second,
                                                                              local.millisecond);
                            if (!populated)
                            {
                                return populated;
                            }
                            return target.template appendField<1>(value.offsetSeconds);
                        });
                    if (!initialized)
                    {
                        return initialized;
                    }
                    const auto stored = time_zone_detail::store(memory, std::get<2>(args), prepared);
                    if (!stored)
                    {
                        return stored;
                    }
                    result = true;
                    return {};
                }
                else
                {
                    static_assert(Operation == runtime::LibraryOperation::TimeTryUnixZone);
                    const auto policy = static_cast<std::uint32_t>(std::get<2>(args));
                    if (policy > static_cast<std::uint32_t>(library::TimeOverlap::Later))
                    {
                        return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
                    }
                    const auto input = closed_numeric_detail::pointer<false>(memory, std::get<0>(args));
                    if (!input)
                    {
                        return std::unexpected(input.error());
                    }
                    const auto local = closed_numeric_detail::readDate(**input);
                    if (!local)
                    {
                        return std::unexpected(local.error());
                    }
                    std::int64_t value = 0;
                    if (!library::tryUnixTime(
                            *local, **zone, static_cast<library::TimeOverlap>(policy), value, checkpoint))
                    {
                        result = false;
                        return {};
                    }
                    const auto stored = system_detail::store(memory, std::get<3>(args), std::move(value));
                    if (!stored)
                    {
                        return std::unexpected(stored.error());
                    }
                    result = true;
                    return {};
                }
            }
        });
}
}
