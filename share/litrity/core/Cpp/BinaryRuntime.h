#pragma once

#include "Cpp/ClosedNumericRuntime.h"
#include "Runtime/StandardLibrary/Binary.h"

namespace litrity::cpp_runtime
{
template <runtime::LibraryOperation Operation, class Result, class Checkpoint, class... Arguments>
[[nodiscard]] std::expected<void, DiagnosticCode>
binary(MemoryDomain& memory, Result& result, Checkpoint checkpoint, const Arguments&... arguments) noexcept
{
    using namespace runtime::stdlib;
    constexpr auto action = binaryAction(Operation);
    static_assert(action != BinaryAction::Invalid);
    using Scalar = BinaryScalar<binaryTypeIndex(Operation)>;
    return containAllocation(
        [&]() -> std::expected<void, DiagnosticCode>
        {
            const auto args = std::forward_as_tuple(arguments...);
            const auto source = closed_numeric_detail::pointer<false>(memory, std::get<0>(args));
            if (!source)
            {
                return std::unexpected(source.error());
            }
            const auto size = (*source)->size();
            const auto bigEndian = binaryBigEndian(std::get<2>(args));
            if (!bigEndian.has_value())
            {
                return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
            }
            if constexpr (action == BinaryAction::Read)
            {
                const auto offset = std::get<1>(args);
                if (!binaryRange<Scalar>(size, offset))
                {
                    result = false;
                    return {};
                }
                checkpoint(sizeof(Scalar));
                Scalar value{};
                using Array = std::remove_cv_t<std::remove_pointer_t<typename decltype(source)::value_type>>;
                static_cast<void>(readBinary<Scalar>(
                    size,
                    [&](std::size_t index)
                    {
                        return ArrayAlgorithmAccess<Array>::element(**source, index);
                    },
                    offset,
                    *bigEndian,
                    value));
                const auto destination = closed_numeric_detail::pointer<true>(memory, std::get<3>(args));
                if (!destination)
                {
                    return std::unexpected(destination.error());
                }
                **destination = value;
                result = true;
                return {};
            }
            else
            {
                const auto scalar = static_cast<Scalar>(std::get<action == BinaryAction::Append ? 1 : 3>(args));
                std::uint64_t offset = size;
                if constexpr (action == BinaryAction::Write)
                {
                    offset = std::get<1>(args);
                    if (!binaryRange<Scalar>(size, offset))
                    {
                        result = false;
                        return {};
                    }
                }
                checkpoint(sizeof(Scalar));
                const auto destination = closed_numeric_detail::pointer<true>(memory, std::get<0>(args));
                if (!destination)
                {
                    return std::unexpected(destination.error());
                }
                using Array = std::remove_cv_t<std::remove_pointer_t<typename decltype(destination)::value_type>>;
                if constexpr (action == BinaryAction::Append)
                {
                    const auto elements =
                        ArrayAlgorithmAccess<Array>::prepareAppend(**destination, memory, sizeof(Scalar));
                    if (!elements)
                    {
                        return std::unexpected(elements.error());
                    }
                    emitBinary(scalar,
                               *bigEndian,
                               [&](std::size_t, std::uint8_t byte)
                               {
                                   (*elements)->emplace_back(std::uint8_t{byte});
                               });
                    result = static_cast<std::uint64_t>((*destination)->size());
                }
                else
                {
                    const auto prepared = ArrayAlgorithmAccess<Array>::prepare(**destination, memory);
                    if (!prepared)
                    {
                        return prepared;
                    }
                    static_cast<void>(writeBinary<Scalar>((*destination)->size(),
                                                          [&](std::size_t index, std::uint8_t byte)
                                                          {
                                                              ArrayAlgorithmAccess<Array>::element(**destination,
                                                                                                   index) = byte;
                                                          },
                                                          offset,
                                                          *bigEndian,
                                                          scalar));
                    result = true;
                }
                return {};
            }
        });
}
}
