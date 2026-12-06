#pragma once

#include "Runtime/LibraryOperation.h"
#include "Runtime/StandardLibrary/Collation.h"
#include "Runtime/StandardLibrary/CppAdapter.h"
#include "Runtime/StandardLibrary/HostLocale.h"
#include "Runtime/StandardLibrary/HostNumber.h"
#include "Runtime/StandardLibrary/CppAdapter.h"

#include <tuple>

namespace litrity::cpp_runtime
{
template <runtime::LibraryOperation Operation, class Result, class Checkpoint, class... Arguments>
[[nodiscard]] std::expected<void, DiagnosticCode>
collation(MemoryDomain& memory, Result& result, Checkpoint checkpoint, const Arguments&... arguments) noexcept
{
    namespace library = runtime::stdlib;
    return containAllocation(
        [&]() -> std::expected<void, DiagnosticCode>
        {
            const auto args = std::forward_as_tuple(arguments...);
            if constexpr (Operation == runtime::LibraryOperation::TextTryFormatNumberLocale ||
                          Operation == runtime::LibraryOperation::TextTryFormatMoneyLocale)
            {
                const auto stored = system_detail::stringOutput(
                    memory,
                    std::get<3>(args),
                    [&](std::pmr::string& text)
                    {
                        if constexpr (Operation == runtime::LibraryOperation::TextTryFormatNumberLocale)
                        {
                            return library::tryFormatNumberLocale(
                                std::get<0>(args), std::get<1>(args), std::get<2>(args).view(), text, checkpoint);
                        }
                        else
                        {
                            return library::tryFormatMoneyLocale(
                                std::get<0>(args), std::get<1>(args), std::get<2>(args).view(), text, checkpoint);
                        }
                    });
                if (!stored)
                {
                    return std::unexpected(stored.error());
                }
                result = *stored;
            }
            else if constexpr (Operation == runtime::LibraryOperation::CollationTryCompareLocale)
            {
                std::int32_t order = 0;
                if (!library::tryCompareLocale(std::get<0>(args).view(),
                                               std::get<1>(args).view(),
                                               std::get<2>(args).view(),
                                               order,
                                               &memory,
                                               checkpoint))
                {
                    result = false;
                    return {};
                }
                const auto stored = system_detail::store(memory, std::get<3>(args), std::move(order));
                if (!stored)
                {
                    return std::unexpected(stored.error());
                }
                result = *stored;
            }
            else if constexpr (Operation == runtime::LibraryOperation::CollationCompare)
            {
                const auto value = library::compareCollation(std::get<0>(args).view(),
                                                             std::get<1>(args).view(),
                                                             static_cast<library::CollationStrength>(std::get<2>(args)),
                                                             &memory,
                                                             checkpoint);
                if (!value)
                {
                    return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
                }
                result = *value;
            }
            else
            {
                static_assert(Operation == runtime::LibraryOperation::CollationKey);
                const auto strength = static_cast<library::CollationStrength>(std::get<1>(args));
                auto prepared =
                    library::collation_detail::plan(std::get<0>(args).view(), strength, &memory, checkpoint);
                if (!prepared)
                {
                    return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
                }
                auto owned = Result::create(memory,
                                            library::collationKeySize(*prepared, strength, checkpoint),
                                            [&](auto& elements) noexcept -> std::expected<void, DiagnosticCode>
                                            {
                                                return containAllocation(
                                                    [&]() -> std::expected<void, DiagnosticCode>
                                                    {
                                                        library::collationKeyTo(
                                                            *prepared,
                                                            strength,
                                                            [&](std::uint8_t value)
                                                            {
                                                                elements.emplace_back(std::uint8_t{value});
                                                            },
                                                            checkpoint);
                                                        return {};
                                                    });
                                            });
                if (!owned)
                {
                    return std::unexpected(owned.error());
                }
                result = std::move(*owned);
            }
            return {};
        });
}
}
