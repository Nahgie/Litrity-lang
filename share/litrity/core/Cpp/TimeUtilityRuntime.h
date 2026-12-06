#pragma once

#include "Cpp/ClosedNumericRuntime.h"
#include "Runtime/StandardLibrary/CppAdapter.h"
#include "Runtime/StandardLibrary/TimeUtility.h"

#include <tuple>

namespace litrity::cpp_runtime
{
template <runtime::LibraryOperation Operation, class Result, class Checkpoint, class... Arguments>
[[nodiscard]] std::expected<void, DiagnosticCode>
timeUtility(MemoryDomain& memory, Result& result, Checkpoint checkpoint, const Arguments&... arguments) noexcept
{
    using runtime::LibraryOperation;
    return containAllocation(
        [&]() -> std::expected<void, DiagnosticCode>
        {
            const auto args = std::forward_as_tuple(arguments...);
            if constexpr (Operation == LibraryOperation::TimeTryRuntimeClockNanoseconds)
            {
                checkpoint(1);
                std::uint64_t clockValue = 0;
                if (!runtime::stdlib::tryRuntimeClockNanoseconds(clockValue))
                {
                    result = false;
                    return {};
                }
                const auto stored = system_detail::store(memory, std::get<0>(args), std::move(clockValue));
                if (!stored)
                {
                    return std::unexpected(stored.error());
                }
                result = *stored;
                return {};
            }
            else
            {
                const auto source = closed_numeric_detail::pointer<false>(memory, std::get<0>(args));
                if (!source)
                {
                    return std::unexpected(source.error());
                }
                const auto value = closed_numeric_detail::readDate(**source);
                if (!value)
                {
                    return std::unexpected(value.error());
                }
                const auto stored = [&]() -> std::expected<bool, DiagnosticCode>
                {
                    if constexpr (Operation == LibraryOperation::TimeTryFormat)
                    {
                        runtime::stdlib::TimeFormatPlan plan;
                        const auto format = std::get<1>(args).view();
                        if (!runtime::stdlib::planTimeFormat(*value, format, std::get<2>(args), plan, checkpoint))
                        {
                            return false;
                        }
                        auto owned = String::create(memory,
                                                    plan.bytes,
                                                    [&](std::span<char> target)
                                                    {
                                                        runtime::stdlib::formatTimeTo(plan, format, target, checkpoint);
                                                    });
                        if (!owned)
                        {
                            return std::unexpected(owned.error());
                        }
                        return system_detail::store(memory, std::get<3>(args), std::move(*owned));
                    }
                    else if constexpr (Operation == LibraryOperation::TimeTryFormatLocalized)
                    {
                        return system_detail::stringOutput(
                            memory,
                            std::get<3>(args),
                            [&](std::pmr::string& text)
                            {
                                return runtime::stdlib::tryFormatLocalized(
                                    *value, std::get<1>(args).view(), std::get<2>(args).view(), text, checkpoint);
                            });
                    }
                    else
                    {
                        std::uint32_t output = 0;
                        const bool success = [&]
                        {
                            if constexpr (Operation == LibraryOperation::TimeTryWeekday)
                            {
                                return runtime::stdlib::tryWeekday(*value, output);
                            }
                            else
                            {
                                static_assert(Operation == LibraryOperation::TimeTryDayOfYear);
                                return runtime::stdlib::tryDayOfYear(*value, output);
                            }
                        }();
                        return success ? system_detail::store(memory, std::get<1>(args), std::move(output))
                                       : std::expected<bool, DiagnosticCode>{false};
                    }
                }();
                if (!stored)
                {
                    return std::unexpected(stored.error());
                }
                result = *stored;
                return {};
            }
        });
}
}
