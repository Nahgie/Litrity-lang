#pragma once

#include "Cpp/LibraryWork.h"
#include "Cpp/MemoryDomain.h"
#include "Cpp/StringValue.h"
#include "Runtime/LibraryOperation.h"
#include "Runtime/StandardLibrary/TextFormat.h"

#include <tuple>
#include <type_traits>

namespace litrity::cpp_runtime
{
namespace text_format_detail
{
template <class Reference> [[nodiscard]] auto stylePointer(const Reference& reference) noexcept
{
    if constexpr (std::is_pointer_v<Reference>)
    {
        return reference
                   ? std::expected<Reference, DiagnosticCode>{reference}
                   : std::expected<Reference, DiagnosticCode>{std::unexpected(DiagnosticCode::InvalidReferenceAccess)};
    }
    else
    {
        return reference.readPointer();
    }
}

template <class Style>
[[nodiscard]] std::expected<runtime::stdlib::NumberStyle, DiagnosticCode> readStyle(const Style& value) noexcept
{
    const auto width = value.template field<0>();
    const auto alignment = value.template field<1>();
    const auto fill = value.template field<2>();
    const auto sign = value.template field<3>();
    const auto alternate = value.template field<4>();
    const auto zeroPad = value.template field<5>();
    if (!width || !alignment || !fill || !sign || !alternate || !zeroPad)
    {
        return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
    }
    return runtime::stdlib::NumberStyle{**width,
                                        static_cast<runtime::stdlib::TextAlignment>(**alignment),
                                        static_cast<std::uint32_t>(**fill),
                                        static_cast<runtime::stdlib::TextSign>(**sign),
                                        **alternate,
                                        **zeroPad};
}
} // namespace text_format_detail

template <runtime::LibraryOperation Operation, class Result, class Checkpoint, class... Arguments>
[[nodiscard]] std::expected<void, DiagnosticCode>
textFormat(MemoryDomain& memory, Result& result, Checkpoint checkpoint, const Arguments&... arguments) noexcept
{
    using runtime::LibraryOperation;
    namespace format = runtime::stdlib;
    return containAllocation(
        [&]() -> std::expected<void, DiagnosticCode>
        {
            const auto args = std::forward_as_tuple(arguments...);
            if constexpr (Operation == LibraryOperation::TextNumberStyle)
            {
                using Alignment = std::remove_cvref_t<decltype(**result.template field<1>())>;
                using Sign = std::remove_cvref_t<decltype(**result.template field<3>())>;
                return result.initializeScalars(std::uint64_t{0},
                                                static_cast<Alignment>(1),
                                                std::uint32_t{0x20},
                                                static_cast<Sign>(0),
                                                false,
                                                false);
            }
            else if constexpr (Operation == LibraryOperation::TextFormatString)
            {
                const auto input = std::get<0>(args).view();
                const auto plan = format::planStringFormat(input,
                                                           std::get<1>(args),
                                                           std::get<2>(args),
                                                           static_cast<format::TextAlignment>(std::get<3>(args)),
                                                           std::get<4>(args),
                                                           checkpoint,
                                                           true);
                if (!plan)
                {
                    return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
                }
                if (plan->inputBytes == input.size() && plan->layout.leftBytes == 0 && plan->layout.rightBytes == 0)
                {
                    auto shared = std::get<0>(args).clone();
                    if (!shared)
                    {
                        return std::unexpected(shared.error());
                    }
                    result = std::move(*shared);
                    return {};
                }
                auto owned = String::create(memory,
                                            plan->layout.bytes,
                                            [&](std::span<char> target)
                                            {
                                                format::formattedTextTo(target, *plan, input, checkpoint);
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
                constexpr std::size_t styleIndex = Operation == LibraryOperation::TextFormatHexStyle ? 1 : 2;
                const auto& operand = std::get<styleIndex>(args);
                const auto create = [&](std::size_t size, auto fill) -> std::expected<void, DiagnosticCode>
                {
                    auto owned = String::create(memory, size, fill);
                    if (!owned)
                    {
                        return std::unexpected(owned.error());
                    }
                    result = std::move(*owned);
                    return {};
                };
                if constexpr (Operation == LibraryOperation::TextFormatIntegerStyle &&
                              std::is_same_v<std::remove_cvref_t<decltype(operand)>, std::uint64_t>)
                {
                    const auto number = format::integerText(std::get<0>(args), std::get<1>(args));
                    if (!number)
                    {
                        return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
                    }
                    return create(format::zeroPaddedIntegerSize(*number, operand),
                                  [&](std::span<char> target)
                                  {
                                      format::writeZeroPaddedInteger(target, *number, checkpoint);
                                  });
                }
                else
                {
                    const auto source = text_format_detail::stylePointer(operand);
                    if (!source)
                    {
                        return std::unexpected(source.error());
                    }
                    const auto style = text_format_detail::readStyle(**source);
                    if (!style)
                    {
                        return std::unexpected(style.error());
                    }
                    const auto plan = [&]
                    {
                        if constexpr (Operation == LibraryOperation::TextFormatIntegerStyle)
                        {
                            return format::planIntegerFormat(std::get<0>(args), std::get<1>(args), *style);
                        }
                        else if constexpr (Operation == LibraryOperation::TextFormatHexStyle)
                        {
                            return format::planHexFormat(std::get<0>(args), *style);
                        }
                        else
                        {
                            constexpr auto kind = Operation == LibraryOperation::TextFormatFixedStyle
                                                      ? format::DecimalFormat::Fixed
                                                  : Operation == LibraryOperation::TextFormatScientificStyle
                                                      ? format::DecimalFormat::Scientific
                                                      : format::DecimalFormat::General;
                            return format::planDecimalFormat(std::get<0>(args), std::get<1>(args), kind, *style);
                        }
                    }();
                    if (!plan)
                    {
                        return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
                    }
                    return create(plan->layout.bytes,
                                  [&](std::span<char> target)
                                  {
                                      format::formattedTextTo(target, *plan, checkpoint);
                                  });
                }
            }
        });
}
} // namespace litrity::cpp_runtime
