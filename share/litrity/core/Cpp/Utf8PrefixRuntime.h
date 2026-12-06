#pragma once

#include "Cpp/ArrayAlgorithmRuntime.h"
#include "Cpp/ReferencePublication.h"
#include "Runtime/LibraryOperation.h"
#include "Runtime/StandardLibrary/Utf8Prefix.h"

#include <tuple>

namespace litrity::cpp_runtime
{
namespace utf8_prefix_detail
{
template <class Reference, class Value>
[[nodiscard]] std::expected<ReferencePublicationStage, DiagnosticCode> preparePublication(const Reference& reference,
                                                                                          const Value& value) noexcept
{
    if constexpr (requires { reference.preparePublication(value); })
    {
        return reference.preparePublication(value);
    }
    else
    {
        return ReferencePublicationStage{};
    }
}
} // namespace utf8_prefix_detail

template <runtime::LibraryOperation Operation, class Result, class Checkpoint, class... Arguments>
[[nodiscard]] std::expected<void, DiagnosticCode>
utf8Prefix(MemoryDomain& memory, Result& result, Checkpoint checkpoint, const Arguments&... arguments) noexcept
{
    static_assert(Operation == runtime::LibraryOperation::TextDecodeUtf8Prefix);
    namespace text = runtime::stdlib;
    return containAllocation(
        [&]() -> std::expected<void, DiagnosticCode>
        {
            const auto args = std::forward_as_tuple(arguments...);
            const auto input = array_algorithm_detail::pointer<false>(memory, std::get<0>(args));
            if (!input)
            {
                return std::unexpected(input.error());
            }
            using Array = std::remove_cvref_t<decltype(**input)>;
            using Access = ArrayAlgorithmAccess<Array>;
            const auto valid = Access::validate(**input);
            if (!valid)
            {
                return std::unexpected(valid.error());
            }
            const auto read = [&](std::size_t index)
            {
                return Access::element(**input, index);
            };
            const auto fromByte = std::get<1>(args);
            const auto plan = text::planUtf8Prefix((*input)->size(), fromByte, std::get<2>(args), read, checkpoint);
            if (!plan)
            {
                return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
            }
            if (plan->status == text::Utf8Status::Invalid)
            {
                result = static_cast<Result>(plan->status);
                return {};
            }
            auto owned = String::create(memory,
                                        plan->consumed,
                                        [&](std::span<char> destination)
                                        {
                                            text::utf8PrefixTo(
                                                destination, static_cast<std::size_t>(fromByte), read, checkpoint);
                                        });
            if (!owned)
            {
                return std::unexpected(owned.error());
            }
            const auto count = static_cast<std::uint64_t>(plan->consumed);
            auto outputPublication = utf8_prefix_detail::preparePublication(std::get<3>(args), *owned);
            if (!outputPublication)
            {
                return std::unexpected(outputPublication.error());
            }
            auto countPublication = utf8_prefix_detail::preparePublication(std::get<4>(args), count);
            if (!countPublication)
            {
                return std::unexpected(countPublication.error());
            }
            const auto output = array_algorithm_detail::pointer<true>(memory, std::get<3>(args));
            if (!output)
            {
                return std::unexpected(output.error());
            }
            const auto consumed = array_algorithm_detail::pointer<true>(memory, std::get<4>(args));
            if (!consumed)
            {
                return std::unexpected(consumed.error());
            }
            // Allocation, cancellation, publication staging and both disjoint
            // COW paths have completed. These final assignments cannot fail.
            **output = std::move(*owned);
            **consumed = count;
            outputPublication->commit();
            countPublication->commit();
            result = static_cast<Result>(plan->status);
            return {};
        });
}
} // namespace litrity::cpp_runtime
