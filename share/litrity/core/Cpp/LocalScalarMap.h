#pragma once

#include "Cpp/AssociativeValue.h"
#include "Cpp/ContainerVector.h"
#include "Cpp/MemoryDomain.h"

#include <algorithm>
#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <expected>
#include <flat_map>
#include <limits>
#include <memory_resource>
#include <numeric>
#include <optional>
#include <type_traits>
#include <utility>

namespace litrity::cpp_runtime
{

// Private representation for the compiler-proved nonescaping scalar owner.
// No owner, element pointer, cursor or reference may escape the containing frame.
template <typename Key, typename Value> class LocalScalarMap
{
    static_assert(std::is_integral_v<Key> && !std::same_as<Key, bool>);
    static_assert(std::is_integral_v<Value>);

    // Byte storage avoids vector<bool> while keeping its zero/one value semantics.
    using FlatValue = std::conditional_t<std::same_as<Value, bool>, unsigned char, Value>;
    using Keys = ContainerVector<Key>;
    using Values = ContainerVector<FlatValue>;
    using Less = ContainerKeyLess<Key>;
    using Backend = std::flat_map<Key, FlatValue, Less, Keys, Values>;

public:
    static constexpr ContainerKind kKind = ContainerKind::FlatMap;

    explicit LocalScalarMap(MemoryDomain& memory) noexcept
        : memory_(memory)
    {
    }

    LocalScalarMap(const LocalScalarMap&) = delete;
    LocalScalarMap& operator=(const LocalScalarMap&) = delete;
    LocalScalarMap(LocalScalarMap&&) = delete;
    LocalScalarMap& operator=(LocalScalarMap&&) = delete;

    [[nodiscard]] std::size_t size() const noexcept
    {
        return entries_ ? entries_->size() : 0;
    }

    void reset() noexcept
    {
        entries_.reset();
    }

    // A closed wrapping loop writes one new key on every iteration. Prepare
    // the real flat_map before advancing any source register. If preparation
    // fails, the ordinary loop can still report its first failing operation.
    template <typename NextValue>
        requires std::is_nothrow_invocable_r_v<Value, NextValue&>
    [[nodiscard]] std::expected<bool, DiagnosticCode>
    tryBuildAscending(Key first, Key bound, NextValue&& nextValue) noexcept
    {
        using Unsigned = std::make_unsigned_t<Key>;
        constexpr std::size_t kMaximumBuildBytes = 4096;
        const auto count = static_cast<Unsigned>(static_cast<Unsigned>(bound) - static_cast<Unsigned>(first));
        if (entries_ || first >= bound || count > kMaximumBuildBytes / (sizeof(Key) + sizeof(FlatValue)) ||
            !memory_.permitsBoundedLocalReserve())
        {
            return false;
        }
        // Share the allocating setup across generated value expressions and
        // keep its exception machinery out of the public caller's hot code.
        static constinit auto* const volatile prepare = &prepareAscending;
        const auto ready = prepare(*this, first, static_cast<std::size_t>(count));
        if (!ready)
        {
            // A larger speculative buffer may not fit even when one ordinary
            // insertion would. Replay with its original allocation schedule.
            if ((ready.error() == DiagnosticCode::OutOfMemory ||
                 ready.error() == DiagnosticCode::ResourceLimitExceeded) &&
                memory_.valid())
            {
                return false;
            }
            return std::unexpected(ready.error());
        }
        if (!memory_.valid())
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        entries_->values().template generateMapped<Value>(nextValue);
        return true;
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> copyTo(Key key, Value& output) const noexcept
    {
        const auto extent = size();
        if (extent == 0)
        {
            return std::unexpected(DiagnosticCode::MissingMapKey);
        }
        const auto& keys = entries_->keys();
        // Dense integer keys occupy their unsigned distance from the first key.
        // A verified match also works for a dense prefix of a sparse map.
        using Unsigned = std::make_unsigned_t<Key>;
        const auto offset = static_cast<Unsigned>(static_cast<Unsigned>(key) - static_cast<Unsigned>(keys.front()));
        if (offset < extent && keys[static_cast<std::size_t>(offset)] == key)
        {
            output = entries_->values()[static_cast<std::size_t>(offset)];
            return {};
        }
        // Keep the sparse search out of the common verified-offset path.
        static constinit auto* const volatile copySparse =
            +[](const Backend& data, Key sought, Value& destination) noexcept -> std::expected<void, DiagnosticCode>
        {
            const auto& sparseKeys = data.keys();
            const auto found = std::lower_bound(sparseKeys.begin(), sparseKeys.end(), sought, Less{});
            if (found == sparseKeys.end() || *found != sought)
            {
                return std::unexpected(DiagnosticCode::MissingMapKey);
            }
            destination = data.values()[static_cast<std::size_t>(found - sparseKeys.begin())];
            return {};
        };
        return copySparse(*entries_, key, output);
    }

    // Scalar arguments are snapshots before either reserve can relocate cells.
    // The fixed domain is supplied at frame construction, never inferred from a
    // mutable receiver. Allocator callbacks still occur and may fail or cancel.
    [[nodiscard]] std::expected<void, DiagnosticCode> set(Key key, Value value) noexcept
    {
        if (!entries_)
        {
            return initializeAndSet(key, value);
        }
        return containAllocation(
            [&]()
            {
                return assign(*entries_, key, value);
            });
    }

    template <bool Metered>
    [[nodiscard]] std::expected<void, DiagnosticCode> setAfterDeclinedBuild(Key key, Value value) noexcept
    {
        if constexpr (Metered)
        {
            return set(key, value);
        }
        // Keep the per-key allocation and error paths outside the unmetered
        // consecutive-key kernel. This is the original checked assignment.
        static constinit auto* const volatile insertOne = +[](LocalScalarMap& map, Key k, Value v) noexcept
        {
            return map.set(k, v);
        };
        return insertOne(*this, key, value);
    }

private:
    [[nodiscard]] static std::expected<void, DiagnosticCode>
    prepareAscending(LocalScalarMap& map, Key first, std::size_t count) noexcept
    {
        return containAllocation(
            [&]() -> std::expected<void, DiagnosticCode>
            {
                Keys keys(count, &map.memory_);
                Values values(count, &map.memory_);
                std::iota(keys.begin(), keys.end(), first);
                map.entries_.emplace(std::sorted_unique, std::move(keys), std::move(values));
                return {};
            });
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> initializeAndSet(Key key, Value value) noexcept
    {
        const auto result = containAllocation(
            [&]() -> std::expected<void, DiagnosticCode>
            {
                entries_.emplace(std::pmr::polymorphic_allocator<Key>(&memory_));
                return assign(*entries_, key, value);
            });
        if (!result)
        {
            // The first insertion has not published its replacement yet.
            entries_.reset();
        }
        return result;
    }

    // Always invoked inside allocation containment, including spare-capacity
    // insertion: an eligible checked standard library may allocate bookkeeping.
    [[nodiscard]] static std::expected<void, DiagnosticCode> assign(Backend& entries, Key key, Value value)
    {
        if (!entries.empty() && !Less{}(entries.keys().back(), key))
        {
            const auto found = entries.find(key);
            if (found != entries.end())
            {
                found->second = value;
                return {};
            }
        }
        const auto count = entries.size();
        if (count == entries.max_size() ||
            count == static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) / 2)
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        const auto capacity = std::min(entries.keys().capacity(), entries.values().capacity());
        if (capacity <= count)
        {
            const auto reserved = reserve(entries, count + 1, capacity);
            if (!reserved)
            {
                return reserved;
            }
        }
        entries.insert_or_assign(entries.end(), key, FlatValue{value});
        return {};
    }

    // Paired growth shares one checked bound and reserves keys before values.
    [[nodiscard]] static std::expected<void, DiagnosticCode>
    reserve(Backend& entries, std::size_t count, std::size_t capacity)
    {
        constexpr auto kMaximumBytes = static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max());
        constexpr auto kPhysicalMaximum = std::min(kMaximumBytes / sizeof(Key), kMaximumBytes / sizeof(FlatValue));
        const auto keyMaximum = entries.keys().max_size();
        const auto valueMaximum = entries.values().max_size();
        const auto maximum = std::min(std::min(keyMaximum, valueMaximum), kPhysicalMaximum);
        if (count > maximum)
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        const auto growth =
            capacity <= maximum ? std::min<std::size_t>(maximum - capacity, std::max(capacity, std::size_t{1})) : 0;
        auto next = std::max<std::size_t>(count, capacity <= maximum ? capacity + growth : maximum);
        if constexpr (std::has_single_bit(sizeof(Key)) && std::has_single_bit(sizeof(FlatValue)))
        {
            if (capacity == 0 && count == 1)
            {
                constexpr auto kInitialCapacity =
                    std::min(MemoryDomain::allocationBytes(sizeof(Key)) / sizeof(Key),
                             MemoryDomain::allocationBytes(sizeof(FlatValue)) / sizeof(FlatValue));
                next = std::min(maximum, kInitialCapacity);
            }
        }
        entries.keys().reserveCapacity(next);
        entries.values().reserveCapacity(next);
        return {};
    }

    MemoryDomain& memory_;
    std::optional<Backend> entries_;
};

// A single proved build owns consecutive keys. Their values alone are sufficient
// to reconstruct every lookup. Other domains and oversized builds use the flat map.
template <typename Key, typename Value, std::size_t Capacity> class BoundedAscendingMap
{
    static_assert(Capacity > 0 && Capacity <= 512 / sizeof(Value));
    using Unsigned = std::make_unsigned_t<Key>;

public:
    static constexpr ContainerKind kKind = ContainerKind::FlatMap;

    explicit BoundedAscendingMap(MemoryDomain& memory) noexcept
        : memory_(memory)
        , ordinary_(memory)
    {
    }

    template <typename NextValue>
        requires std::is_nothrow_invocable_r_v<Value, NextValue&>
    [[nodiscard]] std::expected<bool, DiagnosticCode>
    tryBuildAscending(Key first, Key bound, NextValue&& nextValue) noexcept
    {
        const auto count = static_cast<Unsigned>(static_cast<Unsigned>(bound) - static_cast<Unsigned>(first));
        if (size_ != 0)
        {
            return false;
        }
        if (first >= bound || count > Capacity || ordinary_.size() != 0 || !memory_.permitsBoundedLocalReserve())
        {
            return ordinary_.tryBuildAscending(first, bound, nextValue);
        }
        // The admitted producer is a closed nonthrowing scalar loop with no callbacks.
        for (std::size_t index = 0; index < count; ++index)
        {
            values_[index] = static_cast<Value>(nextValue());
        }
        first_ = first;
        size_ = static_cast<std::size_t>(count);
        return true;
    }

    // A terminal wrapping reduction may consume the entire dense representation.
    // Decline a partial, sparse or missing range before touching the accumulator.
    [[nodiscard]] bool sumFullRange(Key first, Key bound, Value& sum) const noexcept
        requires(!std::same_as<Value, bool>)
    {
        const auto count = static_cast<Unsigned>(static_cast<Unsigned>(bound) - static_cast<Unsigned>(first));
        if (size_ != Capacity || first != first_ || first >= bound || count != Capacity)
        {
            return false;
        }
        using Bits = std::make_unsigned_t<Value>;
        auto total = static_cast<Bits>(sum);
        for (const auto value : values_)
        {
            total = static_cast<Bits>(total + static_cast<Bits>(value));
        }
        sum = static_cast<Value>(total);
        return true;
    }

    template <typename NextValue>
        requires(!std::same_as<Value, bool> && std::is_nothrow_invocable_r_v<Value, NextValue&>)
    [[nodiscard]] std::optional<Value>
    foldFullBuild(Key first, Key bound, Value initial, NextValue& nextValue) const noexcept
    {
        if (first != 0 || bound != static_cast<Key>(Capacity) || size() != 0 || !memory_.permitsBoundedLocalReserve())
        {
            return std::nullopt;
        }
        using Bits = std::make_unsigned_t<Value>;
        auto total = static_cast<Bits>(initial);
        for (std::size_t index = 0; index < Capacity; ++index)
        {
            total = static_cast<Bits>(total + static_cast<Bits>(nextValue()));
        }
        return static_cast<Value>(total);
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> copyTo(Key key, Value& output) const noexcept
    {
        if (size_ == 0)
        {
            return ordinary_.copyTo(key, output);
        }
        const auto offset = static_cast<Unsigned>(static_cast<Unsigned>(key) - static_cast<Unsigned>(first_));
        if (offset >= size_)
        {
            return std::unexpected(DiagnosticCode::MissingMapKey);
        }
        output = values_[static_cast<std::size_t>(offset)];
        return {};
    }

    template <bool Metered>
    [[nodiscard]] std::expected<void, DiagnosticCode> setAfterDeclinedBuild(Key key, Value value) noexcept
    {
        // Only the original write in the single-build loop reaches this call.
        return ordinary_.template setAfterDeclinedBuild<Metered>(key, value);
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return size_ == 0 ? ordinary_.size() : size_;
    }

    void reset() noexcept
    {
        size_ = 0;
        ordinary_.reset();
    }

private:
    MemoryDomain& memory_;
    LocalScalarMap<Key, Value> ordinary_;
    std::array<Value, Capacity> values_;
    Key first_{};
    std::size_t size_ = 0;
};

template <bool Metered, typename Key, typename Value, std::size_t Capacity>
using ProfiledAscendingMap =
    std::conditional_t<Metered, LocalScalarMap<Key, Value>, BoundedAscendingMap<Key, Value, Capacity>>;

} // namespace litrity::cpp_runtime
