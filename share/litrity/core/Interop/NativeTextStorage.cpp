
#include <cstdint>
#include "Interop/NativeTextStorage.h"
#include "Runtime/UnicodeCore.h"

#include <stdexcept>

namespace litrity::interop
{
namespace
{
constexpr char16_t kEmptyUtf16[1]{};
constexpr wchar_t kEmptyWide[1]{};
constexpr auto kEmptyOffset = std::numeric_limits<std::size_t>::max();
}

NativeTextStorage::NativeTextStorage(std::pmr::memory_resource* resource) noexcept
    : utf16_(runtime::ResourceAllocator<char16_t>(resource))
    , wide_(runtime::ResourceAllocator<wchar_t>(resource))
    , ranges_(runtime::ResourceAllocator<Range>(resource))
{
}

void NativeTextStorage::reset(std::size_t arguments)
{
    if (arguments > 1024)
    {
        throw std::length_error("native text argument limit exceeded");
    }
    utf16_.clear();
    wide_.clear();
    ranges_.clear();
    ranges_.resize(arguments);
}

template <class Character>
std::expected<NativeTextStorage::Range, NativeTextError>
NativeTextStorage::append(Text<Character>& output, std::string_view input, bool terminated)
{
    const auto start = output.size();
    if (start == output.max_size() || input.size() > output.max_size() - start - 1)
    {
        throw std::length_error("native UTF-16 storage limit exceeded");
    }
    auto failure = NativeTextError::InvalidEncoding;
    bool valid = true;
    // UTF-8 byte length bounds UTF-16 units. The noexcept callback decodes once
    // into final typed storage, without a length scan or value-initializing it.
    output.resize_and_overwrite(start + input.size() + 1,
                                [&](Character* data, std::size_t) noexcept
                                {
                                    std::size_t written = start;
                                    for (std::size_t offset = 0; offset < input.size();)
                                    {
                                        const auto decoded = unicode::decodeUtf8(input, offset);
                                        if (!decoded || (terminated && decoded->scalar == 0))
                                        {
                                            valid = false;
                                            failure = decoded ? NativeTextError::EmbeddedNul
                                                              : NativeTextError::InvalidEncoding;
                                            return start;
                                        }
                                        offset += decoded->width;
                                        if (decoded->scalar <= 0xFFFF)
                                        {
                                            data[written++] = static_cast<Character>(decoded->scalar);
                                        }
                                        else
                                        {
                                            const std::uint32_t supplementary = decoded->scalar - 0x10000;
                                            data[written++] = static_cast<Character>(0xD800 + (supplementary >> 10));
                                            data[written++] = static_cast<Character>(0xDC00 + (supplementary & 0x3FF));
                                        }
                                    }
                                    data[written++] = Character{};
                                    return written;
                                });
    if (!valid)
    {
        return std::unexpected(failure);
    }
    return Range{start, output.size() - start - 1, true, std::is_same_v<Character, wchar_t>};
}

std::expected<void, NativeTextError>
NativeTextStorage::prepare(std::size_t index, std::string_view text, bool wide, bool terminated)
{
    if (index >= ranges_.size() || ranges_[index].ready)
    {
        return std::unexpected(NativeTextError::InvalidArgument);
    }
    if (!nativeUtf16Available(wide))
    {
        return std::unexpected(NativeTextError::Unavailable);
    }
    if (text.empty())
    {
        // Immutable typed terminators need no arena slot. Read-only call
        // contracts promise contents and lifetime, not distinct addresses.
        ranges_[index] = {kEmptyOffset, 0, true, wide};
        return {};
    }
    const auto range = wide ? append(wide_, text, terminated) : append(utf16_, text, terminated);
    if (!range)
    {
        return std::unexpected(range.error());
    }
    ranges_[index] = *range;
    return {};
}

const void* NativeTextStorage::address(std::size_t index, bool wide) const noexcept
{
    if (index >= ranges_.size() || !ranges_[index].ready || ranges_[index].wide != wide)
    {
        return nullptr;
    }
    const auto offset = ranges_[index].offset;
    if (offset == kEmptyOffset)
    {
        return wide ? static_cast<const void*>(kEmptyWide) : static_cast<const void*>(kEmptyUtf16);
    }
    return wide ? static_cast<const void*>(wide_.data() + offset) : static_cast<const void*>(utf16_.data() + offset);
}

std::uint64_t NativeTextStorage::length(std::size_t index) const noexcept
{
    return index < ranges_.size() && ranges_[index].ready ? ranges_[index].size : 0;
}

std::pmr::memory_resource* NativeTextStorage::resource() const noexcept
{
    return ranges_.get_allocator().resource();
}
}
