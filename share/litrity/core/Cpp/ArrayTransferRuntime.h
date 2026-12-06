#pragma once

#include "Cpp/ArrayAlgorithmRuntime.h"
#include "Runtime/ArrayTransfer.h"

namespace litrity::cpp_runtime
{
template <runtime::LibraryOperation Operation, class Receiver, class Checkpoint, class... Arguments>
[[nodiscard]] std::expected<void, DiagnosticCode> arrayTransfer(MemoryDomain& memory,
                                                                const Receiver& receiver,
                                                                Checkpoint checkpoint,
                                                                const Arguments&... arguments) noexcept
{
    using runtime::LibraryOperation;
    static_assert(Operation == LibraryOperation::ArrayInsert || Operation == LibraryOperation::ArrayCopyWithin ||
                  Operation == LibraryOperation::ArrayCopyFrom);
    return containAllocation(
        [&]() -> std::expected<void, DiagnosticCode>
        {
            const auto inputs = std::forward_as_tuple(arguments...);
            const auto observed = array_algorithm_detail::pointer<false>(memory, receiver);
            if (!observed)
            {
                return std::unexpected(observed.error());
            }
            using Array = std::remove_cv_t<std::remove_pointer_t<typename decltype(observed)::value_type>>;
            using Access = ArrayAlgorithmAccess<Array>;
            const auto valid = Access::validate(**observed);
            if (!valid)
            {
                return valid;
            }
            if constexpr (Operation == LibraryOperation::ArrayInsert)
            {
                const auto position = std::get<0>(inputs);
                if (!runtime::arrayTransferRange((*observed)->size(), position, 0))
                {
                    return std::unexpected(DiagnosticCode::BoundsViolation);
                }
                checkpoint(1);
                const auto destination = array_algorithm_detail::pointer<true>(memory, receiver);
                if (!destination)
                {
                    return std::unexpected(destination.error());
                }
                return Access::insert(
                    **destination, memory, static_cast<std::size_t>(position), std::get<1>(inputs), checkpoint);
            }
            else
            {
                constexpr bool external = Operation == LibraryOperation::ArrayCopyFrom;
                constexpr std::size_t first = external ? 1 : 0;
                const auto destinationIndex = std::get<first>(inputs);
                const auto sourceIndex = std::get<first + 1>(inputs);
                const auto count = std::get<first + 2>(inputs);
                const auto source = [&]
                {
                    if constexpr (external)
                    {
                        return array_algorithm_detail::pointer<false>(memory, std::get<0>(inputs));
                    }
                    else
                    {
                        return observed;
                    }
                }();
                if (!source)
                {
                    return std::unexpected(source.error());
                }
                using Source = std::remove_cv_t<std::remove_pointer_t<typename decltype(source)::value_type>>;
                using SourceAccess = ArrayAlgorithmAccess<Source>;
                static_assert(std::same_as<typename Access::Element, typename SourceAccess::Element>);
                const auto sourceValid = SourceAccess::validate(**source);
                if (!sourceValid)
                {
                    return sourceValid;
                }
                if (!runtime::arrayTransferRange((*observed)->size(), destinationIndex, count) ||
                    !runtime::arrayTransferRange((*source)->size(), sourceIndex, count))
                {
                    return std::unexpected(DiagnosticCode::BoundsViolation);
                }
                if (count == 0 || (!external && destinationIndex == sourceIndex))
                {
                    return {};
                }
                checkpoint(0);
                const auto destination = array_algorithm_detail::pointer<true>(memory, receiver);
                if (!destination)
                {
                    return std::unexpected(destination.error());
                }
                const auto prepared = Access::prepare(**destination, memory);
                if (!prepared)
                {
                    return prepared;
                }
                // A projected destination may detach an ancestor. Re-resolve the
                // independent source locator only after destination preparation.
                const auto currentSource = [&]
                {
                    if constexpr (external)
                    {
                        return array_algorithm_detail::pointer<false>(memory, std::get<0>(inputs));
                    }
                    else
                    {
                        return destination;
                    }
                }();
                if (!currentSource)
                {
                    return std::unexpected(currentSource.error());
                }
                if constexpr (requires {
                                  Access::contiguous(**destination);
                                  SourceAccess::contiguous(**currentSource);
                              })
                {
                    runtime::copyContiguousArrayRange(Access::contiguous(**destination),
                                                      SourceAccess::contiguous(**currentSource),
                                                      static_cast<std::size_t>(destinationIndex),
                                                      static_cast<std::size_t>(sourceIndex),
                                                      static_cast<std::size_t>(count),
                                                      !external,
                                                      checkpoint);
                    return {};
                }
                return runtime::copyArrayRange(
                    static_cast<std::size_t>(destinationIndex),
                    static_cast<std::size_t>(sourceIndex),
                    static_cast<std::size_t>(count),
                    !external,
                    [&](std::size_t target, std::size_t from)
                    {
                        return assignValue(Access::element(**destination, target),
                                           SourceAccess::element(**currentSource, from));
                    },
                    checkpoint);
            }
        });
}
}
