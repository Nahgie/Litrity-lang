#pragma once

#include "Runtime/StandardLibrary/Text.h"

#include <algorithm>
#include <array>
#include <memory_resource>
#include <vector>

namespace litrity::runtime::stdlib
{
namespace text_set_detail
{
template <class Checkpoint> class Work
{
public:
    explicit Work(Checkpoint& checkpoint) noexcept
        : checkpoint_(checkpoint)
    {
    }

    void add(std::size_t amount)
    {
        if constexpr (!std::is_same_v<Checkpoint, UnmeteredWork>)
        {
            pending_ += amount;
            if (pending_ >= text_detail::kWorkChunk)
            {
                finish();
            }
        }
    }

    void finish()
    {
        if constexpr (!std::is_same_v<Checkpoint, UnmeteredWork>)
        {
            if (pending_ != 0)
            {
                checkpoint_(static_cast<std::uint64_t>(pending_));
                pending_ = 0;
            }
        }
    }

private:
    Checkpoint& checkpoint_;
    std::size_t pending_ = 0;
};

class ByteSet
{
public:
    template <class Checkpoint> explicit ByteSet(std::string_view text, Checkpoint checkpoint)
    {
        Work work(checkpoint);
        for (const auto character : text)
        {
            const auto byte = static_cast<std::uint8_t>(character);
            bits_[byte >> 6] |= std::uint64_t{1} << (byte & 63);
            work.add(1);
        }
        work.finish();
    }

    [[nodiscard]] bool contains(std::uint8_t byte) const noexcept
    {
        return (bits_[byte >> 6] & (std::uint64_t{1} << (byte & 63))) != 0;
    }

private:
    std::array<std::uint64_t, 4> bits_{};
};

[[nodiscard]] inline unicode::DecodedUtf8 next(std::string_view text, std::size_t offset)
{
    const auto first = static_cast<std::uint8_t>(text[offset]);
    if (first < 128)
    {
        return {first, 1};
    }
    const auto value = unicode::decodeUtf8(text, offset);
    if (!value)
    {
        throw std::logic_error("text-set input must be validated UTF-8");
    }
    return *value;
}

class ScalarSet
{
public:
    static constexpr std::size_t kInlineScalars = 256;
    static constexpr std::size_t kBitmapWords = 0x110000 / 64;

    template <class Checkpoint>
    ScalarSet(std::string_view text, std::pmr::memory_resource* memory, Checkpoint checkpoint)
        : bitmap_(memory)
    {
        Work work(checkpoint);
        for (std::size_t offset = 0; offset < text.size();)
        {
            const auto value = next(text, offset);
            offset += value.width;
            work.add(value.width);
            if (value.scalar < 128)
            {
                ascii_[value.scalar >> 6] |= std::uint64_t{1} << (value.scalar & 63);
            }
            else if (!bitmap_.empty())
            {
                setBit(value.scalar);
            }
            else
            {
                const auto end = scalars_.begin() + count_;
                const auto position = std::lower_bound(scalars_.begin(), end, value.scalar);
                if (position != end && *position == value.scalar)
                {
                    continue;
                }
                if (count_ == kInlineScalars)
                {
                    promote(checkpoint);
                    setBit(value.scalar);
                }
                else
                {
                    std::move_backward(position, end, end + 1);
                    *position = value.scalar;
                    ++count_;
                }
            }
        }
        work.finish();
    }

    [[nodiscard]] bool canPromote() const noexcept
    {
        return count_ > 32 && bitmap_.empty();
    }

    [[nodiscard]] bool contains(std::uint32_t scalar) const noexcept
    {
        if (scalar < 128)
        {
            return (ascii_[scalar >> 6] & (std::uint64_t{1} << (scalar & 63))) != 0;
        }
        if (!bitmap_.empty())
        {
            return (bitmap_[scalar >> 6] & (std::uint64_t{1} << (scalar & 63))) != 0;
        }
        if (count_ <= 1)
        {
            return count_ == 1 && scalars_[0] == scalar;
        }
        return std::binary_search(scalars_.begin(), scalars_.begin() + count_, scalar);
    }

    template <class Checkpoint> void promote(Checkpoint checkpoint)
    {
        if (!bitmap_.empty())
        {
            return;
        }
        checkpoint(static_cast<std::uint64_t>(kBitmapWords * sizeof(std::uint64_t)));
        bitmap_.resize(kBitmapWords, 0);
        for (std::size_t index = 0; index < count_; ++index)
        {
            setBit(scalars_[index]);
        }
    }

private:
    void setBit(std::uint32_t scalar) noexcept
    {
        bitmap_[scalar >> 6] |= std::uint64_t{1} << (scalar & 63);
    }

    std::array<std::uint64_t, 2> ascii_{};
    // Only the initialized sorted prefix is ever inspected or moved.
    std::array<std::uint32_t, kInlineScalars> scalars_;
    std::size_t count_ = 0;
    std::pmr::vector<std::uint64_t> bitmap_;
};

// Wait for actual non-ASCII lookup work before paying for a full bitmap.
// Chunked loops keep the promotion decision outside individual lookup bodies.
template <class Visit, class Checkpoint>
bool visitScalars(std::string_view text, ScalarSet& set, Visit visit, Work<Checkpoint>& work, Checkpoint& checkpoint)
{
    std::size_t offset = 0;
    std::uint32_t nonAscii = 0;
    const auto scan = [&]<bool CountNonAscii>(std::size_t end)
    {
        while (offset < end)
        {
            const auto value = next(text, offset);
            work.add(value.width);
            if constexpr (CountNonAscii)
            {
                nonAscii += static_cast<std::uint32_t>(value.scalar >= 128);
            }
            if (!visit(value.scalar, offset))
            {
                return false;
            }
            offset += value.width;
        }
        return true;
    };
    if (set.canPromote())
    {
        while (offset < text.size())
        {
            const auto end = offset + std::min<std::size_t>(1024, text.size() - offset);
            if (!scan.template operator()<true>(end))
            {
                return false;
            }
            if (nonAscii >= 256)
            {
                if (offset < text.size())
                {
                    set.promote(checkpoint);
                }
                break;
            }
        }
    }
    return scan.template operator()<false>(text.size());
}

template <bool Accepted, class Checkpoint>
[[nodiscard]] std::uint64_t spanBytes(std::string_view text, std::string_view characters, Checkpoint checkpoint)
{
    if (text.empty() || characters.empty())
    {
        return Accepted ? 0 : static_cast<std::uint64_t>(text.size());
    }
    const ByteSet set(characters, checkpoint);
    Work work(checkpoint);
    std::size_t offset = 0;
    while (offset < text.size())
    {
        work.add(1);
        if (set.contains(static_cast<std::uint8_t>(text[offset])) != Accepted)
        {
            break;
        }
        ++offset;
    }
    work.finish();
    return static_cast<std::uint64_t>(offset);
}

struct ScalarSpan
{
    std::uint64_t count;
    bool complete;
};

template <bool Accepted, class Checkpoint>
[[nodiscard]] ScalarSpan spanCodepoints(std::string_view text,
                                        std::string_view characters,
                                        std::pmr::memory_resource* memory,
                                        Checkpoint checkpoint)
{
    if (text.empty() || (Accepted && characters.empty()))
    {
        return {0, text.empty()};
    }
    ScalarSet set(characters, memory, checkpoint);
    Work work(checkpoint);
    std::uint64_t count = 0;
    std::size_t offset = 0;
    if (set.canPromote())
    {
        std::uint32_t nonAscii = 0;
        while (offset < text.size())
        {
            const auto end = offset + std::min<std::size_t>(1024, text.size() - offset);
            while (offset < end)
            {
                const auto value = next(text, offset);
                work.add(value.width);
                if (set.contains(value.scalar) != Accepted)
                {
                    work.finish();
                    return {count, false};
                }
                nonAscii += static_cast<std::uint32_t>(value.scalar >= 128);
                offset += value.width;
                ++count;
            }
            if (nonAscii >= 256)
            {
                if (offset < text.size())
                {
                    set.promote(checkpoint);
                }
                break;
            }
        }
    }
    while (offset < text.size())
    {
        const auto value = next(text, offset);
        work.add(value.width);
        if (set.contains(value.scalar) != Accepted)
        {
            break;
        }
        offset += value.width;
        ++count;
    }
    work.finish();
    return {count, offset == text.size()};
}

// Emit receives original UTF-8 byte ranges, never reconstructed scalar text.
// A caller can count then allocate its final array once using the same set.
// A false emit result stops immediately without charging work past the failure.
template <class Emit, class Checkpoint>
bool forEachToken(std::string_view text, ScalarSet& delimiters, Emit emit, Checkpoint checkpoint)
{
    const auto emitRange = [&](std::size_t offset, std::size_t size)
    {
        if constexpr (std::is_void_v<decltype(emit(offset, size))>)
        {
            emit(offset, size);
            return true;
        }
        else
        {
            return emit(offset, size);
        }
    };
    Work work(checkpoint);
    std::size_t start = 0;
    bool inToken = false;
    const bool completed = visitScalars(
        text,
        delimiters,
        [&](std::uint32_t scalar, std::size_t offset)
        {
            if (delimiters.contains(scalar))
            {
                if (inToken)
                {
                    inToken = false;
                    return emitRange(start, offset - start);
                }
            }
            else if (!inToken)
            {
                start = offset;
                inToken = true;
            }
            return true;
        },
        work,
        checkpoint);
    if (!completed)
    {
        return false;
    }
    work.finish();
    return !inToken || emitRange(start, text.size() - start);
}
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] std::uint64_t spanBytes(std::string_view text, std::string_view accept, Checkpoint checkpoint = {})
{
    return text_set_detail::spanBytes<true>(text, accept, checkpoint);
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] std::uint64_t spanNotBytes(std::string_view text, std::string_view reject, Checkpoint checkpoint = {})
{
    return text_set_detail::spanBytes<false>(text, reject, checkpoint);
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] bool
tryFindAnyByte(std::string_view text, std::string_view characters, std::uint64_t& output, Checkpoint checkpoint = {})
{
    if (text.empty() || characters.empty())
    {
        return false;
    }
    const auto offset = spanNotBytes(text, characters, checkpoint);
    if (offset == text.size())
    {
        return false;
    }
    output = offset;
    return true;
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] std::uint64_t spanCodepoints(std::string_view text,
                                           std::string_view accept,
                                           std::pmr::memory_resource* memory,
                                           Checkpoint checkpoint = {})
{
    return text_set_detail::spanCodepoints<true>(text, accept, memory, checkpoint).count;
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] std::uint64_t spanNotCodepoints(std::string_view text,
                                              std::string_view reject,
                                              std::pmr::memory_resource* memory,
                                              Checkpoint checkpoint = {})
{
    return text_set_detail::spanCodepoints<false>(text, reject, memory, checkpoint).count;
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] bool tryFindAnyCodepoint(std::string_view text,
                                       std::string_view characters,
                                       std::uint64_t& output,
                                       std::pmr::memory_resource* memory,
                                       Checkpoint checkpoint = {})
{
    if (text.empty() || characters.empty())
    {
        return false;
    }
    const auto result = text_set_detail::spanCodepoints<false>(text, characters, memory, checkpoint);
    if (!result.complete)
    {
        output = result.count;
    }
    return !result.complete;
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] std::pmr::vector<std::pmr::string> splitAny(std::string_view text,
                                                          std::string_view delimiters,
                                                          std::pmr::memory_resource* memory,
                                                          Checkpoint checkpoint = {})
{
    std::pmr::vector<std::pmr::string> result(memory);
    if (text.empty())
    {
        return result;
    }
    if (delimiters.empty())
    {
        result.reserve(1);
        auto value = text_detail::create(text.size(),
                                         memory,
                                         [&](std::span<char> output)
                                         {
                                             text_detail::copy(output, text, checkpoint);
                                         });
        result.emplace_back(std::move(value));
        return result;
    }
    text_set_detail::ScalarSet set(delimiters, memory, checkpoint);
    std::size_t count = 0;
    text_set_detail::forEachToken(
        text,
        set,
        [&](std::size_t, std::size_t)
        {
            ++count;
        },
        checkpoint);
    result.reserve(count);
    text_set_detail::forEachToken(
        text,
        set,
        [&](std::size_t start, std::size_t size)
        {
            auto value = text_detail::create(size,
                                             memory,
                                             [&](std::span<char> output)
                                             {
                                                 text_detail::copy(output, text.substr(start, size), checkpoint);
                                             });
            result.emplace_back(std::move(value));
        },
        checkpoint);
    return result;
}
}
