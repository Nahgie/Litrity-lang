#pragma once

#include <cstddef>
#include <cstdint>

namespace litrity::unicode::component
{
// Private, same-build runtime-component boundary, not a public host/source ABI
// or an on-disk structure. No STL objects or allocator ownership cross it.
inline constexpr std::uint32_t kAbiVersion = 2;
inline constexpr std::uint32_t kUnicodeVersion = 0x00110000;
enum class Kind : std::uint32_t
{
    Casing,
    Normalization,
    Grapheme,
    Count
};
enum class Operation : std::uint32_t
{
    Upper,
    Lower,
    NormalizeNfc,
    NormalizeNfd,
    IsNormalizedNfc,
    IsNormalizedNfd,
    NextGraphemeBoundary,
    GraphemeLength,
    GraphemeRange,
    GraphemeFindFirst,
    GraphemeFindLast,
};
enum class Status : std::uint32_t
{
    Ok,
    InvalidInput,
    OutOfMemory,
    InputTooLarge,
    InternalFailure,
    Unsupported,
    Bounds,
    Overflow,
};

struct Host
{
    void* state;
    void* (*allocate)(void*, std::size_t, std::size_t) noexcept;
    void (*deallocate)(void*, void*, std::size_t, std::size_t) noexcept;
    bool (*write)(void*, const char*, std::size_t) noexcept;
};

struct Request
{
    Operation operation;
    const char* input;
    std::size_t size;
    std::uint64_t argument;
    std::uint64_t count;
    const char* pattern;
    std::size_t patternSize;
};

struct Scalars
{
    std::uint64_t first = 0;
    std::uint64_t second = 0;
};

using Invoke = Status (*)(const Request*, const Host*, Scalars*) noexcept;

struct Api
{
    std::uint32_t size;
    std::uint32_t abiVersion;
    std::uint32_t unicodeVersion;
    Kind kind;
    Invoke invoke;
};

using GetApi = const Api* (*)() noexcept;
[[nodiscard]] const Api* casingApi() noexcept;
[[nodiscard]] const Api* normalizationApi() noexcept;
[[nodiscard]] const Api* graphemeApi() noexcept;
inline constexpr const char* kEntryName = "litrity_unicode_component";

constexpr Kind kindFor(Operation operation) noexcept
{
    switch (operation)
    {
    case Operation::Upper:
    case Operation::Lower:
        return Kind::Casing;
    case Operation::NormalizeNfc:
    case Operation::NormalizeNfd:
    case Operation::IsNormalizedNfc:
    case Operation::IsNormalizedNfd:
        return Kind::Normalization;
    case Operation::NextGraphemeBoundary:
    case Operation::GraphemeLength:
    case Operation::GraphemeRange:
    case Operation::GraphemeFindFirst:
    case Operation::GraphemeFindLast:
        return Kind::Grapheme;
    }
    return Kind::Count;
}
}
