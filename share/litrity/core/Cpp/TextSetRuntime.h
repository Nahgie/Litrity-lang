#pragma once

#include "Runtime/LibraryOperation.h"
#include "Runtime/StandardLibrary/CppAdapter.h"
#include "Runtime/StandardLibrary/TextSet.h"

#include <tuple>

namespace litrity::cpp_runtime
{
template <runtime::LibraryOperation Operation, class Result, class Checkpoint, class... Arguments>
[[nodiscard]] std::expected<void, DiagnosticCode>
textSet(MemoryDomain& memory, Result& result, Checkpoint checkpoint, const Arguments&... arguments) noexcept
{
    using runtime::LibraryOperation;
    namespace text = runtime::stdlib;
    return containAllocation(
        [&]() -> std::expected<void, DiagnosticCode>
        {
            const auto args = std::forward_as_tuple(arguments...);
            const auto input = std::get<0>(args).view();
            const auto characters = std::get<1>(args).view();
            if constexpr (Operation == LibraryOperation::TextFindAnyByte ||
                          Operation == LibraryOperation::TextFindAnyCodepoint)
            {
                std::uint64_t offset = 0;
                const bool found = [&]
                {
                    if constexpr (Operation == LibraryOperation::TextFindAnyByte)
                    {
                        return text::tryFindAnyByte(input, characters, offset, checkpoint);
                    }
                    else
                    {
                        return text::tryFindAnyCodepoint(input, characters, offset, &memory, checkpoint);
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
            else if constexpr (Operation == LibraryOperation::TextSplitAny)
            {
                const auto create = [&](std::size_t count, const auto& fill) -> std::expected<void, DiagnosticCode>
                {
                    auto owned = Result::create(memory, count, fill);
                    if (!owned)
                    {
                        return std::unexpected(owned.error());
                    }
                    result = std::move(*owned);
                    return {};
                };
                if (input.empty() || characters.empty())
                {
                    return create(input.empty() ? 0 : 1,
                                  [&](auto& elements) noexcept -> std::expected<void, DiagnosticCode>
                                  {
                                      if (!input.empty())
                                      {
                                          auto value = std::get<0>(args).cloneTo(memory);
                                          if (!value)
                                          {
                                              return std::unexpected(value.error());
                                          }
                                          elements.emplace_back(std::move(*value));
                                      }
                                      return {};
                                  });
                }
                text::text_set_detail::ScalarSet set(characters, &memory, checkpoint);
                std::size_t count = 0;
                text::text_set_detail::forEachToken(
                    input,
                    set,
                    [&](std::size_t, std::size_t)
                    {
                        ++count;
                    },
                    checkpoint);
                return create(count,
                              [&](auto& elements) noexcept -> std::expected<void, DiagnosticCode>
                              {
                                  return containAllocation(
                                      [&]() -> std::expected<void, DiagnosticCode>
                                      {
                                          std::expected<void, DiagnosticCode> status;
                                          text::text_set_detail::forEachToken(
                                              input,
                                              set,
                                              [&](std::size_t start, std::size_t size)
                                              {
                                                  auto value = start == 0 && size == input.size()
                                                                   ? std::get<0>(args).cloneTo(memory)
                                                                   : String::create(memory,
                                                                                    size,
                                                                                    [&](std::span<char> destination)
                                                                                    {
                                                                                        text::text_detail::copy(
                                                                                            destination,
                                                                                            input.substr(start, size),
                                                                                            checkpoint);
                                                                                    });
                                                  if (!value)
                                                  {
                                                      status = std::unexpected(value.error());
                                                      return false;
                                                  }
                                                  elements.emplace_back(std::move(*value));
                                                  return true;
                                              },
                                              checkpoint);
                                          return status;
                                      });
                              });
            }
            else if constexpr (Operation == LibraryOperation::TextSpanBytes)
            {
                result = text::spanBytes(input, characters, checkpoint);
            }
            else if constexpr (Operation == LibraryOperation::TextSpanNotBytes)
            {
                result = text::spanNotBytes(input, characters, checkpoint);
            }
            else if constexpr (Operation == LibraryOperation::TextSpanCodepoints)
            {
                result = text::spanCodepoints(input, characters, &memory, checkpoint);
            }
            else
            {
                static_assert(Operation == LibraryOperation::TextSpanNotCodepoints);
                result = text::spanNotCodepoints(input, characters, &memory, checkpoint);
            }
            return {};
        });
}
}
