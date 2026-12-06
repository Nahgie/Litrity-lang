#pragma once

#include "Cpp/ClosedNumericRuntime.h"
#include "Runtime/StandardLibrary/CppAdapter.h"
#include "Runtime/StandardLibrary/Input.h"

#include <tuple>

namespace litrity::cpp_runtime
{
template <runtime::LibraryOperation Operation, class Result, class Checkpoint, class... Arguments>
[[nodiscard]] std::expected<void, DiagnosticCode>
input(MemoryDomain& memory, Result& result, Checkpoint checkpoint, const Arguments&... arguments) noexcept
{
    using runtime::LibraryOperation;
    return containAllocation(
        [&]() -> std::expected<void, DiagnosticCode>
        {
            try
            {
                const auto args = std::forward_as_tuple(arguments...);
                if constexpr (Operation == LibraryOperation::IoStandardInput)
                {
                    checkpoint(1);
                    return result.initialize(runtime::stdlib::Input::standard());
                }
                else if constexpr (Operation == LibraryOperation::FileInput)
                {
                    const auto owner = closed_numeric_detail::pointer<false>(memory, std::get<0>(args));
                    if (!owner)
                    {
                        return std::unexpected(owner.error());
                    }
                    const auto stream = (*owner)->get();
                    if (!stream)
                    {
                        return std::unexpected(stream.error());
                    }
                    checkpoint(1);
                    return result.initialize(runtime::stdlib::Input::file(**stream));
                }
                else
                {
                    const auto prepared = closed_numeric_detail::pointer<true>(memory, std::get<0>(args));
                    if (!prepared)
                    {
                        return std::unexpected(prepared.error());
                    }
                    if constexpr (Operation == LibraryOperation::IoPushByte)
                    {
                        const auto value = (*prepared)->get();
                        if (!value)
                        {
                            return std::unexpected(value.error());
                        }
                        (**value).pushByte(std::get<1>(args), &memory, checkpoint);
                        return {};
                    }
                    else
                    {
                        constexpr auto outputIndex = Operation == LibraryOperation::IoInputReadChunk ? 2 : 1;
                        const auto output = closed_numeric_detail::pointer<true>(memory, std::get<outputIndex>(args));
                        if (!output)
                        {
                            return std::unexpected(output.error());
                        }
                        // All COW paths are ready; reacquire the owner after sibling
                        // preparation before keeping a reference through publication.
                        const auto owner = closed_numeric_detail::pointer<true>(memory, std::get<0>(args));
                        if (!owner)
                        {
                            return std::unexpected(owner.error());
                        }
                        const auto value = (*owner)->get();
                        if (!value)
                        {
                            return std::unexpected(value.error());
                        }
                        auto& source = **value;
                        runtime::stdlib::Input::ReadTransaction publication(source);
                        const auto publish = [&](auto&& outputValue) -> std::expected<void, DiagnosticCode>
                        {
                            const auto stored = system_detail::store(
                                memory, std::get<outputIndex>(args), std::forward<decltype(outputValue)>(outputValue));
                            if (!stored)
                            {
                                return std::unexpected(stored.error());
                            }
                            result = *stored;
                            publication.commit();
                            return {};
                        };
                        if constexpr (Operation == LibraryOperation::IoInputReadByte)
                        {
                            std::uint8_t byte = 0;
                            if (source.tryReadByte(byte, checkpoint))
                            {
                                return publish(byte);
                            }
                        }
                        else if constexpr (Operation == LibraryOperation::IoInputReadChar)
                        {
                            std::uint32_t scalar = 0;
                            if (source.tryReadChar(scalar, checkpoint))
                            {
                                return publish(scalar);
                            }
                        }
                        else if constexpr (Operation == LibraryOperation::IoInputReadLine ||
                                           Operation == LibraryOperation::IoInputReadToken)
                        {
                            std::pmr::string text(&memory);
                            const bool success = [&]
                            {
                                if constexpr (Operation == LibraryOperation::IoInputReadLine)
                                {
                                    return source.tryReadLine(text, checkpoint);
                                }
                                else
                                {
                                    return source.tryReadToken(text, checkpoint);
                                }
                            }();
                            if (success)
                            {
                                auto owned = String::adopt(memory, std::move(text));
                                if (!owned)
                                {
                                    return std::unexpected(owned.error());
                                }
                                return publish(std::move(*owned));
                            }
                        }
                        else
                        {
                            static_assert(Operation == LibraryOperation::IoInputReadChunk);
                            std::pmr::vector<std::uint8_t> bytes(&memory);
                            if (source.tryReadChunk(std::get<1>(args), bytes, checkpoint))
                            {
                                auto owned = DynamicArray<std::uint8_t>::create(
                                    memory,
                                    bytes.size(),
                                    [&](auto& elements) noexcept -> std::expected<void, DiagnosticCode>
                                    {
                                        return containAllocation(
                                            [&]() -> std::expected<void, DiagnosticCode>
                                            {
                                                for (std::size_t offset = 0; offset < bytes.size();)
                                                {
                                                    const auto count =
                                                        std::min<std::size_t>(bytes.size() - offset, 4096);
                                                    checkpoint(static_cast<std::uint64_t>(count));
                                                    for (std::size_t index = 0; index < count; ++index)
                                                    {
                                                        elements.emplace_back(std::uint8_t{bytes[offset + index]});
                                                    }
                                                    offset += count;
                                                }
                                                return {};
                                            });
                                    });
                                if (!owned)
                                {
                                    return std::unexpected(owned.error());
                                }
                                return publish(std::move(*owned));
                            }
                        }
                        result = false;
                        publication.commit();
                        return {};
                    }
                }
            }
            catch (runtime::stdlib::FileStreamArgumentError)
            {
                return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
            }
        });
}
}
