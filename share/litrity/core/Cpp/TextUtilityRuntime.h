#pragma once

#include "Cpp/ArrayAlgorithmRuntime.h"
#include "Cpp/LibraryWork.h"
#include "Runtime/LibraryOperation.h"
#include "Runtime/StandardLibrary/CppAdapter.h"
#include "Runtime/StandardLibrary/Text.h"

#include <tuple>

namespace litrity::cpp_runtime
{
template <bool Metered, class State> auto textCheckpoint(State& state) noexcept
{
    if constexpr (!Metered && !requires { state.job; })
    {
        return runtime::stdlib::UnmeteredWork{};
    }
    else
    {
        return [&state](std::uint64_t amount)
        {
            libraryCheckpoint<Metered>(state, amount);
        };
    }
}

namespace text_utility_detail
{
template <class Checkpoint>
[[nodiscard]] std::expected<String, DiagnosticCode> repeatSeparatedAllocated(MemoryDomain& memory,
                                                                             std::string_view input,
                                                                             std::uint64_t count,
                                                                             std::string_view separator,
                                                                             Checkpoint checkpoint) noexcept
{
    // Checked size computation may throw; String::create independently contains
    // allocation and bounded fill failures before exposing any result.
    return containAllocation(
        [&]() -> std::expected<String, DiagnosticCode>
        {
            return String::create(memory,
                                  runtime::stdlib::repeatedSeparatedTextSize(input.size(), count, separator.size()),
                                  [&](std::span<char> destination)
                                  {
                                      runtime::stdlib::repeatSeparatedTextTo(destination, input, separator, checkpoint);
                                  });
        });
}

template <class Checkpoint>
[[nodiscard]] std::expected<String, DiagnosticCode> repeatSeparated(MemoryDomain& memory,
                                                                    const String& source,
                                                                    std::uint64_t count,
                                                                    const String& separator,
                                                                    Checkpoint checkpoint) noexcept
{
    if (count == 0)
    {
        return String{};
    }
    const String* shared = nullptr;
    if (count == 1 && source.ownsStorage(memory))
    {
        shared = &source;
    }
    else
    {
        const auto input = source.view();
        const auto separatorView = separator.view();
        if (input.empty())
        {
            if (separatorView.empty())
            {
                return String{};
            }
            if (count == 2 && separator.ownsStorage(memory))
            {
                shared = &separator;
            }
        }
        if (shared == nullptr)
        {
            // A foreign domain must not be retained. Its copy uses the same
            // bounded checkpoint path as other non-shared output.
            return repeatSeparatedAllocated(memory, input, count, separatorView, checkpoint);
        }
    }
    return shared->clone();
}
} // namespace text_utility_detail

template <runtime::LibraryOperation Operation, class Result, class Checkpoint, class... Arguments>
[[nodiscard]] std::expected<void, DiagnosticCode>
textUtility(MemoryDomain& memory, Result& result, Checkpoint checkpoint, const Arguments&... arguments) noexcept
{
    using runtime::LibraryOperation;
    namespace text = runtime::stdlib;
    if constexpr (Operation == LibraryOperation::TextRepeatSeparated)
    {
        auto owned = text_utility_detail::repeatSeparated(memory, arguments..., checkpoint);
        if (!owned)
        {
            return std::unexpected(owned.error());
        }
        result = std::move(*owned);
        return {};
    }
    else
    {
        return containAllocation(
            [&]() -> std::expected<void, DiagnosticCode>
            {
                const auto args = std::forward_as_tuple(arguments...);
                if constexpr (Operation == LibraryOperation::TextTryByteOffset ||
                              Operation == LibraryOperation::TextTryCodepointOffset)
                {
                    std::uint64_t offset = 0;
                    const auto found = [&]
                    {
                        if constexpr (Operation == LibraryOperation::TextTryByteOffset)
                        {
                            return text::tryByteOffset(std::get<0>(args).view(), std::get<1>(args), offset, checkpoint);
                        }
                        else
                        {
                            return text::tryCodepointOffset(
                                std::get<0>(args).view(), std::get<1>(args), offset, checkpoint);
                        }
                    }();
                    if (!found)
                    {
                        result = false;
                        return {};
                    }
                    const auto stored = system_detail::store(memory, std::get<2>(args), offset);
                    if (!stored)
                    {
                        return std::unexpected(stored.error());
                    }
                    result = *stored;
                    return {};
                }
                else if constexpr (Operation == LibraryOperation::TextRepeat ||
                                   Operation == LibraryOperation::TextReverseCodepoints)
                {
                    const auto& source = std::get<0>(args);
                    const auto input = source.view();
                    const auto bytes = [&]
                    {
                        if constexpr (Operation == LibraryOperation::TextRepeat)
                        {
                            return text::repeatedTextSize(input.size(), std::get<1>(args));
                        }
                        else
                        {
                            return input.size();
                        }
                    }();
                    const bool unchanged = [&]
                    {
                        if constexpr (Operation == LibraryOperation::TextRepeat)
                        {
                            return input.empty() || std::get<1>(args) == 1;
                        }
                        else
                        {
                            return input.size() <= 1;
                        }
                    }();
                    auto owned = [&]
                    {
                        if (unchanged && source.ownsStorage(memory))
                        {
                            return source.clone();
                        }
                        if constexpr (Operation == LibraryOperation::TextRepeat)
                        {
                            return String::createReusingBuffer(memory,
                                                               bytes,
                                                               [&](std::span<char> destination)
                                                               {
                                                                   text::repeatTextTo(
                                                                       destination, source.view(), checkpoint);
                                                               });
                        }
                        else
                        {
                            return String::create(memory,
                                                  bytes,
                                                  [&](std::span<char> destination)
                                                  {
                                                      text::reverseCodepointsTo(destination, input, checkpoint);
                                                  });
                        }
                    }();
                    if (!owned)
                    {
                        return std::unexpected(owned.error());
                    }
                    result = std::move(*owned);
                    return {};
                }
                else if constexpr (Operation == LibraryOperation::TextEncodeUtf8)
                {
                    const auto input = std::get<0>(args).view();
                    auto owned = Result::create(
                        memory,
                        input.size(),
                        [&](auto& elements) noexcept -> std::expected<void, DiagnosticCode>
                        {
                            return containAllocation(
                                [&]() -> std::expected<void, DiagnosticCode>
                                {
                                    for (std::size_t start = 0; start < input.size();)
                                    {
                                        const auto count =
                                            std::min(text::text_detail::kWorkChunk, input.size() - start);
                                        checkpoint(static_cast<std::uint64_t>(count));
                                        for (std::size_t index = start; index < start + count; ++index)
                                        {
                                            elements.emplace_back(static_cast<std::uint8_t>(input[index]));
                                        }
                                        start += count;
                                    }
                                    return {};
                                });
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
                    const auto count = (*input)->size();
                    // A live const borrow prevents mutation; these internal loop indices
                    // remain below the once-observed extent throughout both passes.
                    if constexpr (Operation == LibraryOperation::TextJoin)
                    {
                        if (count == 1 && Access::element(**input, 0).ownsStorage(memory))
                        {
                            auto owned = Access::element(**input, 0).clone();
                            if (!owned)
                            {
                                return std::unexpected(owned.error());
                            }
                            result = std::move(*owned);
                            return {};
                        }
                        const auto read = [&](std::size_t index)
                        {
                            return Access::element(**input, index).view();
                        };
                        const auto separator = std::get<1>(args).view();
                        const auto bytes = text::joinedTextSize(count, read, separator, checkpoint);
                        auto owned =
                            String::create(memory,
                                           bytes,
                                           [&](std::span<char> destination)
                                           {
                                               text::joinTextTo(destination, count, read, separator, checkpoint);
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
                        static_assert(Operation == LibraryOperation::TextTryDecodeUtf8);
                        const auto read = [&](std::size_t index)
                        {
                            return Access::element(**input, index);
                        };
                        if (!text::validUtf8Bytes(count, read, checkpoint))
                        {
                            result = false;
                            return {};
                        }
                        auto owned = String::create(memory,
                                                    count,
                                                    [&](std::span<char> destination)
                                                    {
                                                        text::decodeUtf8BytesTo(destination, read, checkpoint);
                                                    });
                        if (!owned)
                        {
                            return std::unexpected(owned.error());
                        }
                        const auto stored = system_detail::store(memory, std::get<1>(args), std::move(*owned));
                        if (!stored)
                        {
                            return std::unexpected(stored.error());
                        }
                        result = *stored;
                        return {};
                    }
                }
            });
    }
}
} // namespace litrity::cpp_runtime
