#pragma once

#include "Cpp/ReferencePublication.h"
#include "Runtime/LibraryOperation.h"
#include "Runtime/StandardLibrary/CppAdapter.h"
#include "Runtime/StandardLibrary/Scan.h"

#include <tuple>

namespace litrity::cpp_runtime
{
namespace scan_detail
{
template <class Reference> [[nodiscard]] auto read(const Reference& reference) noexcept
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

template <class Reference>
[[nodiscard]] std::expected<void, DiagnosticCode> prepareWrite(MemoryDomain& memory,
                                                               const Reference& reference) noexcept
{
    if constexpr (std::is_pointer_v<Reference>)
    {
        static_assert(!std::is_const_v<std::remove_pointer_t<Reference>>);
        return reference ? std::expected<void, DiagnosticCode>{}
                         : std::unexpected(DiagnosticCode::InvalidReferenceAccess);
    }
    else
    {
        const auto prepared = reference.writePointer(memory);
        return prepared ? std::expected<void, DiagnosticCode>{} : std::unexpected(prepared.error());
    }
}

template <class Reference, class Value>
[[nodiscard]] std::expected<ReferencePublicationStage, DiagnosticCode> preparePublic(const Reference& reference,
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

template <class Reference> [[nodiscard]] auto preparedPointer(const Reference& reference) noexcept
{
    const auto pointer = read(reference);
    using Value = std::remove_const_t<std::remove_pointer_t<typename decltype(pointer)::value_type>>;
    // Called only after mutable prepareWrite succeeded for every destination.
    // Reacquire without further COW so another path cannot invalidate this leaf.
    return pointer ? std::expected<Value*, DiagnosticCode>{const_cast<Value*>(*pointer)}
                   : std::expected<Value*, DiagnosticCode>{std::unexpected(pointer.error())};
}

template <class Position>
[[nodiscard]] std::expected<void, DiagnosticCode>
commitPosition(MemoryDomain& memory, const Position& position, std::uint64_t next) noexcept
{
    auto publication = preparePublic(position, next);
    if (!publication)
    {
        return std::unexpected(publication.error());
    }
    const auto prepared = prepareWrite(memory, position);
    if (!prepared)
    {
        return prepared;
    }
    const auto target = preparedPointer(position);
    if (!target)
    {
        return std::unexpected(target.error());
    }
    **target = next;
    publication->commit();
    return {};
}

template <class Position, class Output, class Value>
[[nodiscard]] std::expected<void, DiagnosticCode> commitPair(
    MemoryDomain& memory, const Position& position, std::uint64_t next, const Output& output, Value&& value) noexcept
{
    auto outputPublication = preparePublic(output, value);
    if (!outputPublication)
    {
        return std::unexpected(outputPublication.error());
    }
    auto positionPublication = preparePublic(position, next);
    if (!positionPublication)
    {
        return std::unexpected(positionPublication.error());
    }
    const auto preparedPosition = prepareWrite(memory, position);
    if (!preparedPosition)
    {
        return preparedPosition;
    }
    const auto preparedOutput = prepareWrite(memory, output);
    if (!preparedOutput)
    {
        return preparedOutput;
    }
    const auto targetPosition = preparedPointer(position);
    if (!targetPosition)
    {
        return std::unexpected(targetPosition.error());
    }
    const auto targetOutput = preparedPointer(output);
    if (!targetOutput)
    {
        return std::unexpected(targetOutput.error());
    }
    static_assert(std::is_nothrow_assignable_v<decltype(**targetOutput), Value&&>);
    **targetOutput = std::forward<Value>(value);
    **targetPosition = next;
    outputPublication->commit();
    positionPublication->commit();
    return {};
}
}

template <runtime::LibraryOperation Operation, class Scalar, class Result, class Checkpoint, class... Arguments>
[[nodiscard]] std::expected<void, DiagnosticCode>
scan(MemoryDomain& memory, Result& result, Checkpoint checkpoint, const Arguments&... arguments) noexcept
{
    using runtime::LibraryOperation;
    namespace kernel = runtime::stdlib;
    return containAllocation(
        [&]() -> std::expected<void, DiagnosticCode>
        {
            const auto args = std::forward_as_tuple(arguments...);
            const auto input = std::get<0>(args).view();
            const auto& position = std::get<1>(args);
            const auto source = scan_detail::read(position);
            if (!source)
            {
                return std::unexpected(source.error());
            }
            const std::uint64_t current = **source;
            const auto failed = [&](kernel::ParseError error) -> std::expected<void, DiagnosticCode>
            {
                const auto status = system_detail::parseFailure(error);
                if (!status)
                {
                    return std::unexpected(status.error());
                }
                if constexpr (Operation != LibraryOperation::ScanSkipSpace)
                {
                    result = false;
                }
                return {};
            };
            if constexpr (Operation == LibraryOperation::ScanSkipSpace || Operation == LibraryOperation::ScanTryLiteral)
            {
                const auto next = [&]
                {
                    if constexpr (Operation == LibraryOperation::ScanSkipSpace)
                    {
                        return kernel::scanSkipSpace(input, current, checkpoint);
                    }
                    else
                    {
                        return kernel::scanLiteral(input, current, std::get<2>(args).view(), checkpoint);
                    }
                }();
                if (!next)
                {
                    return failed(next.error());
                }
                checkpoint(0);
                const auto stored = *next == current ? std::expected<void, DiagnosticCode>{}
                                                     : scan_detail::commitPosition(memory, position, *next);
                if (!stored)
                {
                    return stored;
                }
                if constexpr (Operation != LibraryOperation::ScanSkipSpace)
                {
                    result = true;
                }
            }
            else if constexpr (Operation == LibraryOperation::ScanTrySet)
            {
                const auto next = kernel::scanSet(input,
                                                  current,
                                                  std::get<2>(args).view(),
                                                  std::get<3>(args),
                                                  std::get<4>(args),
                                                  &memory,
                                                  checkpoint);
                if (!next)
                {
                    return failed(next.error());
                }
                auto owned = String::create(
                    memory,
                    static_cast<std::size_t>(*next - current),
                    [&](std::span<char> target)
                    {
                        kernel::text_detail::copy(
                            target, input.substr(static_cast<std::size_t>(current), target.size()), checkpoint);
                    });
                if (!owned)
                {
                    return std::unexpected(owned.error());
                }
                checkpoint(0);
                const auto stored =
                    scan_detail::commitPair(memory, position, *next, std::get<5>(args), std::move(*owned));
                if (!stored)
                {
                    return stored;
                }
                result = true;
            }
            else
            {
                const auto parsed = [&]
                {
                    if constexpr (Operation == LibraryOperation::ScanTryInteger)
                    {
                        return kernel::scanInteger<Scalar>(input, current, std::get<2>(args), checkpoint);
                    }
                    else
                    {
                        static_assert(Operation == LibraryOperation::ScanTryNumber);
                        return kernel::scanNumber<Scalar>(input, current, checkpoint);
                    }
                }();
                if (!parsed)
                {
                    return failed(parsed.error());
                }
                constexpr std::size_t output = Operation == LibraryOperation::ScanTryInteger ? 3 : 2;
                checkpoint(0);
                const auto stored =
                    scan_detail::commitPair(memory, position, parsed->position, std::get<output>(args), parsed->value);
                if (!stored)
                {
                    return stored;
                }
                result = true;
            }
            return {};
        });
}
}
