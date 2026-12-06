#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace litrity
{
enum class JsonKind : std::uint8_t
{
    Null,
    Boolean,
    Number,
    String,
    Object,
    Array
};
enum class JsonError : std::uint8_t
{
    Invalid,
    ResourceLimit,
    OutOfMemory
};
using JsonId = std::uint32_t;
inline constexpr JsonId kNoJson = static_cast<JsonId>(-1);
inline constexpr JsonId kAmbiguousJson = static_cast<JsonId>(-2);

struct JsonLimits
{
    std::uint32_t maximumBytes = std::uint64_t{8} * std::uint64_t{1024} * 1024U;
    std::uint32_t maximumNodes = 262144;
    std::uint32_t maximumDepth = 64;
};

// Borrows the immutable input until destruction; indices survive vector/string
// growth and document moves. Unescaped strings borrow input spans; escaped strings
// share one decoded buffer, never per-node heaps.
class JsonDocument
{
public:
    JsonDocument(const JsonDocument&) = delete;
    JsonDocument& operator=(const JsonDocument&) = delete;
    JsonDocument(JsonDocument&&) noexcept = default;
    JsonDocument& operator=(JsonDocument&&) noexcept = default;
    [[nodiscard]] static std::expected<JsonDocument, JsonError> parse(std::string_view input,
                                                                      JsonLimits limits = {}) noexcept;
    [[nodiscard]] bool is(JsonId id, JsonKind kind) const noexcept;
    [[nodiscard]] JsonId member(JsonId object, std::string_view key) const noexcept;
    [[nodiscard]] JsonId first(JsonId container) const noexcept;
    [[nodiscard]] JsonId next(JsonId container, JsonId child) const noexcept;
    [[nodiscard]] std::string_view string(JsonId id) const noexcept;
    [[nodiscard]] std::string_view raw(JsonId id) const noexcept;
    [[nodiscard]] std::optional<std::int32_t> integer(JsonId id) const noexcept;

private:
    friend struct JsonParser;

    struct Node
    {
        JsonKind kind{};
        bool borrowedString = false;
        std::uint32_t begin = 0;
        std::uint32_t end = 0;
        std::uint32_t textBegin = 0;
        std::uint32_t textSize = 0;
        JsonId next = 0;
    };

    explicit JsonDocument(std::string_view input) noexcept
        : input_(input)
    {
    }

    std::string_view input_;
    std::vector<Node> nodes_;
    std::string strings_;
};

// Input must be UTF-8. Allocation exceptions are contained by the message boundary.
void appendJsonString(std::string& output, std::string_view value);
} // namespace litrity
