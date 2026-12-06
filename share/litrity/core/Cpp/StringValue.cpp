#include "Cpp/StringValue.h"
#include "Cpp/ScalarRuntime.h"
#include "Runtime/UnicodeCore.h"

#include <array>
#include <bit>

namespace litrity::cpp_runtime
{

CodepointProjection String::checkedCodepointContinuations(Invocation& invocation,
                                                          MemoryDomain& memory,
                                                          std::uint64_t frameBytes) const noexcept
{
    const auto status = invocation.enter(frameBytes);
    if (status != DiagnosticCode::None)
    {
        if (status == DiagnosticCode::CallDepthExceeded)
        {
            return CodepointProjection::DepthLimit;
        }
        return status == DiagnosticCode::ApiInvalidArgument ? CodepointProjection::InvalidLimits
                                                            : CodepointProjection::StackLimit;
    }
    invocation.leave(frameBytes);
    if (!hasCloneCapacity(1))
    {
        return CodepointProjection::OwnerLimit;
    }
    if (!hasCloneCapacity(2))
    {
        return CodepointProjection::ViewLimit;
    }
    const auto bytes = view();
    const auto local = inlineCodepointLength();
    const auto scalars = local ? *local : unicode::countUtf8Scalars(bytes);
    if (!memory.valid())
    {
        return CodepointProjection::ViewEnd;
    }
    if (!memory.valid())
    {
        return CodepointProjection::OwnerEnd;
    }
    return static_cast<CodepointProjection>(bytes.size() - scalars);
}

// The decimal buffer cannot donate heap padding. Size and fill the final string directly.
std::expected<void, DiagnosticCode>
String::assignDecimalSuffix(MemoryDomain& memory, const DecimalBuffer& digits, const String& suffix) noexcept
{
    const auto prefix = digits.view();
    const auto suffixSize = suffix.view().size();
    if (suffixSize > std::numeric_limits<std::size_t>::max() - prefix.size())
    {
        return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
    }
    bool copied = false;
    auto result = String::create(memory,
                                 prefix.size() + suffixSize,
                                 [&](std::span<char> output) noexcept
                                 {
                                     const auto tail = suffix.view();
                                     if (tail.size() == suffixSize)
                                     {
                                         const auto middle = std::ranges::copy(prefix, output.begin()).out;
                                         std::ranges::copy(tail, middle);
                                         copied = true;
                                     }
                                 });
    if (!result)
    {
        return std::unexpected(result.error());
    }
    if (!copied)
    {
        return std::unexpected(DiagnosticCode::InternalFailure);
    }
    *this = std::move(*result);
    return {};
}

std::expected<bool, DiagnosticCode> String::growOwnedForAppend(MemoryDomain& memory, const String& suffix) noexcept
{
    if (!memory.permitsBoundedLocalReserve())
    {
        return false;
    }
    const auto& header = *storage_.shared.header;
    const auto used = storage_.shared.size;
    const auto added = suffix.view().size();
    constexpr auto maximum = std::numeric_limits<std::size_t>::max();
    if (header.references != 1 || header.memory != &memory || added > used || added <= header.bytes.size() - used ||
        added > maximum - sizeof(Header) - used)
    {
        return false;
    }
    const auto size = used + added;
    const auto exact = MemoryDomain::allocationBytes(sizeof(Header) + size);
    constexpr auto block = MemoryDomain::kMaximumCachedBytes;
    const auto spare = exact <= block ? std::bit_ceil(exact) - exact : (block - exact % block) % block;
    if (spare == 0 || spare > maximum - exact)
    {
        return false;
    }
    // Small buffers grow through reusable size classes. Beyond the largest
    // cache block, bound unused space while avoiding a new allocation at every append.
    // Read both operands after allocation and keep the prefix alive through self-append.
    auto grown = createWithCapacity(memory,
                                    size,
                                    exact + spare - sizeof(Header),
                                    [&](std::span<char> output) noexcept
                                    {
                                        const auto middle = std::ranges::copy(view(), output.begin()).out;
                                        std::ranges::copy(suffix.view(), middle);
                                    });
    if (!grown)
    {
        // An optional reserve cannot turn a fitting exact-size append into an error.
        if (grown.error() == DiagnosticCode::OutOfMemory || grown.error() == DiagnosticCode::ResourceLimitExceeded)
        {
            return false;
        }
        return std::unexpected(grown.error());
    }
    *this = std::move(*grown);
    return true;
}

template <Integer Wide> void String::formatWideInteger(Wide value) noexcept
{
    static_assert(std::numeric_limits<Wide>::digits10 + 1 + std::is_signed_v<Wide> <= kInlineCapacity);
    if constexpr (sizeof(Wide) == sizeof(std::uint32_t))
    {
        const bool negative = std::cmp_less(value, 0);
        const auto bits = static_cast<std::uint32_t>(value);
        const auto magnitude = negative ? 0U - bits : bits;
        if (magnitude >= 100000000U)
        {
            static constexpr auto pairs = []
            {
                std::array<std::array<char, 2>, 100> digits{};
                for (unsigned number = 0; number < digits.size(); ++number)
                {
                    digits[number] = {static_cast<char>('0' + number / 10), static_cast<char>('0' + number % 10)};
                }
                return digits;
            }();
            auto* next = storage_.small.bytes;
            if (negative)
            {
                *next++ = '-';
            }
            const auto leading = magnitude / 100000000U;
            if (leading >= 10)
            {
                *next++ = pairs[leading][0];
            }
            *next++ = pairs[leading][1];
            // Fixed-width pairs retain interior zeroes, including at signed extrema.
            for (const auto pair :
                 {magnitude / 1000000U % 100U, magnitude / 10000U % 100U, magnitude / 100U % 100U, magnitude % 100U})
            {
                next = std::copy_n(pairs[pair].data(), 2, next);
            }
            storage_.small.setAsciiSize(static_cast<std::size_t>(next - storage_.small.bytes));
            return;
        }
    }
    const auto converted = std::to_chars(storage_.small.bytes, storage_.small.bytes + kInlineCapacity, value);
    storage_.small.setAsciiSize(static_cast<std::size_t>(converted.ptr - storage_.small.bytes));
}

template void String::formatWideInteger(std::int32_t) noexcept;
template void String::formatWideInteger(std::uint32_t) noexcept;
template void String::formatWideInteger(std::int64_t) noexcept;
template void String::formatWideInteger(std::uint64_t) noexcept;

void String::releaseOwned(Header* header, std::uint8_t tag) noexcept
{
    if (--header->references == 0)
    {
        auto* memory = header->memory;
        if (tag == kAdopted)
        {
            auto* adopted = static_cast<AdoptedHeader*>(header);
            std::destroy_at(adopted);
            memory->deallocate(adopted, sizeof(AdoptedHeader), alignof(AdoptedHeader));
            return;
        }
        const auto bytes = sizeof(Header) + header->bytes.size();
        // Idle storage can go straight upstream, or be reused for an array of
        // bytes. Neither transition needs to run a header destructor.
        static_assert(std::is_trivially_destructible_v<Header>);
        if (memory->retireFormatOwner(header, bytes))
        {
            return;
        }
        std::destroy_at(header);
        memory->deallocate(header, bytes, alignof(Header));
    }
}

}
