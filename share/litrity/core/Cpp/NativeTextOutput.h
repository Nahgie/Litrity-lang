#pragma once

#include "Cpp/HostStringOutput.h"
#include "Interop/TextCodecDetail.h"

namespace litrity::cpp_runtime
{

// Private original-header return staging. The generated adapter keeps its host
// admission active through copying and exact typed release, then publishes once.
class NativeTextOutput
{
public:
    NativeTextOutput(MemoryDomain& memory, HostExecution& execution) noexcept
        : memory_(memory)
        , execution_(execution)
    {
    }

    NativeTextOutput(const NativeTextOutput&) = delete;
    NativeTextOutput& operator=(const NativeTextOutput&) = delete;

    template <std::uint32_t Maximum, bool Counted, typename Character, typename Count = std::size_t>
    [[nodiscard]] HostResult<void> copy(const Character* value, Count count = 0) noexcept
    {
        static_assert(Maximum != 0 && Maximum <= 16777216);
        static_assert(std::same_as<Character, char> || std::same_as<Character, char16_t>);
        static_assert(std::integral<Count> && !std::same_as<Count, bool>);
        if (finished_ || !memory_.valid())
        {
            return internalFailure();
        }
        const auto result =
            prepareHostString(memory_,
                              execution_,
                              value_,
                              [&]() noexcept -> std::expected<String, DiagnosticCode>
                              {
                                  if (!value)
                                  {
                                      return std::unexpected(DiagnosticCode::ApiInvalidArgument);
                                  }
                                  std::size_t units = 0;
                                  if constexpr (Counted)
                                  {
                                      // Reject signed negatives and oversized extents before any
                                      // provider access, without unsigned truncation or saturation.
                                      if (!std::in_range<std::size_t>(count) || std::cmp_greater(count, Maximum))
                                      {
                                          return std::unexpected(DiagnosticCode::ApiInvalidArgument);
                                      }
                                      units = static_cast<std::size_t>(count);
                                  }
                                  else
                                  {
                                      for (; units < Maximum && value[units] != Character{}; ++units)
                                      {
                                      }
                                      if (units == Maximum)
                                      {
                                          return std::unexpected(DiagnosticCode::ApiInvalidArgument);
                                      }
                                  }
                                  if constexpr (std::same_as<Character, char>)
                                  {
                                      const std::string_view text(value, units);
                                      if (!unicode::isValidUtf8(text))
                                      {
                                          return std::unexpected(DiagnosticCode::ApiInvalidArgument);
                                      }
                                      return String::copy(memory_, text);
                                  }
                                  else
                                  {
                                      return copyUtf16(value, units);
                                  }
                              });
        written_ = result.has_value();
        return result;
    }

    [[nodiscard]] HostResult<void> finish(const HostResult<void>& callback, String& destination) noexcept
    {
        if (finished_ || execution_.hostCallbackActive() || execution_.poisoned() || !memory_.valid())
        {
            return internalFailure();
        }
        finished_ = true;
        if (!callback)
        {
            return std::unexpected(callback.error());
        }
        if (!written_)
        {
            return internalFailure();
        }
        destination = std::move(value_);
        return memory_.valid() ? HostResult<void>{} : internalFailure();
    }

private:
    // Unlike a registered callback slot, this object never crosses the original
    // header's scalar/pointer interface. Generated synchronous code owns every
    // use on this thread; no argument table or repeated thread-ID lookup is needed.
    MemoryDomain& memory_;
    HostExecution& execution_;
    String value_;
    bool written_ = false;
    bool finished_ = false;

    // UTF-16 conversion and allocation do not depend on the declared bound or
    // count type. Share this fill body; UTF-8 already delegates to String::copy.
    [[nodiscard]] std::expected<String, DiagnosticCode> copyUtf16(const char16_t* value, std::size_t units) noexcept
    {
        static_assert(sizeof(char16_t) == 2 && std::numeric_limits<char16_t>::max() == 65535);
        const auto required = interop::detail::convertUtf16<false>(value, units);
        if (!required)
        {
            return std::unexpected(required.error() == LITRITY_TEXT_RESOURCE_LIMIT
                                       ? DiagnosticCode::ResourceLimitExceeded
                                       : DiagnosticCode::ApiInvalidArgument);
        }
        if (*required > std::numeric_limits<std::size_t>::max())
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        bool valid = false;
        auto result = String::create(memory_,
                                     static_cast<std::size_t>(*required),
                                     [&](std::span<char> destination) noexcept
                                     {
                                         const auto written =
                                             interop::detail::convertUtf16<true>(value, units, destination.data());
                                         valid = written && *written == *required;
                                     });
        if (!result)
        {
            return result;
        }
        if (!valid)
        {
            return std::unexpected(DiagnosticCode::ApiInvalidArgument);
        }
        return result;
    }

    [[nodiscard]] HostResult<void> internalFailure() noexcept
    {
        execution_.poison();
        return std::unexpected(HostFailure{9, DiagnosticCode::InternalFailure});
    }
};

}
