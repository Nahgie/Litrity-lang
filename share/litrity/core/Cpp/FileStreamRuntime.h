#pragma once

#include "Cpp/ClosedNumericRuntime.h"
#include "Cpp/ClosedTextRuntime.h"

namespace litrity::cpp_runtime
{
template <runtime::LibraryOperation Operation, class Result, class Checkpoint, class... Arguments>
[[nodiscard]] std::expected<void, DiagnosticCode>
fileStream(MemoryDomain& memory, Result& result, Checkpoint checkpoint, const Arguments&... arguments) noexcept
{
    using runtime::LibraryOperation;
    return containAllocation(
        [&]() -> std::expected<void, DiagnosticCode>
        {
            try
            {
                const auto args = std::forward_as_tuple(arguments...);
                const auto status =
                    [&](std::expected<bool, DiagnosticCode> value) -> std::expected<void, DiagnosticCode>
                {
                    if (!value)
                    {
                        return std::unexpected(value.error());
                    }
                    if constexpr (std::same_as<Result, bool>)
                    {
                        result = *value;
                    }
                    return {};
                };
                if constexpr (Operation == LibraryOperation::FileRemove)
                {
                    return status(runtime::stdlib::tryRemove(std::get<0>(args).view(), checkpoint));
                }
                else if constexpr (Operation == LibraryOperation::FileRename)
                {
                    return status(
                        runtime::stdlib::tryRename(std::get<0>(args).view(), std::get<1>(args).view(), checkpoint));
                }
                else if constexpr (Operation == LibraryOperation::FileClosedStream)
                {
                    return result.initialize(runtime::stdlib::FileStream{});
                }
                else if constexpr (Operation == LibraryOperation::FileStreamTemporary)
                {
                    runtime::stdlib::FileStream stream;
                    if (!runtime::stdlib::FileStream::tryTemporary(stream, checkpoint))
                    {
                        return status(false);
                    }
                    return status(closed_text_detail::publish(memory, std::get<0>(args), std::move(stream)));
                }
                else if constexpr (Operation == LibraryOperation::FileStreamOpen ||
                                   Operation == LibraryOperation::FileCreateNew)
                {
                    runtime::stdlib::FileStream stream;
                    const bool opened = [&]
                    {
                        if constexpr (Operation == LibraryOperation::FileCreateNew)
                        {
                            return runtime::stdlib::FileStream::tryCreateNew(
                                std::get<0>(args).view(), stream, checkpoint);
                        }
                        else
                        {
                            return runtime::stdlib::FileStream::tryOpen(
                                std::get<0>(args).view(),
                                static_cast<runtime::stdlib::FileOpenMode>(std::get<1>(args)),
                                stream,
                                checkpoint);
                        }
                    }();
                    if (!opened)
                    {
                        return status(false);
                    }
                    return status(closed_text_detail::publish(
                        memory, std::get<sizeof...(Arguments) - 1>(args), std::move(stream)));
                }
                else
                {
                    constexpr bool mutating = Operation != LibraryOperation::FileStreamIsOpen &&
                                              Operation != LibraryOperation::FileStreamLastReadStatus &&
                                              Operation != LibraryOperation::FileStreamTell &&
                                              Operation != LibraryOperation::FileStreamSize;
                    const auto owner = closed_numeric_detail::pointer<mutating>(memory, std::get<0>(args));
                    if (!owner)
                    {
                        return std::unexpected(owner.error());
                    }
                    const auto value = (*owner)->get();
                    if (!value)
                    {
                        return std::unexpected(value.error());
                    }
                    auto& stream = **value;
                    if constexpr (Operation == LibraryOperation::FileStreamIsOpen)
                    {
                        return status(stream.isOpen());
                    }
                    else if constexpr (Operation == LibraryOperation::FileStreamLastReadStatus)
                    {
                        result = static_cast<Result>(stream.lastReadStatus());
                        return {};
                    }
                    else if constexpr (Operation == LibraryOperation::FileStreamTell ||
                                       Operation == LibraryOperation::FileStreamSize)
                    {
                        std::uint64_t position = 0;
                        const bool success = [&]
                        {
                            if constexpr (Operation == LibraryOperation::FileStreamTell)
                            {
                                return stream.tryTell(position);
                            }
                            else
                            {
                                return stream.trySize(position, checkpoint);
                            }
                        }();
                        if (!success)
                        {
                            return status(false);
                        }
                        return status(system_detail::store(memory, std::get<1>(args), std::move(position)));
                    }
                    else if constexpr (Operation == LibraryOperation::FileStreamSeek)
                    {
                        return status(stream.trySeek(std::get<1>(args), checkpoint));
                    }
                    else if constexpr (Operation == LibraryOperation::FileStreamSeekRelative)
                    {
                        return status(stream.trySeekRelative(std::get<1>(args), checkpoint));
                    }
                    else if constexpr (Operation == LibraryOperation::FileStreamSeekEnd)
                    {
                        return status(stream.trySeekEnd(std::get<1>(args), checkpoint));
                    }
                    else if constexpr (Operation == LibraryOperation::FileStreamWriteText)
                    {
                        return status(stream.tryWriteText(std::get<1>(args).view(), checkpoint));
                    }
                    else if constexpr (Operation == LibraryOperation::FileStreamReadLine ||
                                       Operation == LibraryOperation::FileStreamReadToken)
                    {
                        runtime::stdlib::FileStream::ReadTransaction publication(stream);
                        std::pmr::string text(&memory);
                        const bool success = [&]
                        {
                            if constexpr (Operation == LibraryOperation::FileStreamReadLine)
                            {
                                return stream.tryReadLine(text, checkpoint);
                            }
                            else
                            {
                                return stream.tryReadToken(text, checkpoint);
                            }
                        }();
                        if (!success)
                        {
                            publication.commit();
                            return status(false);
                        }
                        auto owned = String::adopt(memory, std::move(text));
                        if (!owned)
                        {
                            return std::unexpected(owned.error());
                        }
                        const auto stored = system_detail::store(memory, std::get<1>(args), std::move(*owned));
                        if (stored && *stored)
                        {
                            publication.commit();
                        }
                        return status(stored);
                    }
                    else if constexpr (Operation == LibraryOperation::FileStreamReadChar)
                    {
                        runtime::stdlib::FileStream::ReadTransaction publication(stream);
                        std::uint32_t scalar = 0;
                        if (!stream.tryReadChar(scalar, checkpoint))
                        {
                            publication.commit();
                            return status(false);
                        }
                        const auto stored = system_detail::store(memory, std::get<1>(args), std::move(scalar));
                        if (stored && *stored)
                        {
                            publication.commit();
                        }
                        return status(stored);
                    }
                    else if constexpr (Operation == LibraryOperation::FileStreamFlush)
                    {
                        return status(stream.tryFlush(checkpoint));
                    }
                    else if constexpr (Operation == LibraryOperation::FileStreamClose)
                    {
                        return status(stream.tryClose(checkpoint));
                    }
                    else if constexpr (Operation == LibraryOperation::FileStreamWrite)
                    {
                        const auto input = closed_numeric_detail::pointer<false>(memory, std::get<1>(args));
                        if (!input)
                        {
                            return std::unexpected(input.error());
                        }
                        return status(stream.tryWriteElements((*input)->size(),
                                                              [&](std::size_t index)
                                                              {
                                                                  return **(*input)->element(index);
                                                              },
                                                              checkpoint));
                    }
                    else
                    {
                        static_assert(Operation == LibraryOperation::FileStreamRead);
                        runtime::stdlib::FileStream::ReadTransaction publication(stream);
                        std::pmr::vector<std::uint8_t> bytes(&memory);
                        if (!stream.tryReadBytes(std::get<1>(args), bytes, checkpoint))
                        {
                            publication.commit();
                            return status(false);
                        }
                        checkpoint(static_cast<std::uint64_t>(bytes.size()));
                        auto owned = DynamicArray<std::uint8_t>::create(
                            memory,
                            bytes.size(),
                            [&](auto& elements) noexcept -> std::expected<void, DiagnosticCode>
                            {
                                for (const auto byte : bytes)
                                {
                                    elements.emplace_back(std::uint8_t{byte});
                                }
                                return {};
                            });
                        if (!owned)
                        {
                            return std::unexpected(owned.error());
                        }
                        const auto stored = system_detail::store(memory, std::get<2>(args), std::move(*owned));
                        if (stored && *stored)
                        {
                            publication.commit();
                        }
                        return status(stored);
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
