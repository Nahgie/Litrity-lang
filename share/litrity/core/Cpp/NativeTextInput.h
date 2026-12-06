#pragma once

#include <cstdint>

#include "Cpp/MemoryDomain.h"
#include "Runtime/ResourceAllocator.h"
#include "Runtime/UnicodeCore.h"

#include <string>
#include <string_view>

namespace litrity::cpp_runtime
{

// Private invocation scratch. Prepare all arguments before taking any
// addresses: growth preserves offsets, but can invalidate an earlier pointer.
// Counted UTF-8 borrows String directly and never enters this copying adapter.
// Destruction returns storage to MemoryDomain's bounded, evictable reuse cache.
template <class Character> class NativeTextBuffer
{
    static_assert(std::is_same_v<Character, char> || std::is_same_v<Character, char16_t> ||
                  std::is_same_v<Character, wchar_t>);
    static_assert(std::is_same_v<Character, char> ||
                      (sizeof(Character) == 2 && std::numeric_limits<Character>::max() >= 0xFFFF),
                  "Litrity Native UTF-16 requires a 16-bit character type");

public:
    struct Offset
    {
        std::size_t offset;
    };

    struct CountedRange
    {
        std::size_t offset;
        std::size_t size;
    };

    // Terminated UTF-8 never supplies a derived count. Keep its result small;
    // UTF-16 needs the encoded unit count, which differs from source byte length.
    using Range = std::conditional_t<std::is_same_v<Character, char>, Offset, CountedRange>;

    explicit NativeTextBuffer(MemoryDomain& memory) noexcept
        : storage_(runtime::ResourceAllocator<Character>(&memory))
    {
    }

    template <bool Terminated>
    [[nodiscard]] std::expected<Range, DiagnosticCode> prepare(std::string_view input) noexcept
    {
        static_assert(Terminated || !std::is_same_v<Character, char>);
        if (input.empty())
        {
            return range(kEmptyOffset, 0);
        }
        if constexpr (Terminated && std::is_same_v<Character, char>)
        {
            if (input.find('\0') != input.npos)
            {
                return std::unexpected(DiagnosticCode::RuntimeInvalidArgument);
            }
        }
        return containAllocation(
            [&]() -> std::expected<Range, DiagnosticCode>
            {
                const auto start = storage_.size();
                constexpr std::size_t kTerminator = Terminated ? 1 : 0;
                if (input.size() > storage_.max_size() - start ||
                    kTerminator > storage_.max_size() - start - input.size())
                {
                    return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
                }
                auto failure = DiagnosticCode::None;
                // UTF-8 bytes bound UTF-16 units. Decode once into final typed
                // storage; avoid a sizing traversal and value initialization.
                storage_.resize_and_overwrite(
                    start + input.size() + kTerminator,
                    [&](Character* data, std::size_t) noexcept
                    {
                        std::size_t written = start;
                        if constexpr (std::is_same_v<Character, char>)
                        {
                            std::char_traits<char>::copy(data + start, input.data(), input.size());
                            written += input.size();
                        }
                        else
                        {
                            for (std::size_t offset = 0; offset < input.size();)
                            {
                                const auto decoded = unicode::decodeUtf8(input, offset);
                                if (!decoded || (Terminated && decoded->scalar == 0))
                                {
                                    failure = decoded ? DiagnosticCode::RuntimeInvalidArgument
                                                      : DiagnosticCode::InternalFailure;
                                    return start;
                                }
                                offset += decoded->width;
                                if (decoded->scalar <= 0xFFFF)
                                {
                                    data[written++] = static_cast<Character>(decoded->scalar);
                                }
                                else
                                {
                                    const std::uint32_t scalar = decoded->scalar - 0x10000;
                                    data[written++] = static_cast<Character>(0xD800 + (scalar >> 10));
                                    data[written++] = static_cast<Character>(0xDC00 + (scalar & 0x3FF));
                                }
                            }
                        }
                        if constexpr (Terminated)
                        {
                            data[written++] = Character{};
                        }
                        return written;
                    });
                if (failure != DiagnosticCode::None)
                {
                    return std::unexpected(failure);
                }
                return range(start, storage_.size() - start - kTerminator);
            });
    }

    [[nodiscard]] const Character* address(Range range) const noexcept
    {
        return range.offset == kEmptyOffset ? &kEmpty : storage_.data() + range.offset;
    }

private:
    [[nodiscard]] static constexpr Range range(std::size_t offset, std::size_t size) noexcept
    {
        if constexpr (std::is_same_v<Character, char>)
        {
            return {offset};
        }
        else
        {
            return {offset, size};
        }
    }

    static constexpr std::size_t kEmptyOffset = std::numeric_limits<std::size_t>::max();
    static constexpr Character kEmpty{};
    std::basic_string<Character, std::char_traits<Character>, runtime::ResourceAllocator<Character>> storage_;
};
}
