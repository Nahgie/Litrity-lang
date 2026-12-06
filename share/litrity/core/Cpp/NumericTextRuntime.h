#pragma once

#include "Runtime/LibraryOperation.h"
#include "Runtime/StandardLibrary/CppAdapter.h"
#include "Runtime/StandardLibrary/NumericText.h"

#include <tuple>

namespace litrity::cpp_runtime
{
template <runtime::LibraryOperation Operation, class Scalar, class Result, class Checkpoint, class... Arguments>
[[nodiscard]] std::expected<void, DiagnosticCode>
numericText(MemoryDomain& memory, Result& result, Checkpoint checkpoint, const Arguments&... arguments) noexcept
{
    using runtime::LibraryOperation;
    namespace numeric = runtime::stdlib;
    return containAllocation(
        [&]() -> std::expected<void, DiagnosticCode>
        {
            const auto args = std::forward_as_tuple(arguments...);
            if constexpr (Operation == LibraryOperation::TextFormatInteger ||
                          Operation == LibraryOperation::TextFormatHex)
            {
                numeric::NumericText converted;
                if constexpr (Operation == LibraryOperation::TextFormatInteger)
                {
                    const auto value = numeric::integerText(std::get<0>(args), std::get<1>(args));
                    if (!value)
                    {
                        return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
                    }
                    converted = *value;
                }
                else
                {
                    converted = numeric::hexadecimalText(std::get<0>(args));
                }
                auto owned = String::create(memory,
                                            converted.length,
                                            [&](std::span<char> destination)
                                            {
                                                numeric::text_detail::copy(destination, converted.view(), checkpoint);
                                            });
                if (!owned)
                {
                    return std::unexpected(owned.error());
                }
                result = std::move(*owned);
                return {};
            }
            else if constexpr (Operation == LibraryOperation::TextFormatFixed ||
                               Operation == LibraryOperation::TextFormatScientific ||
                               Operation == LibraryOperation::TextFormatGeneral)
            {
                const auto converted = [&]
                {
                    if constexpr (Operation == LibraryOperation::TextFormatGeneral)
                    {
                        return numeric::generalText(std::get<0>(args), std::get<1>(args));
                    }
                    else
                    {
                        return numeric::decimalText(
                            std::get<0>(args), std::get<1>(args), Operation == LibraryOperation::TextFormatScientific);
                    }
                }();
                auto owned = String::create(memory,
                                            numeric::decimalTextSize(converted),
                                            [&](std::span<char> destination)
                                            {
                                                numeric::decimalTextTo(destination, converted, checkpoint);
                                            });
                if (!owned)
                {
                    return std::unexpected(owned.error());
                }
                result = std::move(*owned);
                return {};
            }
            else
            {
                const auto parsed = [&]
                {
                    if constexpr (Operation == LibraryOperation::IntegerTryParsePrefix)
                    {
                        return numeric::parseIntegerPrefix<Scalar>(
                            std::get<0>(args).view(), std::get<1>(args), checkpoint);
                    }
                    else if constexpr (Operation == LibraryOperation::IntegerTryParseNumberPrefix)
                    {
                        return numeric::parseIntegerNumberPrefix<Scalar>(std::get<0>(args).view(), checkpoint);
                    }
                    else if constexpr (Operation == LibraryOperation::FloatTryParsePrefix)
                    {
                        return numeric::parseFloatPrefix<Scalar>(std::get<0>(args).view(), checkpoint);
                    }
                    else if constexpr (Operation == LibraryOperation::FloatTryParseNumberPrefix)
                    {
                        return numeric::parseNumberPrefix<Scalar>(std::get<0>(args).view(), checkpoint);
                    }
                    else
                    {
                        static_assert(Operation == LibraryOperation::FloatTryParseHex);
                        return numeric::parseHexFloat<Scalar>(std::get<0>(args).view(), checkpoint);
                    }
                }();
                if (!parsed)
                {
                    const auto failure = system_detail::parseFailure(parsed.error());
                    if (!failure)
                    {
                        return std::unexpected(failure.error());
                    }
                    result = false;
                    return {};
                }
                constexpr std::size_t output = Operation == LibraryOperation::IntegerTryParsePrefix ? 2 : 1;
                const auto value = [&]
                {
                    if constexpr (Operation == LibraryOperation::FloatTryParseHex)
                    {
                        return *parsed;
                    }
                    else
                    {
                        return parsed->value;
                    }
                }();
                const auto stored = system_detail::store(memory, std::get<output>(args), value);
                if (!stored)
                {
                    return std::unexpected(stored.error());
                }
                if constexpr (Operation != LibraryOperation::FloatTryParseHex)
                {
                    const auto count = system_detail::store(memory, std::get<output + 1>(args), parsed->consumed);
                    if (!count)
                    {
                        return std::unexpected(count.error());
                    }
                }
                result = true;
                return {};
            }
        });
}
} // namespace litrity::cpp_runtime
