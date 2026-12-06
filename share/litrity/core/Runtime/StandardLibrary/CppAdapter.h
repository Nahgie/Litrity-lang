#pragma once

#include "Cpp/ArrayValue.h"
#include "Cpp/MemoryDomain.h"
#include "Cpp/LibraryWork.h"
#include "Cpp/StringValue.h"
#include "Runtime/StandardLibrary/File.h"
#include "Runtime/StandardLibrary/Environment.h"
#include "Runtime/StandardLibrary/NumericParsing.h"

#include <expected>
#include <type_traits>
#include <utility>

namespace litrity::cpp_runtime
{
namespace system_detail
{
template <class Target, class Value>
[[nodiscard]] std::expected<bool, DiagnosticCode>
store(MemoryDomain& memory, const Target& target, Value&& value) noexcept
{
    if constexpr (std::is_pointer_v<Target>)
    {
        if (target == nullptr)
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        *target = std::forward<Value>(value);
    }
    else
    {
        const auto stored = [&]
        {
            if constexpr (requires { target.storeOwned(memory, std::forward<Value>(value)); })
            {
                return target.storeOwned(memory, std::forward<Value>(value));
            }
            else
            {
                return target.store(memory, value);
            }
        }();
        if (!stored)
        {
            return std::unexpected(stored.error());
        }
    }
    return true;
}

[[nodiscard]] inline std::expected<bool, DiagnosticCode> parseFailure(runtime::stdlib::ParseError error) noexcept
{
    switch (error)
    {
    case runtime::stdlib::ParseError::InvalidText:
    case runtime::stdlib::ParseError::OutOfRange:
        return false;
    case runtime::stdlib::ParseError::InvalidArgument:
        return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
    case runtime::stdlib::ParseError::InternalFailure:
        return std::unexpected(DiagnosticCode::InternalFailure);
    }
    return std::unexpected(DiagnosticCode::InternalFailure);
}

template <class Target, class Operation>
[[nodiscard]] std::expected<bool, DiagnosticCode>
stringOutput(MemoryDomain& memory, const Target& target, Operation&& operation) noexcept
{
    return containAllocation(
        [&]() -> std::expected<bool, DiagnosticCode>
        {
            std::pmr::string text(&memory);
            if (!operation(text))
            {
                return false;
            }
            auto owned = String::adopt(memory, std::move(text));
            if (!owned)
            {
                return std::unexpected(owned.error());
            }
            return store(memory, target, std::move(*owned));
        });
}
}

template <class Integer, class Target, class Checkpoint>
[[nodiscard]] std::expected<bool, DiagnosticCode> systemParseInteger(
    MemoryDomain& memory, const String& text, std::uint32_t radix, const Target& target, Checkpoint checkpoint) noexcept
{
    return containAllocation(
        [&]() -> std::expected<bool, DiagnosticCode>
        {
            auto parsed = runtime::stdlib::parseInteger<Integer>(text.view(), radix, checkpoint);
            if (!parsed)
            {
                return system_detail::parseFailure(parsed.error());
            }
            return system_detail::store(memory, target, std::move(*parsed));
        });
}

template <class Float, class Target, class Checkpoint>
[[nodiscard]] std::expected<bool, DiagnosticCode>
systemParseFloat(MemoryDomain& memory, const String& text, const Target& target, Checkpoint checkpoint) noexcept
{
    return containAllocation(
        [&]() -> std::expected<bool, DiagnosticCode>
        {
            auto parsed = runtime::stdlib::parseFloat<Float>(text.view(), checkpoint);
            if (!parsed)
            {
                return system_detail::parseFailure(parsed.error());
            }
            return system_detail::store(memory, target, std::move(*parsed));
        });
}

template <class Target, class Checkpoint>
[[nodiscard]] std::expected<bool, DiagnosticCode>
systemGetEnvironment(MemoryDomain& memory, const String& name, const Target& target, Checkpoint checkpoint) noexcept
{
    return containAllocation(
        [&]() -> std::expected<bool, DiagnosticCode>
        {
            std::expected<bool, DiagnosticCode> result = false;
            static_cast<void>(runtime::stdlib::withEnvironment(
                name.view(),
                &memory,
                [&](std::string_view text)
                {
                    auto value = String::copy(memory, text);
                    result = value ? system_detail::store(memory, target, std::move(*value))
                                   : std::unexpected(value.error());
                },
                checkpoint));
            return result;
        });
}

template <class Target, class Checkpoint>
[[nodiscard]] std::expected<bool, DiagnosticCode>
systemReadText(MemoryDomain& memory, const String& path, const Target& target, Checkpoint checkpoint) noexcept
{
    return system_detail::stringOutput(memory,
                                       target,
                                       [&](std::pmr::string& output)
                                       {
                                           return runtime::stdlib::tryReadText(path.view(), output, checkpoint);
                                       });
}

template <class Target, class Checkpoint>
[[nodiscard]] std::expected<bool, DiagnosticCode> systemJoinPath(
    MemoryDomain& memory, const String& base, const String& child, const Target& target, Checkpoint checkpoint) noexcept
{
    return system_detail::stringOutput(memory,
                                       target,
                                       [&](std::pmr::string& output)
                                       {
                                           return runtime::stdlib::tryJoinPath(
                                               base.view(), child.view(), output, checkpoint);
                                       });
}

template <class Target, class Checkpoint>
[[nodiscard]] std::expected<bool, DiagnosticCode>
systemReadLine(MemoryDomain& memory, const Target& target, Checkpoint checkpoint) noexcept
{
    return system_detail::stringOutput(memory,
                                       target,
                                       [&](std::pmr::string& output)
                                       {
                                           return runtime::stdlib::standardStreams().tryReadLine(output, checkpoint);
                                       });
}

template <class Target, class Checkpoint>
[[nodiscard]] std::expected<bool, DiagnosticCode>
systemReadToken(MemoryDomain& memory, const Target& target, Checkpoint checkpoint) noexcept
{
    return system_detail::stringOutput(memory,
                                       target,
                                       [&](std::pmr::string& output)
                                       {
                                           return runtime::stdlib::standardStreams().tryReadToken(output, checkpoint);
                                       });
}

template <class Checkpoint>
[[nodiscard]] std::expected<bool, DiagnosticCode>
systemWriteText(const String& path, const String& text, Checkpoint checkpoint) noexcept
{
    return containAllocation(
        [&]() -> std::expected<bool, DiagnosticCode>
        {
            return runtime::stdlib::tryWriteText(path.view(), text.view(), checkpoint);
        });
}

template <class Scalar, class Target, class Checkpoint>
[[nodiscard]] std::expected<bool, DiagnosticCode>
systemReadScalar(MemoryDomain& memory, const Target& target, Checkpoint checkpoint) noexcept
{
    return containAllocation(
        [&]() -> std::expected<bool, DiagnosticCode>
        {
            Scalar value = 0;
            const bool success = [&]
            {
                if constexpr (std::is_same_v<Scalar, std::uint8_t>)
                {
                    return runtime::stdlib::standardStreams().tryReadByte(value, checkpoint);
                }
                else
                {
                    static_assert(std::is_same_v<Scalar, std::uint32_t>);
                    return runtime::stdlib::standardStreams().tryReadChar(value, checkpoint);
                }
            }();
            return success ? system_detail::store(memory, target, std::move(value))
                           : std::expected<bool, DiagnosticCode>(false);
        });
}

template <class Checkpoint>
[[nodiscard]] std::expected<bool, DiagnosticCode> systemWriteByte(std::uint8_t value, Checkpoint checkpoint) noexcept
{
    return containAllocation(
        [&]() -> std::expected<bool, DiagnosticCode>
        {
            return runtime::stdlib::standardStreams().tryWriteByte(value, checkpoint);
        });
}

template <class Target, class Checkpoint>
[[nodiscard]] std::expected<bool, DiagnosticCode>
systemReadChunk(MemoryDomain& memory, std::uint64_t maximum, const Target& target, Checkpoint checkpoint) noexcept
{
    return containAllocation(
        [&]() -> std::expected<bool, DiagnosticCode>
        {
            std::pmr::vector<std::uint8_t> bytes(&memory);
            if (!runtime::stdlib::standardStreams().tryReadChunk(maximum, bytes, checkpoint))
            {
                return false;
            }
            checkpoint(static_cast<std::uint64_t>(bytes.size()));
            auto owned =
                DynamicArray<std::uint8_t>::create(memory,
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
            return system_detail::store(memory, target, std::move(*owned));
        });
}

template <bool Flush = true, class Source, class Checkpoint>
[[nodiscard]] std::expected<bool, DiagnosticCode> systemWriteChunk(const Source& source, Checkpoint checkpoint) noexcept
{
    return containAllocation(
        [&]() -> std::expected<bool, DiagnosticCode>
        {
            const auto array = [&]() -> std::expected<const DynamicArray<std::uint8_t>*, DiagnosticCode>
            {
                if constexpr (std::is_pointer_v<Source>)
                {
                    if (source == nullptr)
                    {
                        return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
                    }
                    return source;
                }
                else
                {
                    return source.readPointer();
                }
            }();
            if (!array)
            {
                return std::unexpected(array.error());
            }
            return runtime::stdlib::standardStreams().tryWriteElements<Flush>((*array)->size(),
                                                                              [&](std::size_t index)
                                                                              {
                                                                                  return **(*array)->element(index);
                                                                              },
                                                                              checkpoint);
        });
}

template <class Checkpoint>
[[nodiscard]] std::expected<bool, DiagnosticCode>
systemWrite(const String& text, bool newline, bool error, Checkpoint checkpoint) noexcept
{
    return containAllocation(
        [&]() -> std::expected<bool, DiagnosticCode>
        {
            return runtime::stdlib::standardStreams().tryWrite(text.view(), newline, error, checkpoint);
        });
}

template <bool Metered, class State, class LiteralFormat = std::nullptr_t>
[[nodiscard]] std::expected<bool, DiagnosticCode>
systemPrint(State& state, const String& text, bool newline, LiteralFormat literal = nullptr) noexcept
{
    return containAllocation(
        [&]() -> std::expected<bool, DiagnosticCode>
        {
            auto& streams = runtime::stdlib::standardStreams();
            if constexpr (!Metered && !requires { state.job; })
            {
                return streams.printValidatedText<true>(
                    text.view(), newline, runtime::stdlib::UnmeteredWork{}, literal);
            }
            else
            {
                return streams.printValidatedText(
                    text.view(),
                    newline,
                    [&](std::uint64_t amount)
                    {
                        libraryCheckpoint<Metered>(state, amount);
                    },
                    literal);
            }
        });
}

template <class Target, class Checkpoint>
[[nodiscard]] std::expected<bool, DiagnosticCode>
systemReadBytes(MemoryDomain& memory, const String& path, const Target& target, Checkpoint checkpoint) noexcept
{
    return containAllocation(
        [&]() -> std::expected<bool, DiagnosticCode>
        {
            std::pmr::vector<std::uint8_t> bytes(&memory);
            if (!runtime::stdlib::tryReadBytes(path.view(), bytes, checkpoint))
            {
                return false;
            }
            checkpoint(static_cast<std::uint64_t>(bytes.size()));
            auto owned =
                DynamicArray<std::uint8_t>::create(memory,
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
            return system_detail::store(memory, target, std::move(*owned));
        });
}

template <class Target, class Checkpoint>
[[nodiscard]] std::expected<bool, DiagnosticCode>
systemListDirectory(MemoryDomain& memory, const String& path, const Target& target, Checkpoint checkpoint) noexcept
{
    return containAllocation(
        [&]() -> std::expected<bool, DiagnosticCode>
        {
            std::pmr::vector<std::pmr::string> entries(&memory);
            if (!runtime::stdlib::tryListDirectory(path.view(), entries, checkpoint))
            {
                return false;
            }
            checkpoint(static_cast<std::uint64_t>(entries.size()));
            auto owned =
                DynamicArray<String>::create(memory,
                                             entries.size(),
                                             [&](auto& elements) noexcept -> std::expected<void, DiagnosticCode>
                                             {
                                                 for (auto& entry : entries)
                                                 {
                                                     auto string = String::adopt(memory, std::move(entry));
                                                     if (!string)
                                                     {
                                                         return std::unexpected(string.error());
                                                     }
                                                     elements.emplace_back(std::move(*string));
                                                 }
                                                 return {};
                                             });
            if (!owned)
            {
                return std::unexpected(owned.error());
            }
            return system_detail::store(memory, target, std::move(*owned));
        });
}

template <class Source, class Checkpoint>
[[nodiscard]] std::expected<bool, DiagnosticCode>
systemWriteBytes(const String& path, const Source& source, Checkpoint checkpoint) noexcept
{
    return containAllocation(
        [&]() -> std::expected<bool, DiagnosticCode>
        {
            const auto array = [&]() -> std::expected<const DynamicArray<std::uint8_t>*, DiagnosticCode>
            {
                if constexpr (std::is_pointer_v<Source>)
                {
                    if (source == nullptr)
                    {
                        return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
                    }
                    return source;
                }
                else
                {
                    return source.readPointer();
                }
            }();
            if (!array)
            {
                return std::unexpected(array.error());
            }
            return runtime::stdlib::tryWriteElements(
                path.view(),
                (*array)->size(),
                [&](std::size_t index)
                {
                    return **(*array)->element(index);
                },
                checkpoint);
        });
}
}
