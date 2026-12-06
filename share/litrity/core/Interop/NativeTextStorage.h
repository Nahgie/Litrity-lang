#pragma once

#include "Runtime/ResourceAllocator.h"

#include <expected>
#include <cstdint>
#include <limits>
#include <string_view>

namespace litrity::interop
{
enum class NativeTextError : std::uint8_t
{
    EmbeddedNul,
    InvalidEncoding,
    InvalidArgument,
    Unavailable
};

[[nodiscard]] constexpr bool nativeUtf16Available(bool wide) noexcept
{
    return wide ? sizeof(wchar_t) == 2 && std::numeric_limits<wchar_t>::max() >= 0xFFFF : sizeof(char16_t) == 2;
}

// Invocation-owned conversion storage. A reset ends all previous borrows.
// Prepare every argument before obtaining addresses: growth may relocate either
// typed arena. Offsets remain valid, and char16_t/wchar_t objects never alias.
class NativeTextStorage
{
public:
    explicit NativeTextStorage(std::pmr::memory_resource* resource) noexcept;
    void reset(std::size_t arguments);
    [[nodiscard]] std::expected<void, NativeTextError>
    prepare(std::size_t index, std::string_view text, bool wide, bool terminated);
    [[nodiscard]] const void* address(std::size_t index, bool wide) const noexcept;
    [[nodiscard]] std::uint64_t length(std::size_t index) const noexcept;
    [[nodiscard]] std::pmr::memory_resource* resource() const noexcept;

private:
    struct Range
    {
        std::size_t offset = 0;
        std::size_t size = 0;
        bool ready = false;
        bool wide = false;
    };
    template <class Character>
    using Text = std::basic_string<Character, std::char_traits<Character>, runtime::ResourceAllocator<Character>>;
    template <class Character>
    [[nodiscard]] static std::expected<Range, NativeTextError>
    append(Text<Character>& output, std::string_view input, bool terminated);
    Text<char16_t> utf16_;
    Text<wchar_t> wide_;
    runtime::ResourceVector<Range> ranges_;
};
}
