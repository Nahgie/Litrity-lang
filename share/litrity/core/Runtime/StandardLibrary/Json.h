#pragma once

#include "Runtime/OperationFailure.h"
#include "Runtime/StandardLibrary/NumericParsing.h"
#include "Runtime/UnicodeCore.h"
#include "Support/HexQuad.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <memory>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace litrity::runtime::stdlib
{
enum class JsonKind : std::uint8_t
{
    Null,
    Bool,
    Number,
    String,
    Array,
    Object
};

namespace json_detail
{
inline constexpr std::size_t kAbsent = std::numeric_limits<std::size_t>::max();

enum class NumberForm : std::uint8_t
{
    Decimal,
    Integer,
    NonIntegral
};

struct Node
{
    explicit Node(std::pmr::memory_resource* memory)
        : text(memory)
        , key(memory)
    {
    }

    JsonKind kind = JsonKind::Null;
    bool boolean = false;
    NumberForm numberForm = NumberForm::Decimal;
    std::pmr::string text;
    std::pmr::string key;
    std::size_t parent = kAbsent;
    std::size_t first = kAbsent;
    std::size_t last = kAbsent;
    std::size_t next = kAbsent;
    std::size_t count = 0;
};

class NodeTable
{
    static constexpr std::size_t kPageNodes = (256 * 1024) / sizeof(Node);
    static constexpr std::size_t kPrefixGrowth = 4;
    static_assert(kPageNodes >= kPrefixGrowth);

    struct Pages
    {
        Pages(std::pmr::memory_resource* memory, std::size_t expected, std::size_t existing)
            : blocks(memory)
            , planned(expected)
            , size(existing)
        {
        }

        std::pmr::vector<std::pmr::vector<Node>> blocks;
        std::size_t planned;
        std::size_t size;
    };

    struct DeletePages
    {
        void operator()(Pages* pages) const noexcept
        {
            std::pmr::polymorphic_allocator<Pages>{pages->blocks.get_allocator().resource()}.delete_object(pages);
        }
    };

public:
    explicit NodeTable(std::pmr::memory_resource* memory)
        : prefix_(memory)
    {
    }

    [[nodiscard]] auto resource() const noexcept
    {
        return prefix_.get_allocator().resource();
    }

    [[nodiscard]] std::size_t max_size() const noexcept
    {
        return prefix_.max_size();
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return pages_ ? pages_->size : prefix_.size();
    }

    [[nodiscard]] Node& operator[](std::size_t index) noexcept
    {
        return index < prefix_.size() ? prefix_[index] : pageNode(index);
    }

    [[nodiscard]] const Node& operator[](std::size_t index) const noexcept
    {
        return index < prefix_.size() ? prefix_[index] : pageNode(index);
    }

    void prepareCopy(std::size_t planned)
    {
        if (planned <= prefix_.capacity() || pages_)
        {
            return;
        }

        if (planned <= kPageNodes)
        {
            prefix_.reserve(planned);
            return;
        }

        pages_.reset(
            std::pmr::polymorphic_allocator<Pages>{resource()}.new_object<Pages>(resource(), planned, prefix_.size()));
    }

    Node& append()
    {
        if (!pages_)
        {
            return prefix_.emplace_back(resource());
        }

        const auto index = pages_->size;
        if (index < kPageNodes)
        {
            // Grow the first page as work is completed. An early stop should
            // not claim the full page for a handful of visited nodes.
            if (index != 0 && index == prefix_.capacity())
            {
                prefix_.reserve(std::min(kPageNodes, index * kPrefixGrowth));
            }
            auto& node = prefix_.emplace_back(resource());
            ++pages_->size;
            return node;
        }

        if (index % kPageNodes == 0)
        {
            // Allocate only the next page. Completed nodes never move.
            auto& blocks = pages_->blocks;
            const auto remaining = pages_->planned - index;
            if (blocks.empty())
            {
                constexpr std::size_t kInitialDirectoryLimit = 8;
                const auto pageCount = 1 + (remaining - 1) / kPageNodes;
                blocks.reserve(std::min(pageCount, kInitialDirectoryLimit));
            }

            std::pmr::vector<Node> page(resource());
            page.reserve(std::min(kPageNodes, remaining));
            page.emplace_back(resource());
            blocks.push_back(std::move(page));
        }
        else
        {
            pages_->blocks.back().emplace_back(resource());
        }

        ++pages_->size;
        return pages_->blocks.back().back();
    }

private:
    [[nodiscard]] Node& pageNode(std::size_t index) const noexcept
    {
        const auto offset = index - kPageNodes;
        return pages_->blocks[offset / kPageNodes][offset % kPageNodes];
    }

    std::pmr::vector<Node> prefix_;
    std::unique_ptr<Pages, DeletePages> pages_;
};

class Document
{
public:
    explicit Document(std::pmr::memory_resource* resource)
        : nodes(resource)
    {
    }

    std::size_t append(std::size_t parent = kAbsent)
    {
        const auto index = nodes.size();
        nodes.append().parent = parent;
        if (parent != kAbsent)
        {
            if (nodes[parent].last == kAbsent)
            {
                nodes[parent].first = index;
            }
            else
            {
                nodes[nodes[parent].last].next = index;
            }
            nodes[parent].last = index;
            ++nodes[parent].count;
        }
        return index;
    }

    NodeTable nodes;
};

[[nodiscard]] inline std::shared_ptr<Document> document(std::pmr::memory_resource* memory)
{
    return std::allocate_shared<Document>(std::pmr::polymorphic_allocator<Document>(memory), memory);
}

struct KeyHash
{
    const Document* document;

    std::size_t operator()(std::size_t index) const noexcept
    {
        const auto& node = document->nodes[index];
        return std::hash<std::string_view>{}(node.key) ^ (node.parent + std::size_t{0x9e3779b9});
    }
};

struct KeyEqual
{
    const Document* document;

    bool operator()(std::size_t left, std::size_t right) const noexcept
    {
        return document->nodes[left].parent == document->nodes[right].parent &&
               document->nodes[left].key == document->nodes[right].key;
    }
};

template <class Checkpoint> void whitespace(std::string_view text, std::size_t& position, Checkpoint checkpoint)
{
    // parseJson charged the byte scan up front; zero-work polls keep a single
    // long whitespace or numeric token cooperatively cancellable.
    while (position < text.size() &&
           (text[position] == ' ' || text[position] == '\t' || text[position] == '\r' || text[position] == '\n'))
    {
        if ((position & 255U) == 0)
        {
            checkpoint(0);
        }
        ++position;
    }
}

template <class Checkpoint>
[[nodiscard]] bool string(std::string_view text, std::size_t& position, std::pmr::string& output, Checkpoint checkpoint)
{
    if (position == text.size() || text[position++] != '"')
    {
        return false;
    }
    while (position < text.size())
    {
        checkpoint(1);
        const auto byte = static_cast<std::uint8_t>(text[position++]);
        if (byte == '"')
        {
            return true;
        }
        if (byte < 0x20)
        {
            return false;
        }
        if (byte != '\\')
        {
            output.push_back(static_cast<char>(byte));
            continue;
        }
        if (position == text.size())
        {
            return false;
        }
        switch (text[position++])
        {
        case '"':
            output.push_back('"');
            break;
        case '\\':
            output.push_back('\\');
            break;
        case '/':
            output.push_back('/');
            break;
        case 'b':
            output.push_back('\b');
            break;
        case 'f':
            output.push_back('\f');
            break;
        case 'n':
            output.push_back('\n');
            break;
        case 'r':
            output.push_back('\r');
            break;
        case 't':
            output.push_back('\t');
            break;
        case 'u':
        {
            std::uint32_t scalar = 0;
            if (!support::readHexQuad(text, position, scalar))
            {
                return false;
            }
            if (scalar >= 0xD800 && scalar <= 0xDBFF)
            {
                if (text.size() - position < 6 || text[position] != '\\' || text[position + 1] != 'u')
                {
                    return false;
                }
                position += 2;
                std::uint32_t low = 0;
                if (!support::readHexQuad(text, position, low) || low < 0xDC00 || low > 0xDFFF)
                {
                    return false;
                }
                scalar = 0x10000 + (scalar - 0xD800) * 0x400 + low - 0xDC00;
            }
            if (!unicode::appendUtf8Scalar(output, scalar))
            {
                return false;
            }
            break;
        }
        default:
            return false;
        }
    }
    return false;
}

template <class Checkpoint>
[[nodiscard]] bool number(std::string_view text, std::size_t& position, NumberForm& form, Checkpoint checkpoint)
{
    const auto digit = [&](std::size_t index)
    {
        return index < text.size() && text[index] >= '0' && text[index] <= '9';
    };
    if (position < text.size() && text[position] == '-')
    {
        ++position;
    }
    if (!digit(position))
    {
        return false;
    }
    if (text[position] == '0')
    {
        ++position;
    }
    else
    {
        while (digit(position))
        {
            if ((position & 255U) == 0)
            {
                checkpoint(0);
            }
            ++position;
        }
    }
    form = NumberForm::Integer;
    if (position < text.size() && text[position] == '.')
    {
        ++position;
        if (!digit(position))
        {
            return false;
        }
        while (digit(position))
        {
            if ((position & 255U) == 0)
            {
                checkpoint(0);
            }
            ++position;
        }
        // Without an exponent, a nonzero final fractional digit rules out an integer.
        form = text[position - 1] == '0' ? NumberForm::Decimal : NumberForm::NonIntegral;
    }
    if (position < text.size() && (text[position] == 'e' || text[position] == 'E'))
    {
        form = NumberForm::Decimal;
        ++position;
        if (position < text.size() && (text[position] == '-' || text[position] == '+'))
        {
            ++position;
        }
        if (!digit(position))
        {
            return false;
        }
        while (digit(position))
        {
            if ((position & 255U) == 0)
            {
                checkpoint(0);
            }
            ++position;
        }
    }
    return true;
}

inline void quote(std::string_view text, std::pmr::string& output)
{
    constexpr std::string_view kHex = "0123456789abcdef";
    output.push_back('"');
    for (const char value : text)
    {
        const auto byte = static_cast<std::uint8_t>(value);
        if (byte < 0x20)
        {
            output.append("\\u00");
            output.push_back(kHex[byte >> 4]);
            output.push_back(kHex[byte & 15U]);
        }
        else
        {
            if (value == '"' || value == '\\')
            {
                output.push_back('\\');
            }
            output.push_back(value);
        }
    }
    output.push_back('"');
}
}

// A node view retains an immutable flat document. Destruction never recurses
// through JSON nesting, and repeated member/index access never reparses text.
class JsonValue
{
public:
    JsonValue() noexcept = default;

    JsonValue(std::shared_ptr<const json_detail::Document> document, std::size_t index) noexcept
        : document_(std::move(document))
        , index_(index)
    {
    }

    [[nodiscard]] JsonKind kind() const noexcept
    {
        return document_ ? document_->nodes[index_].kind : JsonKind::Null;
    }

    [[nodiscard]] bool tryGetBool(bool& output) const noexcept
    {
        if (kind() != JsonKind::Bool)
        {
            return false;
        }
        output = document_->nodes[index_].boolean;
        return true;
    }

    [[nodiscard]] bool tryGetText(std::string_view& output) const noexcept
    {
        if (kind() != JsonKind::String && kind() != JsonKind::Number)
        {
            return false;
        }
        output = document_->nodes[index_].text;
        return true;
    }

    [[nodiscard]] bool tryGetLength(std::uint64_t& output) const noexcept
    {
        if (kind() != JsonKind::Array && kind() != JsonKind::Object)
        {
            return false;
        }
        output = static_cast<std::uint64_t>(document_->nodes[index_].count);
        return true;
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool tryGetIndex(std::uint64_t index, JsonValue& output, Checkpoint checkpoint = {}) const
    {
        if (kind() != JsonKind::Array || index >= document_->nodes[index_].count)
        {
            return false;
        }
        auto child = document_->nodes[index_].first;
        while (index-- != 0)
        {
            checkpoint(1);
            child = document_->nodes[child].next;
        }
        output = JsonValue(document_, child);
        return true;
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool tryGetKey(std::uint64_t index, std::string_view& output, Checkpoint checkpoint = {}) const
    {
        if (kind() != JsonKind::Object || index >= document_->nodes[index_].count)
        {
            return false;
        }
        auto child = document_->nodes[index_].first;
        while (index-- != 0)
        {
            checkpoint(1);
            child = document_->nodes[child].next;
        }
        output = document_->nodes[child].key;
        return true;
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool tryGetMember(std::string_view key, JsonValue& output, Checkpoint checkpoint = {}) const
    {
        if (kind() != JsonKind::Object)
        {
            return false;
        }
        for (auto child = document_->nodes[index_].first; child != json_detail::kAbsent;
             child = document_->nodes[child].next)
        {
            checkpoint(static_cast<std::uint64_t>(document_->nodes[child].key.size()) + 1);
            if (document_->nodes[child].key == key)
            {
                output = JsonValue(document_, child);
                return true;
            }
        }
        return false;
    }

    template <class Integer, class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool tryGetInteger(Integer& output, Checkpoint checkpoint = {}) const
    {
        if (kind() != JsonKind::Number)
        {
            return false;
        }
        static_assert(std::is_integral_v<Integer> && !std::is_same_v<Integer, bool> && sizeof(Integer) <= 8);
        const auto& node = document_->nodes[index_];
        const std::string_view text = node.text;
        if (text.empty())
        {
            return false;
        }
        if (node.numberForm != json_detail::NumberForm::Decimal)
        {
            const auto length = text.size() - (text.front() == '-' ? 1U : 0U);
            constexpr auto maxDigits = std::numeric_limits<std::uint64_t>::digits10 + 1;
            // Both forms lack an exponent. Account for every byte after the sign,
            // including when the grammar already proves conversion impossible.
            if (length > maxDigits)
            {
                for (auto remaining = length; remaining != 0;)
                {
                    const auto block = std::min<std::size_t>(remaining, 256);
                    checkpoint(static_cast<std::uint64_t>(block));
                    remaining -= block;
                }
                return false;
            }
            checkpoint(static_cast<std::uint64_t>(length));
            if (node.numberForm == json_detail::NumberForm::NonIntegral)
            {
                return false;
            }
            if constexpr (std::is_unsigned_v<Integer>)
            {
                if (text == "-0")
                {
                    output = 0;
                    return true;
                }
            }
            const auto end = text.data() + text.size();
            using Parsed = std::conditional_t<std::is_signed_v<Integer>, std::int64_t, std::uint64_t>;
            Parsed value{};
            const auto parsed = std::from_chars(text.data(), end, value);
            if (parsed.ec != std::errc{} || parsed.ptr != end || value < std::numeric_limits<Integer>::min() ||
                value > std::numeric_limits<Integer>::max())
            {
                return false;
            }
            output = static_cast<Integer>(value);
            return true;
        }
        const auto decimal =
            text.size() >= 512
                ? parsing_detail::scanDecimal<parsing_detail::DecimalUse::ValidatedJsonInteger>(text, checkpoint)
                : parsing_detail::scanDecimal(text, checkpoint);
        if (!decimal)
        {
            return false;
        }
        if (decimal->zero)
        {
            output = 0;
            return true;
        }
        if (decimal->lastExponent < 0 || decimal->exponent > 19)
        {
            return false;
        }
        std::uint64_t magnitude = 0;
        auto position = decimal->first;
        for (std::int32_t ordinal = 0; ordinal <= decimal->exponent; ++ordinal)
        {
            if (position <= decimal->last && decimal->digits[position] == '.')
            {
                ++position;
            }
            const auto digit =
                position <= decimal->last ? static_cast<unsigned>(decimal->digits[position++] - '0') : 0U;
            // The first 19 decimal digits always fit in uint64_t.
            if (ordinal == 19 && magnitude > (std::numeric_limits<std::uint64_t>::max() - digit) / 10)
            {
                return false;
            }
            magnitude = magnitude * 10 + digit;
        }
        constexpr auto maximum = static_cast<std::uint64_t>(std::numeric_limits<Integer>::max());
        if constexpr (std::is_signed_v<Integer>)
        {
            if (decimal->negative && magnitude == maximum + 1)
            {
                output = std::numeric_limits<Integer>::min();
                return true;
            }
        }
        else if (decimal->negative)
        {
            return false;
        }
        if (magnitude > maximum)
        {
            return false;
        }
        const auto value = static_cast<Integer>(magnitude);
        output = decimal->negative ? static_cast<Integer>(-value) : value;
        return true;
    }

    template <class Float, class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool tryGetFloat(Float& output, Checkpoint checkpoint = {}) const
    {
        if (kind() != JsonKind::Number)
        {
            return false;
        }
        const auto parsed = parseFloat<Float>(document_->nodes[index_].text, checkpoint);
        if (!parsed || !std::isfinite(*parsed))
        {
            return false;
        }
        output = *parsed;
        return true;
    }

    [[nodiscard]] const json_detail::Document* document() const noexcept
    {
        return document_.get();
    }

    [[nodiscard]] std::size_t index() const noexcept
    {
        return index_;
    }

    [[nodiscard]] std::pmr::memory_resource* resource() const noexcept
    {
        return document_ ? document_->nodes.resource() : nullptr;
    }

    [[nodiscard]] std::size_t snapshotSize() const noexcept
    {
        if (!document_)
        {
            return 0;
        }
        // Builders append descendants in preorder. The first following sibling
        // of this node or an ancestor ends the visible subtree's contiguous span.
        for (auto node = index_; node != json_detail::kAbsent; node = document_->nodes[node].parent)
        {
            const auto next = document_->nodes[node].next;
            if (next != json_detail::kAbsent)
            {
                return next - index_;
            }
        }
        return document_->nodes.size() - index_;
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] JsonValue cloneTo(std::pmr::memory_resource* memory, Checkpoint checkpoint = {}) const;

private:
    std::shared_ptr<const json_detail::Document> document_;
    std::size_t index_ = 0;
};

[[nodiscard]] inline JsonValue jsonFromBool(bool value, std::pmr::memory_resource* memory)
{
    auto document = json_detail::document(memory);
    document->append();
    document->nodes[0].kind = JsonKind::Bool;
    document->nodes[0].boolean = value;
    return JsonValue(std::move(document), 0);
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] std::expected<JsonValue, ParseError>
jsonFromString(std::string_view value, std::pmr::memory_resource* memory, Checkpoint checkpoint = {})
{
    checkpoint(static_cast<std::uint64_t>(value.size()));
    if (!unicode::isValidUtf8(value))
    {
        return std::unexpected(ParseError::InvalidArgument);
    }
    auto document = json_detail::document(memory);
    document->append();
    document->nodes[0].kind = JsonKind::String;
    document->nodes[0].text.assign(value);
    return JsonValue(std::move(document), 0);
}

template <class Number>
[[nodiscard]] std::expected<JsonValue, ParseError> jsonFromNumber(Number value, std::pmr::memory_resource* memory)
{
    static_assert(std::is_arithmetic_v<Number> && !std::is_same_v<Number, bool>);
    if constexpr (std::is_floating_point_v<Number>)
    {
        if (!std::isfinite(value))
        {
            return std::unexpected(ParseError::OutOfRange);
        }
    }
    std::array<char, 128> buffer{};
    const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    if (converted.ec != std::errc{})
    {
        return std::unexpected(ParseError::InternalFailure);
    }
    auto document = json_detail::document(memory);
    document->append();
    document->nodes[0].kind = JsonKind::Number;
    if constexpr (std::is_integral_v<Number>)
    {
        document->nodes[0].numberForm = json_detail::NumberForm::Integer;
    }
    document->nodes[0].text.assign(buffer.data(), converted.ptr);
    return JsonValue(std::move(document), 0);
}

namespace json_detail
{
// Every copied value occupies at least one node. Zero means the subtree end
// would require walking ancestors outside the selected value.
[[nodiscard]] inline std::size_t knownCopySize(const JsonValue& value) noexcept
{
    const auto* source = value.document();
    if (source == nullptr)
    {
        return 1;
    }

    const auto index = value.index();
    const auto& node = source->nodes[index];
    if (node.first == kAbsent)
    {
        return 1;
    }
    if (node.next != kAbsent)
    {
        return node.next - index;
    }
    if (index == 0 || node.parent == 0)
    {
        return source->nodes.size() - index;
    }
    return 0;
}

[[nodiscard]] inline std::size_t constructionCapacity(std::span<const JsonValue> values, std::size_t maximum) noexcept
{
    // Bound the extra reads before the next cancellation point.
    constexpr std::size_t kMaximumLookahead = 64;
    if (values.size() > kMaximumLookahead)
    {
        return 0;
    }

    std::size_t total = 1;
    for (const auto& value : values)
    {
        const auto count = knownCopySize(value);
        if (count == 0 || count > maximum - total)
        {
            return 0;
        }
        total += count;
    }
    return total;
}

[[nodiscard]] inline bool validSmallObjectKeys(std::span<const std::string_view> names) noexcept
{
    constexpr std::size_t kMaximumKeys = 16;
    constexpr std::size_t kMaximumKeyBytes = 64;
    if (names.size() > kMaximumKeys)
    {
        return false;
    }

    for (auto key = names.begin(); key != names.end(); ++key)
    {
        if (key->size() > kMaximumKeyBytes || !unicode::isValidUtf8(*key) || std::find(names.begin(), key, *key) != key)
        {
            return false;
        }
    }
    return true;
}

template <class Checkpoint>
void appendValue(Document& target,
                 std::size_t parent,
                 const JsonValue& value,
                 std::string_view key,
                 Checkpoint checkpoint,
                 std::size_t plannedCapacity)
{
    checkpoint(static_cast<std::uint64_t>(key.size()) + 1);
    target.nodes.prepareCopy(plannedCapacity);

    const auto root = target.append(parent);
    target.nodes[root].key.assign(key);
    if (value.document() == nullptr)
    {
        return;
    }
    const auto& nodes = value.document()->nodes;
    const auto copy = [&](std::size_t from, std::size_t to)
    {
        checkpoint(static_cast<std::uint64_t>(nodes[from].text.size()));
        target.nodes[to].kind = nodes[from].kind;
        target.nodes[to].boolean = nodes[from].boolean;
        target.nodes[to].numberForm = nodes[from].numberForm;
        target.nodes[to].text = nodes[from].text;
    };
    const auto sourceRoot = value.index();
    copy(sourceRoot, root);
    if (nodes[sourceRoot].first == kAbsent)
    {
        return;
    }

    // Nodes are appended in preorder. The first node outside this subtree
    // belongs to an earlier ancestor. Within the subtree each parent was
    // copied at the same relative index.
    const auto end = nodes.size();
    for (auto from = sourceRoot + 1; from < end; ++from)
    {
        const auto parent = nodes[from].parent;
        if (parent < sourceRoot || parent == kAbsent)
        {
            break;
        }
        const auto to = target.append(root + (parent - sourceRoot));

        checkpoint(static_cast<std::uint64_t>(nodes[from].key.size()) + 1);
        copy(from, to);
        target.nodes[to].key = nodes[from].key;
    }
}
}

template <class Checkpoint> JsonValue JsonValue::cloneTo(std::pmr::memory_resource* memory, Checkpoint checkpoint) const
{
    if (!document_ || resource() == memory)
    {
        return *this;
    }
    auto copy = json_detail::document(memory);
    json_detail::appendValue(*copy, json_detail::kAbsent, *this, {}, checkpoint, json_detail::knownCopySize(*this));
    return JsonValue(std::move(copy), 0);
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] JsonValue
jsonArray(std::span<const JsonValue> values, std::pmr::memory_resource* memory, Checkpoint checkpoint = {})
{
    auto document = json_detail::document(memory);
    document->append();
    document->nodes[0].kind = JsonKind::Array;

    const auto capacity = json_detail::constructionCapacity(values, document->nodes.max_size());
    for (const auto& value : values)
    {
        json_detail::appendValue(*document, 0, value, {}, checkpoint, capacity);
    }
    return JsonValue(std::move(document), 0);
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] std::expected<JsonValue, ParseError> jsonObject(std::span<const std::string_view> names,
                                                              std::span<const JsonValue> values,
                                                              std::pmr::memory_resource* memory,
                                                              Checkpoint checkpoint = {})
{
    if (names.size() != values.size())
    {
        return std::unexpected(ParseError::InvalidArgument);
    }
    const bool keysVerified = json_detail::validSmallObjectKeys(names);
    std::optional<std::pmr::unordered_set<std::string_view>> keys;
    if (!keysVerified)
    {
        keys.emplace(memory);
    }

    auto document = json_detail::document(memory);
    document->append();
    document->nodes[0].kind = JsonKind::Object;

    const auto capacity = keysVerified ? json_detail::constructionCapacity(values, document->nodes.max_size()) : 0;
    for (std::size_t index = 0; index < names.size(); ++index)
    {
        checkpoint(static_cast<std::uint64_t>(names[index].size()) + 1);
        if (keys && (!unicode::isValidUtf8(names[index]) || !keys->insert(names[index]).second))
        {
            return std::unexpected(ParseError::InvalidArgument);
        }
        json_detail::appendValue(*document, 0, values[index], names[index], checkpoint, capacity);
    }
    return JsonValue(std::move(document), 0);
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] std::expected<JsonValue, ParseError>
parseJson(std::string_view text, std::pmr::memory_resource* memory, Checkpoint checkpoint = {})
{
    checkpoint(static_cast<std::uint64_t>(text.size()));
    if (!unicode::isValidUtf8(text))
    {
        return std::unexpected(ParseError::InvalidText);
    }
    auto document = json_detail::document(memory);

    struct Frame
    {
        std::size_t node;
        std::uint8_t phase = 0;
    };

    std::pmr::vector<Frame> stack(memory);
    std::pmr::unordered_set<std::size_t, json_detail::KeyHash, json_detail::KeyEqual> keys(
        0, json_detail::KeyHash{document.get()}, json_detail::KeyEqual{document.get()}, memory);
    std::size_t position = 0;
    const auto value = [&](std::size_t parent, std::pmr::string key) -> bool
    {
        json_detail::whitespace(text, position, checkpoint);
        if (position == text.size())
        {
            return false;
        }
        checkpoint(1);
        const auto index = document->append(parent);
        document->nodes[index].key = std::move(key);
        if (parent != json_detail::kAbsent && document->nodes[parent].kind == JsonKind::Object &&
            !keys.insert(index).second)
        {
            return false;
        }
        auto& node = document->nodes[index];
        const char token = text[position];
        const auto literal = [&](std::string_view spelling, JsonKind kind, bool boolean)
        {
            if (!text.substr(position).starts_with(spelling))
            {
                return false;
            }
            position += spelling.size();
            node.kind = kind;
            node.boolean = boolean;
            return true;
        };
        switch (token)
        {
        case '[':
        case '{':
            ++position;
            node.kind = token == '[' ? JsonKind::Array : JsonKind::Object;
            stack.push_back({index});
            return true;
        case '"':
            node.kind = JsonKind::String;
            return json_detail::string(text, position, node.text, checkpoint);
        case 't':
            return literal("true", JsonKind::Bool, true);
        case 'f':
            return literal("false", JsonKind::Bool, false);
        case 'n':
            return literal("null", JsonKind::Null, false);
        default:
            break;
        }
        const auto first = position;
        if (!json_detail::number(text, position, node.numberForm, checkpoint))
        {
            return false;
        }
        node.kind = JsonKind::Number;
        node.text.assign(text.substr(first, position - first));
        return true;
    };
    if (!value(json_detail::kAbsent, std::pmr::string(memory)))
    {
        return std::unexpected(ParseError::InvalidText);
    }
    while (!stack.empty())
    {
        json_detail::whitespace(text, position, checkpoint);
        if (position == text.size())
        {
            return std::unexpected(ParseError::InvalidText);
        }
        const auto parent = stack.back().node;
        const bool object = document->nodes[parent].kind == JsonKind::Object;
        const char close = object ? '}' : ']';
        if (text[position] == close && stack.back().phase != 2)
        {
            ++position;
            stack.pop_back();
            continue;
        }
        if (stack.back().phase == 1)
        {
            if (text[position++] != ',')
            {
                return std::unexpected(ParseError::InvalidText);
            }
            stack.back().phase = 2;
            continue;
        }
        std::pmr::string key(memory);
        if (object)
        {
            if (!json_detail::string(text, position, key, checkpoint))
            {
                return std::unexpected(ParseError::InvalidText);
            }
            json_detail::whitespace(text, position, checkpoint);
            if (position == text.size() || text[position++] != ':')
            {
                return std::unexpected(ParseError::InvalidText);
            }
        }
        stack.back().phase = 1;
        if (!value(parent, std::move(key)))
        {
            return std::unexpected(ParseError::InvalidText);
        }
    }
    json_detail::whitespace(text, position, checkpoint);
    if (position != text.size())
    {
        return std::unexpected(ParseError::InvalidText);
    }
    return JsonValue(std::move(document), 0);
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] std::pmr::string
jsonText(const JsonValue& value, std::pmr::memory_resource* memory, Checkpoint checkpoint = {})
{
    std::pmr::string output(memory);
    if (value.document() == nullptr)
    {
        output = "null";
        return output;
    }
    const auto& nodes = value.document()->nodes;

    struct Frame
    {
        std::size_t node;
        std::size_t next = json_detail::kAbsent;
        bool opened = false;
        bool first = true;
    };

    std::pmr::vector<Frame> stack(memory);
    stack.push_back({value.index()});
    while (!stack.empty())
    {
        auto& frame = stack.back();
        const auto& node = nodes[frame.node];
        checkpoint(1);
        if (!frame.opened)
        {
            switch (node.kind)
            {
            case JsonKind::Null:
                output.append("null");
                stack.pop_back();
                continue;
            case JsonKind::Bool:
                output.append(node.boolean ? "true" : "false");
                stack.pop_back();
                continue;
            case JsonKind::Number:
                checkpoint(static_cast<std::uint64_t>(node.text.size()));
                output.append(node.text);
                stack.pop_back();
                continue;
            case JsonKind::String:
                checkpoint(static_cast<std::uint64_t>(node.text.size()));
                json_detail::quote(node.text, output);
                stack.pop_back();
                continue;
            case JsonKind::Array:
            case JsonKind::Object:
                output.push_back(node.kind == JsonKind::Object ? '{' : '[');
                frame.opened = true;
                frame.next = node.first;
                break;
            }
        }
        if (frame.next == json_detail::kAbsent)
        {
            output.push_back(node.kind == JsonKind::Object ? '}' : ']');
            stack.pop_back();
            continue;
        }
        if (!frame.first)
        {
            output.push_back(',');
        }
        frame.first = false;
        const auto child = frame.next;
        frame.next = nodes[child].next;
        if (node.kind == JsonKind::Object)
        {
            checkpoint(static_cast<std::uint64_t>(nodes[child].key.size()));
            json_detail::quote(nodes[child].key, output);
            output.push_back(':');
        }
        stack.push_back({child});
    }
    return output;
}
}
