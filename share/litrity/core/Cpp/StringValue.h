#pragma once

#include "Cpp/MemoryDomain.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <concepts>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace litrity::cpp_runtime
{

// A checked projection can return a complete scalar result in one register.
// Valid UTF-8 has at most three continuation bytes per scalar, so even a
// maximum-size string cannot produce any of the reserved failure values.
enum class CodepointProjection : std::uint64_t
{
    OwnerLimit = std::numeric_limits<std::uint64_t>::max() - 6,
    ViewLimit,
    ViewEnd,
    OwnerEnd,
    InvalidLimits,
    DepthLimit,
    StackLimit,
};

// Immutable UTF-8, validated by producers. Thread-confined generated functions
// cannot publish owners to another executor: no atomic RC traffic is needed.
// Synchronous generators and caller-pumped tasks keep this serialized ownership.
// Physical worker publication requires independent storage or synchronized RC.
class String
{
    union Storage;

public:
    static constexpr std::size_t kInlineCapacity = 22;

    // Owns decimal bytes across an allocating join, independently of its destination.
    class DecimalBuffer
    {
    public:
        DecimalBuffer(const DecimalBuffer&) = delete;
        DecimalBuffer& operator=(const DecimalBuffer&) = delete;

        template <Integer T>
        explicit DecimalBuffer(T number) noexcept
            : size_(write(bytes_, number))
        {
        }

        [[nodiscard]] std::string_view view() const noexcept
        {
            return {bytes_, size_};
        }

    private:
        friend class String;

        template <Integer T> static std::size_t write(char (&bytes)[kInlineCapacity], T number) noexcept
        {
            static_assert(std::numeric_limits<T>::digits10 + 1 + std::is_signed_v<T> <= kInlineCapacity);
            return static_cast<std::size_t>(std::to_chars(bytes, bytes + kInlineCapacity, number).ptr - bytes);
        }

        char bytes_[kInlineCapacity];
        std::size_t size_;
    };

    template <typename Snapshot>
    [[nodiscard]] std::expected<void, DiagnosticCode> snapshotWorker(Snapshot& snapshot) noexcept
    {
        if ((storage_.small.tag == kShared || storage_.small.tag == kAdopted) &&
            storage_.shared.header->memory != &snapshot.memory)
        {
            auto copied = copy(snapshot.memory, view());
            if (!copied)
            {
                return std::unexpected(copied.error());
            }
            *this = std::move(*copied);
        }
        return {};
    }

    String() noexcept = default;
    String(const String&) = delete;
    String& operator=(const String&) = delete;

    // Compiler-owned final-storage construction. Integer to_chars has enough
    // room for every admitted decimal value, including signed minima, so it is
    // total and cannot allocate or call out. The ordinary factory retains its
    // diagnostic-bearing interface for callers that materialize a temporary.
    template <Integer T> explicit String(std::in_place_type_t<T>, T value) noexcept
    {
        writeFreshInteger(value);
    }

    // Count consecutive unsigned magnitudes ending at high. The caller proves
    // that the interval does not cross zero or wrap at the integer width.
    template <std::size_t Count> [[nodiscard]] static constexpr unsigned decimalIntervalBytes(std::uint64_t high)
    {
        static_assert(Count > 0 && Count <= 32);
        // A byte-sized magnitude needs at most three digits. Cache all
        // boundary contributions in one byte per upper endpoint.
        if (high <= std::numeric_limits<std::uint8_t>::max())
        {
            static constexpr auto widths = []
            {
                std::array<std::uint8_t, 256> result{};
                for (unsigned end = 0; end < result.size(); ++end)
                {
                    const auto above = [end](unsigned power)
                    {
                        return end < power ? 0U : std::min(static_cast<unsigned>(Count), end - power + 1);
                    };
                    result[end] = static_cast<std::uint8_t>(Count + above(10) + above(100));
                }
                return result;
            }();
            return widths[static_cast<std::size_t>(high)];
        }
        const auto above = [high](std::uint64_t threshold)
        {
            return high < threshold ? 0U : static_cast<unsigned>(std::min<std::uint64_t>(Count, high - threshold + 1));
        };
        if (high < 1000U)
        {
            return static_cast<unsigned>(Count) * 3U;
        }
        static constexpr auto powers = []
        {
            std::array<std::uint64_t, std::numeric_limits<std::uint64_t>::digits10 + 1> result{1};
            for (std::size_t i = 1; i < result.size(); ++i)
            {
                result[i] = result[i - 1] * 10U;
            }
            return result;
        }();
        static constexpr auto exponents = []
        {
            std::array<unsigned char, std::numeric_limits<std::uint64_t>::digits + 1> result{};
            for (unsigned i = 1; i < powers.size(); ++i)
            {
                result[std::bit_width(powers[i])] = static_cast<unsigned char>(i);
            }
            for (std::size_t i = 1; i < result.size(); ++i)
            {
                result[i] = std::max(result[i], result[i - 1]);
            }
            return result;
        }();
        // The highest decimal power in this bit-width bucket may lie above high.
        // A 32-value interval here can cross only the selected decimal power.
        const unsigned bucket = exponents[std::bit_width(high)];
        const unsigned exponent = bucket - (high < powers[bucket]);
        return static_cast<unsigned>(Count) * exponent + above(powers[exponent]);
    }

    // The source adds [0, Count) in wrapping i32 before formatting each value.
    template <unsigned Count>
    [[nodiscard]] static constexpr unsigned decimalI32IntervalBytes(std::int32_t first) noexcept
    {
        static_assert(Count > 0 && Count <= 32);
        const auto start = static_cast<std::uint32_t>(first);
        if (start <= 1000U - Count) [[likely]]
        {
            return smallDecimalBytes<Count>(static_cast<unsigned>(start));
        }
        constexpr auto lastStart = static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()) - (Count - 1U);
        if (start <= lastStart)
        {
            return decimalI32UpperBytes<Count>(start);
        }
        if (first >= 0)
        {
            // Both ends of the signed wrap have ten digits. Only the minus signs vary.
            return 10U * Count + (start - lastStart);
        }
        const std::uint32_t magnitude = 0U - start;
        if (magnitude >= Count)
        {
            const auto low = magnitude - (Count - 1U);
            if (low <= 1000U - Count)
            {
                return Count + smallDecimalBytes<Count>(static_cast<unsigned>(low));
            }
            return Count + decimalI32UpperBytes<Count>(low);
        }
        // Crossing zero leaves only one- or two-digit magnitudes on either side.
        const auto negative = static_cast<unsigned>(magnitude);
        return Count + negative + (std::max(negative, 9U) - 9U) + (std::max(Count - negative, 10U) - 10U);
    }

    // A closed integer append followed by a byte-length sum observes only these
    // inline strings. The caller has admitted the frame and its storage policy.
    template <std::size_t Count, Integer Counter, Integer Sum, bool Consecutive = false, typename Map>
    [[nodiscard]] static Sum localDecimalByteSum(Sum initial, Map map) noexcept
    {
        static_assert(Count > 0 && Count <= 32 && sizeof(std::array<String, Count>) <= 1024);
        using Unsigned = std::make_unsigned_t<Sum>;
        const auto decimalWidth = [](auto value) noexcept
        {
            using Magnitude = std::make_unsigned_t<decltype(+value)>;
            const bool negative = value < 0;
            const auto bits = static_cast<Magnitude>(value);
            auto magnitude = negative ? Magnitude{0} - bits : bits;
            unsigned width = 1U + negative;
            while (magnitude >= 1000U)
            {
                magnitude /= 1000U;
                width += 3U;
            }
            return width + (magnitude >= 10U) + (magnitude >= 100U);
        };
        auto sum = static_cast<Unsigned>(initial);
        if constexpr (Consecutive && Count > 1)
        {
            const auto first = map(Counter{0});
            if constexpr (std::same_as<std::remove_cv_t<decltype(first)>, std::int32_t>)
            {
                return static_cast<Sum>(static_cast<Unsigned>(sum + decimalI32IntervalBytes<Count>(first)));
            }
            const auto last = map(static_cast<Counter>(Count - 1));
            if (first <= last && (first < 0) == (last < 0))
            {
                const bool negative = first < 0;
                const auto high = negative ? std::uint64_t{0} - static_cast<std::uint64_t>(first)
                                           : static_cast<std::uint64_t>(last);
                const auto bytes = Count * negative + decimalIntervalBytes<Count>(high);
                return static_cast<Sum>(static_cast<Unsigned>(sum + bytes));
            }
            sum = static_cast<Unsigned>(sum + decimalWidth(first) + decimalWidth(last));
            for (std::size_t index = 1; index + 1 < Count; ++index)
            {
                sum = static_cast<Unsigned>(sum + decimalWidth(map(static_cast<Counter>(index))));
            }
        }
        else
        {
            for (std::size_t index = 0; index < Count; ++index)
            {
                sum = static_cast<Unsigned>(sum + decimalWidth(map(static_cast<Counter>(index))));
            }
        }
        return static_cast<Sum>(sum);
    }

    // Runtime producers admit only validated UTF-8 slices that fit inline.
    // Keep the bound enforced here as well, so a faulty producer cannot write
    // beyond the final object. Valid construction cannot allocate or call out.
    explicit String(std::in_place_type_t<std::string_view>, std::string_view text) noexcept
    {
        if (text.size() > kInlineCapacity)
        {
            std::terminate();
        }
        storage_.small.copy(text);
    }

    String(String&& other) noexcept
        : storage_(other.storage_)
    {
        std::construct_at(&other.storage_.small, Small::MovedFrom{});
    }

    String& operator=(String&& other) noexcept
    {
        if (this != &other)
        {
            release();
            storage_ = other.storage_;
            std::construct_at(&other.storage_.small, Small::MovedFrom{});
        }
        return *this;
    }

    ~String()
    {
        release();
    }

    // Only static, validated literal storage is admitted by generated producers.
    [[nodiscard]] static String literal(std::string_view text) noexcept
    {
        String result;
        std::construct_at(&result.storage_.literal, Literal{kLiteral, kNonInlineCount, text.data(), text.size()});
        return result;
    }

    [[nodiscard]] std::string_view view() const noexcept
    {
        switch (storage_.small.tag)
        {
        case kLiteral:
            return {storage_.literal.data, storage_.literal.size};
        case kShared:
        case kAdopted:
            return {storage_.shared.header->bytes.data(), storage_.shared.size};
        default:
            return {storage_.small.bytes, storage_.small.tag};
        }
    }

    // A common prefix makes the inline cardinality available without inspecting any payload.
    [[nodiscard]] std::uint8_t inlineScalarCount() const noexcept
    {
        return storage_.small.scalars;
    }

    [[nodiscard]] std::optional<std::uint64_t> inlineCodepointLength() const noexcept
    {
        const auto count = inlineScalarCount();
        return count <= kInlineCapacity ? std::optional<std::uint64_t>{count} : std::nullopt;
    }

    [[nodiscard]] CodepointProjection checkedCodepointContinuations(Invocation& invocation,
                                                                    MemoryDomain& memory,
                                                                    std::uint64_t frameBytes) const noexcept;

    // Fill a fresh inline result directly. A sole nonempty owner must retain its
    // original clone semantics. No allocation or callback can invalidate the views.
    template <class... Parts> [[nodiscard]] bool tryJoinInline(Parts... parts) noexcept
    {
        if (storage_.small.tag != 0)
        {
            return false;
        }
        std::size_t nonempty = 0;
        auto* cursor = storage_.small.bytes;
        auto* const end = cursor + kInlineCapacity;
        const auto append = [&](std::string_view part) noexcept
        {
            if (part.size() > static_cast<std::size_t>(end - cursor))
            {
                return false;
            }
            cursor = std::ranges::copy(part, cursor).out;
            nonempty += !part.empty();
            return true;
        };
        if (!(append(parts) && ...) || nonempty < 2)
        {
            return false;
        }
        storage_.small.setSize(static_cast<std::size_t>(cursor - storage_.small.bytes));
        return true;
    }

    [[nodiscard]] std::expected<void, DiagnosticCode>
    assignDecimalSuffix(MemoryDomain& memory, const DecimalBuffer& digits, const String& suffix) noexcept;

    // Reserve the text fields first. Only convert the decimal once its destination is known.
    template <Integer T, std::same_as<std::string_view>... Parts>
    [[nodiscard]] bool tryJoinBoundedDecimal(T number, Parts... parts) noexcept
    {
        constexpr auto maximumDigits = std::numeric_limits<T>::digits10 + 1 + std::is_signed_v<T>;
        std::size_t available = kInlineCapacity;
        const auto fits = [&](std::string_view part)
        {
            if (part.size() > available)
            {
                return false;
            }
            available -= part.size();
            return true;
        };
        if (storage_.small.tag != 0 || !(fits(parts) && ...))
        {
            return false;
        }
        if (available < maximumDigits)
        {
            const std::size_t signBytes = number < T{};
            if (available <= signBytes)
            {
                return false;
            }
            const auto value = static_cast<std::uint64_t>(number);
            // Unsigned subtraction also represents the signed minimum. The largest
            // ambiguous budget is 19 digits, so every threshold fits in uint64_t.
            const auto magnitude = signBytes ? std::uint64_t{0} - value : value;
            if (magnitude >= kDecimalLimits[available - signBytes])
            {
                return false;
            }
        }
        const auto digits = DecimalBuffer::write(storage_.small.bytes, number);
        auto* cursor = storage_.small.bytes + digits;
        ((cursor = std::ranges::copy(std::string_view{parts}, cursor).out), ...);
        // The decimal prefix is ASCII. Count each suffix in its original view,
        // where a literal's UTF-8 cardinality can be folded at compile time.
        storage_.small.tag = static_cast<std::uint8_t>(cursor - storage_.small.bytes);
        storage_.small.scalars = static_cast<std::uint8_t>(
            (digits + ... + std::ranges::count_if(std::string_view{parts}, Small::startsScalar)));
        return true;
    }

    [[nodiscard]] std::expected<String, DiagnosticCode> clone() const noexcept
    {
        if (storage_.small.tag == kShared || storage_.small.tag == kAdopted)
        {
            auto& count = storage_.shared.header->references;
            if (count == std::numeric_limits<std::size_t>::max())
            {
                return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
            }
            ++count;
        }
        // Build the retained value in the return object. A separate String
        // temporary leaves an empty-owner cleanup call on optimized clone paths.
        std::expected<String, DiagnosticCode> result(std::in_place);
        result->storage_ = storage_;
        return result;
    }

    // Compiler-proven, adjacent readonly projections may omit transient clones
    // only when their original maximum simultaneous retains cannot overflow.
    // This query changes no ownership. A single-retain failure is exactly the
    // clone() ResourceLimitExceeded case. Multi-retain failures must still try
    // the original clones in order to preserve their distinct failure/cleanup.
    [[nodiscard]] bool hasCloneCapacity(std::size_t count) const noexcept
    {
        return (storage_.small.tag != kShared && storage_.small.tag != kAdopted) ||
               storage_.shared.header->references <= std::numeric_limits<std::size_t>::max() - count;
    }

    // Inline bytes and compiler-validated static literals own no domain storage.
    // Factory validation must reject a deleter tied to a shorter-lived domain.
    [[nodiscard]] bool ownsStorage(const MemoryDomain& memory) const noexcept
    {
        return (storage_.small.tag != kShared && storage_.small.tag != kAdopted) ||
               storage_.shared.header->memory == &memory;
    }

    [[nodiscard]] std::expected<String, DiagnosticCode> cloneTo(MemoryDomain& memory) const noexcept
    {
        if ((storage_.small.tag == kShared || storage_.small.tag == kAdopted) &&
            storage_.shared.header->memory != &memory)
        {
            // A foreign domain need not outlive the destination. Copy its valid
            // bytes once instead of retaining a deleter tied to that domain.
            return copy(memory, view());
        }
        return clone();
    }

    // Extend into already allocated padding. Both handles keep independent
    // lengths. The old prefix remains readable, including on self-concatenation.
    [[nodiscard]] std::optional<String> appendIntoPadding(MemoryDomain& memory, const String& suffix) const noexcept
    {
        const auto tail = suffix.view();
        if (!writePadding(memory, tail))
        {
            return std::nullopt;
        }
        auto& header = *storage_.shared.header;
        ++header.references;
        String result;
        std::construct_at(&result.storage_.shared,
                          Shared{kShared, kNonInlineCount, &header, storage_.shared.size + tail.size()});
        return result;
    }

    // Only an adjacent assignment back to this owner can publish its new
    // length directly. Neither successful case retires storage or calls out.
    [[nodiscard]] bool tryAppendInPlace(MemoryDomain& memory, const String& suffix) noexcept
    {
        const auto tail = suffix.view();
        const auto tag = storage_.small.tag;
        if (tag <= kInlineCapacity)
        {
            return appendInline(tag, tail);
        }
        if (!writePadding(memory, tail))
        {
            return false;
        }
        storage_.shared.size += tail.size();
        return true;
    }

    class AppendCursor
    {
    public:
        explicit AppendCursor(String& owner) noexcept
            : owner_(owner)
        {
        }

        AppendCursor(const AppendCursor&) = delete;
        AppendCursor& operator=(const AppendCursor&) = delete;

        ~AppendCursor()
        {
            publish();
        }

        template <std::size_t Size>
        [[nodiscard]] bool
        write(std::span<const char, Size> bytes, const String& literal, const String& scratch) noexcept
        {
            if (bytes.empty() || bytes.size() > remaining_.size() || literal.storage_.small.tag != 0 ||
                scratch.storage_.small.tag != 0)
            {
                return false;
            }
            std::memmove(remaining_.data(), bytes.data(), bytes.size());
            remaining_ = remaining_.subspan(bytes.size());
            return true;
        }

        // No owner observation, retain, call or allocation spans these writes.
        // Publish the prefix before a slow append, another effect, or scope exit.
        void publish() noexcept
        {
            if (remaining_.data() != nullptr)
            {
                owner_.storage_.shared.size =
                    static_cast<std::size_t>(remaining_.data() - owner_.storage_.shared.header->bytes.data());
                remaining_ = {};
            }
        }

        void acquire(MemoryDomain& memory) noexcept
        {
            if (owner_.storage_.small.tag == kShared && memory.permitsBoundedLocalReserve())
            {
                const auto& shared = owner_.storage_.shared;
                if (shared.header->references == 1 && shared.header->memory == &memory)
                {
                    remaining_ = shared.header->bytes.subspan(shared.size);
                }
            }
        }

    private:
        String& owner_;
        std::span<char> remaining_;
    };

    // An adjacent literal, concatenation, assignment and both End instructions
    // can use the existing buffer when neither temporary owns anything to retire.
    template <std::size_t Size>
    [[nodiscard]] bool tryAppendFreshLiteral(MemoryDomain& memory,
                                             std::span<const char, Size> bytes,
                                             const String& literalSlot,
                                             const String& scratch) noexcept
    {
        if (literalSlot.storage_.small.tag != 0 || scratch.storage_.small.tag != 0)
        {
            return false;
        }
        const auto tag = storage_.small.tag;
        if (tag <= kInlineCapacity)
        {
            return memory.exclusivelyValid() && appendInline(tag, bytes);
        }
        if (!writePadding(memory, bytes))
        {
            return false;
        }
        storage_.shared.size += bytes.size();
        return true;
    }

    [[nodiscard]] std::expected<bool, DiagnosticCode> tryGrowForAppend(MemoryDomain& memory,
                                                                       const String& suffix) noexcept
    {
        const auto tag = storage_.small.tag;
        if (tag == kShared)
        {
            return growOwnedForAppend(memory, suffix);
        }
        const auto tail = suffix.view();
        // An empty literal has no storage to retire. Start a short result in
        // its final inline buffer so later appends can extend it immediately.
        if (tag == kLiteral && storage_.literal.size == 0 && !tail.empty() && tail.size() <= kInlineCapacity)
        {
            std::construct_at(&storage_.small);
            storage_.small.copy(tail);
            return true;
        }
        return false;
    }

    template <class Fill>
    [[nodiscard]] static std::expected<String, DiagnosticCode>
    create(MemoryDomain& memory, std::size_t size, Fill&& fill) noexcept
    {
        return createWithCapacity(memory, size, size, std::forward<Fill>(fill));
    }

    template <class Fill>
    [[nodiscard]] static std::expected<String, DiagnosticCode>
    createReusingBuffer(MemoryDomain& memory, std::size_t size, Fill&& fill) noexcept
    {
        return createWithCapacity<true>(memory, size, size, std::forward<Fill>(fill));
    }

    template <std::size_t Count>
    [[nodiscard]] static bool repeatFitsIdleBuffer(const MemoryDomain& memory, std::size_t period) noexcept
    {
        static_assert(Count > 1);
        if (period > (std::numeric_limits<std::size_t>::max() - sizeof(Header)) / Count)
        {
            return false;
        }
        const auto size = period * Count;
        return size > kInlineCapacity &&
               memory.idleFormatFits(MemoryDomain::allocationBytes(sizeof(Header) + size), alignof(Header));
    }

    // Generated unmetered repeats overwrite the entire logical result without
    // calling out. The returned slot already owns the header and character array.
    template <std::size_t Count, class Fill>
        requires std::is_nothrow_invocable_v<Fill&, std::span<char>>
    [[nodiscard]] static std::optional<String>
    fillIdleRepeat(MemoryDomain& memory, std::size_t period, Fill fill) noexcept
    {
        if (!repeatFitsIdleBuffer<Count>(memory, period))
        {
            return std::nullopt;
        }
        auto* header = static_cast<Header*>(memory.takeIdleFormat());
        header->references = 1;
        std::optional<String> result(std::in_place);
        const auto size = Count * period;
        std::construct_at(&result->storage_.shared, Shared{kShared, kNonInlineCount, header, size});
        fill(header->bytes.first(size));
        return result;
    }

    [[nodiscard]] static std::expected<String, DiagnosticCode> copy(MemoryDomain& memory,
                                                                    std::string_view text) noexcept
    {
        if (text.empty())
        {
            return literal("");
        }
        if (text.size() <= kInlineCapacity)
        {
            return std::expected<String, DiagnosticCode>(std::in_place, std::in_place_type<std::string_view>, text);
        }
        return create(memory,
                      text.size(),
                      [text](std::span<char> output) noexcept
                      {
                          std::ranges::copy(text, output.begin());
                      });
    }

    template <Integer T> [[nodiscard]] static std::expected<String, DiagnosticCode> fromInteger(T value) noexcept
    {
        if constexpr (sizeof(T) <= sizeof(std::int32_t))
        {
            return std::expected<String, DiagnosticCode>(std::in_place, std::in_place_type<T>, value);
        }
        // Every supported integer's decimal form fits the final inline payload.
        // Keep signed minima in to_chars; negating them here would overflow.
        constexpr auto kMaximumCharacters = std::numeric_limits<T>::digits10 + 1 + std::is_signed_v<T>;
        static_assert(kMaximumCharacters <= kInlineCapacity);
        String result;
        const auto converted =
            std::to_chars(result.storage_.small.bytes, result.storage_.small.bytes + kInlineCapacity, value);
        if (converted.ec != std::errc{})
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        result.storage_.small.setAsciiSize(static_cast<std::size_t>(converted.ptr - result.storage_.small.bytes));
        return result;
    }

    // Standard Unicode engines already own a result buffer. Keep that storage
    // with its allocator instead of copying every result into a second buffer.
    [[nodiscard]] static std::expected<String, DiagnosticCode> adopt(MemoryDomain& memory,
                                                                     std::pmr::string&& text) noexcept
    {
        if (text.get_allocator().resource() != &memory)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        if (text.size() <= kInlineCapacity)
        {
            return copy(memory, text);
        }
        if (text.size() > std::min(static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()),
                                   static_cast<std::size_t>(std::numeric_limits<std::uint64_t>::max())))
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        return containAllocation(
            [&]() -> std::expected<String, DiagnosticCode>
            {
                auto* allocation = memory.allocate(sizeof(AdoptedHeader), alignof(AdoptedHeader));
                auto* header = std::construct_at(static_cast<AdoptedHeader*>(allocation), memory, std::move(text));
                String result;
                std::construct_at(&result.storage_.shared,
                                  Shared{kAdopted, kNonInlineCount, header, header->bytes.size()});
                return result;
            });
    }

private:
    template <unsigned Count> [[nodiscard]] static constexpr unsigned smallDecimalBytes(unsigned first) noexcept
    {
        if (first < 10U)
        {
            return 2U * Count - std::min(Count, 10U - first);
        }
        return static_cast<unsigned>(std::clamp(static_cast<int>(first + 3U * Count) - 100,
                                                static_cast<int>(2U * Count), static_cast<int>(3U * Count)));
    }

    template <unsigned Count> [[nodiscard]] static constexpr unsigned decimalI32UpperBytes(std::uint32_t start) noexcept
    {
        // The interval crosses at most one power. Each leaf embeds both its
        // base width and the first endpoint that can add a digit.
        const auto bytes = [start](unsigned digits, std::uint32_t power) noexcept
        {
            const std::uint32_t boundary = power - Count;
            return Count * digits + static_cast<unsigned>(std::max(start, boundary) - boundary);
        };
        if (start < 100000U)
        {
            if (start < 1000U)
            {
                return bytes(3, 1000);
            }
            return start < 10000U ? bytes(4, 10000) : bytes(5, 100000);
        }
        if (start < 10000000U)
        {
            return start < 1000000U ? bytes(6, 1000000) : bytes(7, 10000000);
        }
        if (start < 1000000000U)
        {
            return start < 100000000U ? bytes(8, 100000000) : bytes(9, 1000000000);
        }
        return 10U * Count;
    }

    static constexpr auto kDecimalLimits = []
    {
        std::array<std::uint64_t, std::numeric_limits<std::uint64_t>::digits10 + 1> limits{};
        limits[0] = 1;
        for (std::size_t i = 1; i < limits.size(); ++i)
        {
            limits[i] = limits[i - 1] * 10;
        }
        return limits;
    }();

    template <typename> friend class DynamicArray;

    [[nodiscard]] std::expected<bool, DiagnosticCode> growOwnedForAppend(MemoryDomain& memory,
                                                                         const String& suffix) noexcept;

    template <bool ReuseFormatResult = false, class Fill>
    [[nodiscard]] static std::expected<String, DiagnosticCode>
    createWithCapacity(MemoryDomain& memory, std::size_t size, std::size_t capacityBytes, Fill&& fill) noexcept
    {
        static_assert(std::is_invocable_v<Fill, std::span<char>>);
        // Keep the partial owner alive across the exception boundary. A failed
        // checkpoint retires it after the diagnostic is captured. Success
        // transfers ownership into the returned expected.
        String result;
        return containAllocation(
            [&]() -> std::expected<String, DiagnosticCode>
            {
                if (size <= kInlineCapacity)
                {
                    std::forward<Fill>(fill)(std::span(result.storage_.small.bytes, size));
                    result.storage_.small.setSize(size);
                    return std::move(result);
                }
                constexpr auto kMaximumObjectBytes =
                    std::min(static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()),
                             static_cast<std::size_t>(std::numeric_limits<std::uint64_t>::max()));
                if (capacityBytes > kMaximumObjectBytes || sizeof(Header) > kMaximumObjectBytes - capacityBytes)
                {
                    return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
                }
                auto total = MemoryDomain::allocationBytes(sizeof(Header) + capacityBytes);
                // One allocation, no terminator and no intermediate character buffer.
                // The byte array supplies aligned storage for both explicit lifetimes.
                auto* allocation = [&]
                {
                    if constexpr (ReuseFormatResult)
                    {
                        return memory.allocateFormatResult(total, alignof(Header));
                    }
                    else
                    {
                        return memory.allocate(total, alignof(Header));
                    }
                }();
                const auto capacity = total - sizeof(Header);
                auto* bytes = ::new (allocation) std::byte[total];
                // Nonthrowing placement array-new may return null for an
                // implementation-defined array-size limit ([expr.new]). Release
                // the already acquired storage before reporting that limit.
                if (bytes == nullptr)
                {
                    memory.deallocate(allocation, total, alignof(Header));
                    return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
                }
                auto* data = ::new (bytes + sizeof(Header)) char[capacity];
                if (data == nullptr)
                {
                    memory.deallocate(allocation, total, alignof(Header));
                    return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
                }
                auto* header =
                    std::construct_at(reinterpret_cast<Header*>(bytes), Header{&memory, {data, capacity}, 1});
                std::construct_at(&result.storage_.shared, Shared{kShared, kNonInlineCount, header, size});
                std::forward<Fill>(fill)(std::span(data, size));
                return std::move(result);
            });
    }

    template <class Bytes> [[nodiscard]] bool appendInline(std::uint8_t used, Bytes tail) noexcept
    {
        if (tail.empty() || tail.size() > kInlineCapacity - used)
        {
            return false;
        }
        std::memmove(storage_.small.bytes + used, tail.data(), tail.size());
        storage_.small.tag = static_cast<std::uint8_t>(used + tail.size());
        storage_.small.scalars += static_cast<std::uint8_t>(
            std::count_if(storage_.small.bytes + used, storage_.small.bytes + used + tail.size(), Small::startsScalar));
        return true;
    }

    template <class Bytes> [[nodiscard]] bool writePadding(MemoryDomain& memory, Bytes tail) const noexcept
    {
        if (storage_.small.tag != kShared || !memory.permitsBoundedLocalReserve())
        {
            return false;
        }
        auto& header = *storage_.shared.header;
        const auto used = storage_.shared.size;
        if (tail.empty() || tail.size() > header.bytes.size() - used || header.references != 1 ||
            header.memory != &memory)
        {
            return false;
        }
        std::memmove(header.bytes.data() + used, tail.data(), tail.size());
        return true;
    }

    struct ShortDecimal
    {
        std::uint8_t size;
        std::array<char, 3> bytes;
    };

    static constexpr auto kShortDecimals = []
    {
        std::array<ShortDecimal, 1000> table{};
        for (unsigned value = 0; value < table.size(); ++value)
        {
            auto& entry = table[value];
            const auto width = value >= 100 ? 3U : (value >= 10 ? 2U : 1U);
            entry.size = static_cast<std::uint8_t>(width);
            auto remaining = value;
            for (auto i = width; i != 0; --i)
            {
                entry.bytes[i - 1] = static_cast<char>('0' + remaining % 10);
                remaining /= 10;
            }
        }
        return table;
    }();

    // The batch has constructed empty inline strings in reserved storage.
    template <Integer T> void writeFreshBatchInteger(T value) noexcept
    {
        using Wide = std::conditional_t<std::is_signed_v<T>, std::int64_t, std::uint64_t>;
        const auto wide = static_cast<Wide>(value);
        if (std::cmp_greater(wide, -1000) && wide < 1000)
        {
            const auto number = static_cast<int>(wide);
            const auto& digits = kShortDecimals[static_cast<unsigned>(number < 0 ? -number : number)];
            auto* destination = storage_.small.bytes;
            if (number < 0)
            {
                *destination++ = '-';
            }
            // The tag exposes only significant digits. The fixed-width copy fits even with a sign.
            static_assert(kInlineCapacity >= 4);
            std::memcpy(destination, digits.bytes.data(), digits.bytes.size());
            storage_.small.setAsciiSize(digits.size + (number < 0));
            return;
        }
        writeFreshInteger(value);
    }

    // The caller has just default-constructed the small representation.
    template <Integer T> void writeFreshInteger(T value) noexcept
    {
        constexpr auto kMaximumCharacters = std::numeric_limits<T>::digits10 + 1 + std::is_signed_v<T>;
        static_assert(kMaximumCharacters <= kInlineCapacity);
        using Wide = std::conditional_t<std::is_signed_v<T>, std::int64_t, std::uint64_t>;
        const auto wide = static_cast<Wide>(value);
        if (std::cmp_greater(wide, -1000) && wide < 1000)
        {
            auto magnitude = static_cast<int>(wide);
            auto* next = storage_.small.bytes;
            if (magnitude < 0)
            {
                *next++ = '-';
                magnitude = -magnitude;
            }
            const auto digits = static_cast<unsigned>(magnitude);
            if (digits >= 100U)
            {
                *next++ = static_cast<char>('0' + digits / 100U);
            }
            if (digits >= 10U)
            {
                *next++ = static_cast<char>('0' + digits / 10U % 10U);
            }
            *next++ = static_cast<char>('0' + digits % 10U);
            storage_.small.setAsciiSize(static_cast<std::size_t>(next - storage_.small.bytes));
            return;
        }
        using Decimal = std::conditional_t<(sizeof(T) <= sizeof(std::int32_t)),
                                           std::conditional_t<std::is_signed_v<T>, std::int32_t, std::uint32_t>,
                                           Wide>;
        formatWideInteger(static_cast<Decimal>(value));
    }

    template <Integer Wide> void formatWideInteger(Wide value) noexcept;

    static constexpr std::uint8_t kNonInlineCount = 255;
    static constexpr std::uint8_t kAdopted = 253;
    static constexpr std::uint8_t kLiteral = 254;
    static constexpr std::uint8_t kShared = 255;

    struct Header
    {
        MemoryDomain* memory;
        std::span<char> bytes;
        std::size_t references;
    };

    struct AdoptedHeader : Header
    {
        std::pmr::string ownedText;

        AdoptedHeader(MemoryDomain& memory, std::pmr::string&& value) noexcept
            : Header{&memory, {}, 1}
            , ownedText(std::move(value))
        {
            bytes = {ownedText.data(), ownedText.size()};
        }
    };

    struct Small
    {
        std::uint8_t tag;
        std::uint8_t scalars = 0;
        char bytes[kInlineCapacity];

        // Every producer supplies complete UTF-8. A continuation byte never starts a scalar.
        static constexpr bool startsScalar(char byte) noexcept
        {
            return (static_cast<unsigned char>(byte) & 0xc0U) != 0x80U;
        }

        void copy(std::string_view text) noexcept
        {
            tag = static_cast<std::uint8_t>(text.size());
            std::uint8_t count = 0;
            for (std::size_t i = 0; i < text.size(); ++i)
            {
                const char byte = text[i];
                bytes[i] = byte;
                count += startsScalar(byte);
            }
            scalars = count;
        }

        void setSize(std::size_t size) noexcept
        {
            tag = static_cast<std::uint8_t>(size);
            scalars = static_cast<std::uint8_t>(std::count_if(bytes, bytes + size, startsScalar));
        }

        void setAsciiSize(std::size_t size) noexcept
        {
            tag = scalars = static_cast<std::uint8_t>(size);
        }

        struct MovedFrom
        {
        };

        explicit Small(MovedFrom) noexcept
            : tag(0)
        {
        }

        // Fresh payloads are initialized for portable optimized union copies.
        // An empty moved-from value never reads payload bytes; keep those writes out of moves.
        Small() noexcept
            : tag(0)
            , bytes{}
        {
        }
    };

    struct Literal
    {
        std::uint8_t tag;
        std::uint8_t scalars;
        const char* data;
        std::size_t size;
    };

    struct Shared
    {
        std::uint8_t tag;
        std::uint8_t scalars;
        Header* header;
        std::size_t size;
    };

    // All alternatives share both initial byte members. Reading
    // that common initial sequence is defined even when another member is active.
    union Storage
    {
        Small small;
        Literal literal;
        Shared shared;

        Storage() noexcept
            : small()
        {
        }
    };

    static_assert(std::is_standard_layout_v<Small> && std::is_standard_layout_v<Literal> &&
                  std::is_standard_layout_v<Shared> && std::is_trivially_copyable_v<Storage>);

    Storage storage_;

    void release() noexcept
    {
        const auto tag = storage_.small.tag;
        if (tag != kShared && tag != kAdopted)
        {
            return;
        }
        releaseOwned(storage_.shared.header, tag);
    }

    // Only owning tags reach this teardown; release keeps the guard visible.
    static void releaseOwned(Header* header, std::uint8_t tag) noexcept;
};

}
