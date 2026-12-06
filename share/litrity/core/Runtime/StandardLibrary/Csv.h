#pragma once

#include "Runtime/OperationFailure.h"
#include "Runtime/StandardLibrary/Kernel.h"
#include "Runtime/UnicodeCore.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory_resource>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace litrity::runtime::stdlib
{
struct CsvRow
{
    explicit CsvRow(std::pmr::memory_resource* memory)
        : fields(memory)
    {
    }

    std::pmr::vector<std::pmr::string> fields;
};

namespace csv_detail
{
// Exact sizing lets the noexcept fill preserve the old prefix and construct the
// complete escaped suffix without per-byte capacity checks or partial publication.
inline void appendMixedQuoted(std::string_view field, std::pmr::string& output)
{
    const auto prefix = output.size();
    const auto available = output.max_size() - prefix;
    if (field.size() > available || available - field.size() < 2)
    {
        throw std::length_error("CSV escaped field exceeds string storage limit");
    }
    auto suffix = field.size() + 2;
    auto remaining = field;
    constexpr auto kCountChunk = static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max());
    while (!remaining.empty())
    {
        // std::count returns an iterator difference. Bound each range so its
        // count is representable even when a host admits larger string objects.
        const auto part = remaining.substr(0, std::min(remaining.size(), kCountChunk));
        const auto quotes = static_cast<std::size_t>(std::count(part.begin(), part.end(), '"'));
        if (quotes > available - suffix)
        {
            throw std::length_error("CSV escaped field exceeds string storage limit");
        }
        suffix += quotes;
        remaining.remove_prefix(part.size());
    }
    const auto length = prefix + suffix;
    output.resize_and_overwrite(length,
                                [field, prefix, length](char* bytes, std::size_t) noexcept
                                {
                                    auto* destination = bytes + prefix;
                                    *destination++ = '"';
                                    // Exact sizing above bounds both ranges; avoid checked
                                    // string-view iterator work for every byte in Debug.
                                    const auto* source = field.data();
                                    const auto* end = source + field.size();
                                    for (; source != end; ++source)
                                    {
                                        const char byte = *source;
                                        if (byte == '"')
                                        {
                                            *destination++ = '"';
                                        }
                                        *destination++ = byte;
                                    }
                                    *destination = '"';
                                    return length;
                                });
}

inline std::size_t quoteRun(const char* bytes, std::size_t size) noexcept
{
    // Compare bounded constant blocks with the standard library, then inspect
    // the short remainder. No allocation, byte-order assumption or wide load.
    static constexpr auto kQuotes = []
    {
        std::array<char, 64> value;
        value.fill('"');
        return value;
    }();
    std::size_t count = 0;
    while (size - count >= kQuotes.size() && std::memcmp(bytes + count, kQuotes.data(), kQuotes.size()) == 0)
    {
        count += kQuotes.size();
    }
    while (count < size && bytes[count] == '"')
    {
        ++count;
    }
    return count;
}

inline void appendLongQuoted(std::string_view field, std::pmr::string& output)
{
    const auto prefix = output.size();
    const auto available = output.max_size() - prefix;
    if (field.size() > available || available - field.size() < 2)
    {
        throw std::length_error("CSV escaped field exceeds string storage limit");
    }
    auto firstQuote = field.find('"');
    if (firstQuote != std::string_view::npos && field.size() - firstQuote >= 8)
    {
        const auto sample = std::count(field.data() + firstQuote, field.data() + firstQuote + 8, '"');
        if (sample >= 3 && sample < 8)
        {
            appendMixedQuoted(field, output);
            return;
        }
    }
    // Bound per-run search overhead before mutating output; dense mixed fields
    // retain the measured scalar path. Counting never exceeds the source size.
    std::size_t quotes = 0;
    std::size_t runs = 0;
    for (auto next = firstQuote; next != std::string_view::npos;)
    {
        if (++runs > 16)
        {
            appendMixedQuoted(field, output);
            return;
        }
        const auto count = quoteRun(field.data() + next, field.size() - next);
        quotes += count;
        next = field.find('"', next + count);
    }
    if (quotes > available - field.size() - 2)
    {
        throw std::length_error("CSV escaped field exceeds string storage limit");
    }
    const auto length = prefix + field.size() + quotes + 2;
    output.resize_and_overwrite(length,
                                [field, prefix, quotes, length](char* bytes, std::size_t) noexcept
                                {
                                    auto* destination = bytes + prefix;
                                    *destination++ = '"';
                                    if (quotes == 0)
                                    {
                                        std::memcpy(destination, field.data(), field.size());
                                        destination += field.size();
                                    }
                                    else if (quotes == field.size())
                                    {
                                        std::memset(destination, '"', quotes * 2);
                                        destination += quotes * 2;
                                    }
                                    else
                                    {
                                        std::size_t position = 0;
                                        for (auto next = field.find('"'); next != std::string_view::npos;)
                                        {
                                            const auto plain = next - position;
                                            if (plain != 0)
                                            {
                                                std::memcpy(destination, field.data() + position, plain);
                                                destination += plain;
                                            }
                                            const auto count = quoteRun(field.data() + next, field.size() - next);
                                            std::memset(destination, '"', count * 2);
                                            destination += count * 2;
                                            position = next + count;
                                            next = field.find('"', position);
                                        }
                                        const auto tail = field.size() - position;
                                        if (tail != 0)
                                        {
                                            std::memcpy(destination, field.data() + position, tail);
                                            destination += tail;
                                        }
                                    }
                                    *destination = '"';
                                    return length;
                                });
}
}

// The field remains independently owned while the unpublished output grows.
// Small quoted fields retain the measured scalar path; longer fields fill one
// checked suffix, and ordinary fields use the standard bulk append directly.
inline void appendCsvField(std::string_view field, std::pmr::string& output)
{
    if (field.find_first_of(",\"\r\n") == std::string_view::npos)
    {
        output.append(field);
        return;
    }
    constexpr std::size_t kScalarFieldLimit = 32;
    if (field.size() > kScalarFieldLimit)
    {
        csv_detail::appendLongQuoted(field, output);
        return;
    }
    output.push_back('"');
    for (const char byte : field)
    {
        if (byte == '"')
        {
            output.push_back('"');
        }
        output.push_back(byte);
    }
    output.push_back('"');
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] bool tryParseCsv(std::string_view text, std::pmr::vector<CsvRow>& output, Checkpoint checkpoint = {})
{
    checkpoint(static_cast<std::uint64_t>(text.size()));
    if (!unicode::isValidUtf8(text))
    {
        return false;
    }
    auto* memory = output.get_allocator().resource();
    std::pmr::vector<CsvRow> rows(memory);
    std::size_t position = 0;
    while (position < text.size())
    {
        rows.emplace_back(memory);
        auto& fields = rows.back().fields;
        bool nextField = true;
        while (nextField)
        {
            checkpoint(1);
            fields.emplace_back();
            auto& field = fields.back();
            if (position < text.size() && text[position] == '"')
            {
                ++position;
                bool closed = false;
                while (position < text.size())
                {
                    checkpoint(1);
                    const char value = text[position++];
                    if (value == '"')
                    {
                        if (position < text.size() && text[position] == '"')
                        {
                            ++position;
                        }
                        else
                        {
                            closed = true;
                            break;
                        }
                    }
                    field.push_back(value);
                }
                if (!closed)
                {
                    return false;
                }
            }
            else
            {
                const auto first = position;
                while (position < text.size() && text[position] != ',' && text[position] != '\r' &&
                       text[position] != '\n')
                {
                    checkpoint(1);
                    if (text[position++] == '"')
                    {
                        return false;
                    }
                }
                field.assign(text.substr(first, position - first));
            }
            nextField = position < text.size() && text[position] == ',';
            if (nextField)
            {
                ++position;
                continue;
            }
            if (position < text.size() && text[position] == '\r')
            {
                ++position;
                if (position == text.size() || text[position] != '\n')
                {
                    return false;
                }
            }
            if (position < text.size())
            {
                if (text[position++] != '\n')
                {
                    return false;
                }
            }
        }
    }
    output.swap(rows);
    return true;
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] std::pmr::string
csvText(const std::pmr::vector<CsvRow>& rows, std::pmr::memory_resource* memory, Checkpoint checkpoint = {})
{
    std::pmr::string output(memory);
    for (const auto& row : rows)
    {
        if (row.fields.empty())
        {
            throw OperationFailure{OperationFailureKind::InternalFailure, "CSV row must contain at least one field"};
        }
        bool first = true;
        for (const auto& field : row.fields)
        {
            checkpoint(static_cast<std::uint64_t>(field.size()) + 1);
            if (!unicode::isValidUtf8(field))
            {
                throw OperationFailure{OperationFailureKind::InternalFailure, "CSV field is not UTF-8"};
            }
            if (!first)
            {
                output.push_back(',');
            }
            first = false;
            appendCsvField(field, output);
        }
        output.append("\r\n");
    }
    return output;
}
}
