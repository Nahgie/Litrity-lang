#pragma once

#include "Cpp/ContainerValuePool.h"
#include "Cpp/ContainerVector.h"
#include "Cpp/HashValueStorage.h"
#include "Cpp/InlineArrayValue.h"
#include "Runtime/IntegerWrapping.h"

#include <bit>
#include <cstdint>
#include <exception>
#include <flat_map>
#include <flat_set>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <tuple>
#include <type_traits>
#include <vector>

namespace litrity::cpp_runtime
{

struct NoMappedValue
{
};

struct ContainerLogicalIdentity
{
};

struct ContainerOwnerStamp
{
    std::weak_ptr<const ContainerLogicalIdentity> identity;
    std::uint64_t generation = 0;
};

struct ContainerIdentityState
{
    std::shared_ptr<const ContainerLogicalIdentity> identity;
    std::uint64_t generation = 0;
};

struct NoContainerIdentity
{
};

template <typename T> struct DirectContainerValue
{
    explicit DirectContainerValue(T&& input) noexcept
        : value(std::move(input))
    {
    }

    DirectContainerValue(const DirectContainerValue&) = delete;
    DirectContainerValue& operator=(const DirectContainerValue&) = delete;
    DirectContainerValue(DirectContainerValue&&) noexcept = default;
    DirectContainerValue& operator=(DirectContainerValue&&) noexcept = default;
    // A real bool member, never std::vector<bool>'s proxy representation.
    T value;
};

template <typename Key> struct ContainerKeyLess
{
    using is_transparent = void;

    [[nodiscard]] bool operator()(const Key& left, const Key& right) const noexcept
    {
        if constexpr (std::same_as<Key, String>)
        {
            return left.view() < right.view();
        }
        else
        {
            return left < right;
        }
    }

    [[nodiscard]] bool operator()(const Key& left, std::string_view right) const noexcept
        requires(std::same_as<Key, String>)
    {
        return left.view() < right;
    }

    [[nodiscard]] bool operator()(std::string_view left, const Key& right) const noexcept
        requires(std::same_as<Key, String>)
    {
        return left < right.view();
    }
};

template <typename Key> struct ContainerKeyEqual
{
    [[nodiscard]] bool operator()(const Key& left, const Key& right) const noexcept
    {
        if constexpr (std::same_as<Key, String>)
        {
            return left.view() == right.view();
        }
        else
        {
            return left == right;
        }
    }
};

template <typename Key> struct ContainerKeyHash
{
    [[nodiscard]] std::size_t operator()(const Key& key) const noexcept
    {
        if constexpr (std::same_as<Key, String>)
        {
            return std::hash<std::string_view>{}(key.view());
        }
        else if constexpr (std::is_enum_v<Key>)
        {
            using Underlying = std::underlying_type_t<Key>;
            return ContainerKeyHash<Underlying>{}(static_cast<Underlying>(key));
        }
        else if constexpr (std::same_as<Key, bool>)
        {
            return static_cast<std::size_t>(key);
        }
        else if constexpr (std::is_integral_v<Key>)
        {
            // The table mixes an unsigned word. Fold every key chunk when the
            // host's size_t is narrower, without a second bytewise scalar hash.
            using Unsigned = std::make_unsigned_t<Key>;
            auto remaining = static_cast<Unsigned>(key);
            auto hash = static_cast<std::size_t>(remaining);
            if constexpr (std::numeric_limits<Unsigned>::digits > std::numeric_limits<std::size_t>::digits)
            {
                for (std::uint32_t offset = std::numeric_limits<std::size_t>::digits;
                     offset < std::numeric_limits<Unsigned>::digits;
                     offset += std::numeric_limits<std::size_t>::digits)
                {
                    remaining >>= std::numeric_limits<std::size_t>::digits;
                    hash ^= static_cast<std::size_t>(remaining);
                }
            }
            return hash;
        }
        else
        {
            return std::hash<Key>{}(key);
        }
    }
};

struct NoContainerValuePool
{
    explicit NoContainerValuePool(MemoryDomain&) noexcept
    {
    }
};

// Keep nonempty state after its dependency in construction order and before it
// in destruction order. Empty state uses ordinary base-class storage so this
// layout does not depend on optional attribute support in the selected ABI.
template <typename Base,
          typename State,
          bool = std::is_empty_v<State> && std::is_trivially_destructible_v<State> && !std::is_final_v<State>>
class ContainerOptionalState : public Base
{
public:
    template <typename... Args>
    explicit ContainerOptionalState(MemoryDomain& memory, Args&&... args)
        : Base(memory)
        , value_(std::forward<Args>(args)...)
    {
    }

    [[nodiscard]] State& optionalState() noexcept
    {
        return value_;
    }

    [[nodiscard]] const State& optionalState() const noexcept
    {
        return value_;
    }

private:
    State value_;
};

// Put the empty base first for ABIs that retain trailing empty-base padding.
// The two internal empty states have inert constructors and trivial destructors;
// only their unobservable lifetime order differs from the member representation.
template <typename Base, typename State> class ContainerOptionalState<Base, State, true> : private State, public Base
{
public:
    template <typename... Args>
    explicit ContainerOptionalState(MemoryDomain& memory, Args&&... args)
        : State(std::forward<Args>(args)...)
        , Base(memory)
    {
    }

    [[nodiscard]] State& optionalState() noexcept
    {
        return *this;
    }

    [[nodiscard]] const State& optionalState() const noexcept
    {
        return *this;
    }
};

template <typename Value> struct MapEntryView
{
    std::size_t index;
    const Value* value;
};

template <typename Key, typename Value, ContainerKind Kind> class Associative
{
    static constexpr bool kMap = isMapContainerKind(Kind);
    static constexpr bool kMulti = isMultiContainerKind(Kind);
    static constexpr bool kFlat = Kind >= ContainerKind::FlatMap && Kind <= ContainerKind::FlatMultiset;
    static constexpr bool kTree = Kind >= ContainerKind::TreeMap && Kind <= ContainerKind::TreeMultiset;
    static constexpr bool kPool = kMap && kFlat && (InlineValue<Value> || sizeof(Value) > 256);
    static constexpr bool kNeedsMappedCleanup = kMap && (!kFlat || kPool || !std::is_trivially_destructible_v<Value>);
    static_assert(kMap || isSetContainerKind(Kind));
    static_assert(kMap != std::same_as<Value, NoMappedValue>);
    static_assert(std::is_nothrow_move_constructible_v<Key> && std::is_nothrow_move_assignable_v<Key>);

    using Less = ContainerKeyLess<Key>;
    using Hash = ContainerKeyHash<Key>;
    using Equal = ContainerKeyEqual<Key>;
    using FlatValue = std::conditional_t<kPool, ContainerValueHandle, DirectContainerValue<Value>>;
    using Keys = std::conditional_t<kMap, ContainerVector<Key>, std::pmr::vector<Key>>;
    using Values = ContainerVector<FlatValue>;
    using Pool = std::conditional_t<kPool, ContainerValuePool<Value>, NoContainerValuePool>;

    class EmptyCopyBuffer
    {
    public:
        explicit EmptyCopyBuffer(MemoryDomain*) noexcept
        {
        }
    };

    [[nodiscard]] static auto makeBackend(MemoryDomain& memory)
    {
        if constexpr (kFlat && kMap && !kMulti)
        {
            return std::flat_map<Key, FlatValue, Less, Keys, Values>(
                std::sorted_unique, Keys(&memory), Values(&memory));
        }
        else if constexpr (kFlat && kMap)
        {
            return std::flat_multimap<Key, FlatValue, Less, Keys, Values>(
                std::sorted_equivalent, Keys(&memory), Values(&memory));
        }
        else if constexpr (kFlat && !kMulti)
        {
            const std::move_iterator<Key*> empty;
            return std::flat_set<Key, Less, Keys>(
                std::sorted_unique, empty, empty, Less{}, typename Keys::allocator_type(&memory));
        }
        else if constexpr (kFlat)
        {
            const std::move_iterator<Key*> empty;
            return std::flat_multiset<Key, Less, Keys>(
                std::sorted_equivalent, empty, empty, Less{}, typename Keys::allocator_type(&memory));
        }
        else if constexpr (kTree && kMap && !kMulti)
        {
            return std::pmr::map<Key, RawValueSlot<Value>, Less>(&memory);
        }
        else if constexpr (kTree && kMap)
        {
            return std::pmr::multimap<Key, RawValueSlot<Value>, Less>(&memory);
        }
        else if constexpr (kTree && !kMulti)
        {
            return std::pmr::set<Key, Less>(&memory);
        }
        else if constexpr (kTree)
        {
            return std::pmr::multiset<Key, Less>(&memory);
        }
        else if constexpr (kMap)
        {
            return HashValueStorage<Key, RawValueSlot<Value>, Hash, Equal, true, kMulti>(&memory);
        }
        else
        {
            return HashValueStorage<Key, NoMappedValue, Hash, Equal, false, kMulti>(&memory);
        }
    }

    using Backend = decltype(makeBackend(std::declval<MemoryDomain&>()));
    using Iterator = typename Backend::iterator;

    using Identity = std::conditional_t<kMap && !kMulti, ContainerIdentityState, NoContainerIdentity>;

    struct StorageEntries
    {
        explicit StorageEntries(MemoryDomain& memory)
            : state(memory)
            , entries(makeBackend(memory))
        {
        }

        ContainerStorageState state;
        Backend entries;
    };

    struct StoragePool : ContainerOptionalState<StorageEntries, Pool>
    {
        explicit StoragePool(MemoryDomain& memory)
            : ContainerOptionalState<StorageEntries, Pool>(memory, memory)
        {
        }
    };

    using StorageStates = ContainerOptionalState<StoragePool, Identity>;

    struct Storage : StorageStates
    {
        explicit Storage(MemoryDomain& memory)
            : StorageStates(memory)
        {
        }

        ~Storage()
        {
            if constexpr (kNeedsMappedCleanup)
            {
                const auto destroyed = destroyMappedRange(this->entries.begin(), this->entries.end());
                if (!destroyed)
                {
                    // A published entry must name a live pool slot until drained.
                    std::terminate();
                }
            }
        }

        [[nodiscard]] std::expected<void, DiagnosticCode> destroyMappedRange(Iterator first, Iterator last) noexcept
        {
            if constexpr (kNeedsMappedCleanup)
            {
                const auto destroy = [&](Iterator position) noexcept -> std::expected<void, DiagnosticCode>
                {
                    if constexpr (kPool)
                    {
                        return pool().erase(position->second);
                    }
                    else
                    {
                        if constexpr (!kFlat)
                        {
                            position->second.destroy();
                        }
                        else if constexpr (!std::is_trivially_destructible_v<Value>)
                        {
                            // Keep the direct STL element alive but empty for its
                            // later relocation or destruction by the backend.
                            endValueLifetime(position->second.value);
                        }
                        return {};
                    }
                };
                if constexpr (kFlat || kTree)
                {
                    while (first != last)
                    {
                        const auto destroyed = destroy(--last);
                        if (!destroyed)
                        {
                            return destroyed;
                        }
                    }
                }
                else
                {
                    for (; first != last; ++first)
                    {
                        const auto destroyed = destroy(first);
                        if (!destroyed)
                        {
                            return destroyed;
                        }
                    }
                }
            }
            return {};
        }

        [[nodiscard]] Pool& pool() noexcept
        {
            return StoragePool::optionalState();
        }

        [[nodiscard]] const Pool& pool() const noexcept
        {
            return StoragePool::optionalState();
        }

        [[nodiscard]] Identity& identity() noexcept
        {
            return StorageStates::optionalState();
        }

        [[nodiscard]] const Identity& identity() const noexcept
        {
            return StorageStates::optionalState();
        }
    };

    struct CopyPlan
    {
        const Iterator* first = nullptr;
        const Iterator* last = nullptr;
        const Value* replacement = nullptr;
        bool appendEntry = false;
    };

    struct CopyPreparation
    {
        template <typename T> [[nodiscard]] std::expected<void, DiagnosticCode> operator()(T&) const noexcept
        {
            return {};
        }
    };

    using Owner = ContainerStorageOwner<Storage>;

public:
    static constexpr bool kContainsHostObjects = kMap && cpp_runtime::kContainsHostObjects<Value>;
    static constexpr bool kUsesMappedPool = kPool;
    static constexpr ContainerKind kKind = Kind;
    using Element = std::conditional_t<kMap, Value, Key>;
    using KeyType = Key;

    Associative() noexcept = default;
    Associative(const Associative&) = delete;
    Associative& operator=(const Associative&) = delete;
    Associative(Associative&&) noexcept = default;
    Associative& operator=(Associative&&) noexcept = default;

    [[nodiscard]] std::size_t size() const noexcept
    {
        return owner_.get() ? owner_.get()->entries.size() : 0;
    }

    [[nodiscard]] const void* storageIdentity() const noexcept
    {
        return owner_.get();
    }

    [[nodiscard]] std::size_t referenceCount() const noexcept
    {
        return owner_.get() ? owner_.get()->state.owners : 0;
    }

    [[nodiscard]] bool ownsStorage(const MemoryDomain& memory) const noexcept
    {
        return owner_.get() == nullptr || owner_.get()->state.memory == &memory;
    }

    [[nodiscard]] std::expected<Associative, DiagnosticCode> clone() const noexcept
    {
        auto copied = owner_.clone();
        if (!copied)
        {
            return std::unexpected(copied.error());
        }
        Associative result;
        result.owner_ = std::move(*copied);
        return result;
    }

    template <typename Fill>
    [[nodiscard]] static std::expected<Associative, DiagnosticCode>
    create(MemoryDomain& memory, std::size_t count, Fill&& fill) noexcept
        requires(kFlat && kMap)
    {
        static_assert(std::is_nothrow_invocable_r_v<std::expected<void, DiagnosticCode>, Fill&, Associative&>);
        Associative result;
        if (count == 0)
        {
            return result;
        }
        auto allocated = Owner::create(memory);
        if (!allocated)
        {
            return std::unexpected(allocated.error());
        }
        result.owner_ = std::move(*allocated);
        const auto reserved = reserveFlat(*result.owner_.get(), count);
        if (!reserved)
        {
            return std::unexpected(reserved.error());
        }
        const auto filled = fill(result);
        return filled ? std::expected<Associative, DiagnosticCode>(std::move(result)) : std::unexpected(filled.error());
    }

    // Compiler-owned aggregate construction transfers a prepared value into its
    // final slot. No shared temporary owner is introduced for unique host values.
    [[nodiscard]] std::expected<void, DiagnosticCode> appendMove(Key&& key, Value& value) noexcept
        requires(kFlat && kMap && !kMulti)
    {
        if (owner_.get() == nullptr || referenceCount() != 1 || owner_.get()->state.borrows != 0)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        auto& storage = *owner_.get();
        if (storage.entries.contains(key))
        {
            return std::unexpected(DiagnosticCode::ApiInvalidArgument);
        }
        const auto generation = checkGeneration(storage);
        if (!generation)
        {
            return generation;
        }
        const auto reserved = reserveFlat(storage, size() + 1);
        if (!reserved)
        {
            return reserved;
        }
        return containAllocation(
            [&]() -> std::expected<void, DiagnosticCode>
            {
                if constexpr (kPool)
                {
                    auto moved = storage.pool().move(value);
                    if (!moved)
                    {
                        return std::unexpected(moved.error());
                    }
                    try
                    {
                        storage.entries.emplace(std::move(key), *moved);
                    }
                    catch (...)
                    {
                        static_cast<void>(storage.pool().erase(*moved));
                        throw;
                    }
                }
                else
                {
                    storage.entries.emplace(std::move(key), FlatValue(std::move(value)));
                }
                advanceGeneration(storage);
                return {};
            });
    }

    [[nodiscard]] std::expected<MapEntryView<Value>, DiagnosticCode> lookup(std::string_view key) const noexcept
        requires(kFlat && kMap && std::same_as<Key, String>)
    {
        if (owner_.get() == nullptr)
        {
            return MapEntryView<Value>{0, nullptr};
        }
        const auto found = owner_.get()->entries.find(key);
        if (found == owner_.get()->entries.end())
        {
            return MapEntryView<Value>{0, nullptr};
        }
        const auto value = mapped(*owner_.get(), found);
        if (!value)
        {
            return std::unexpected(value.error());
        }
        return MapEntryView<Value>{static_cast<std::size_t>(found - owner_.get()->entries.begin()), *value};
    }

    // Only flat storage exposes these private legacy/indexed graph operations.
    // Node families use the typed cursor and never emulate indexing by walking.
    template <Integer Index>
    [[nodiscard]] std::expected<const Key*, DiagnosticCode> keyPointerAt(Index index) const noexcept
        requires(kFlat)
    {
        const auto position = arraySize(index);
        if (!position || *position >= size())
        {
            return std::unexpected(DiagnosticCode::BoundsViolation);
        }
        const auto entry = owner_.get()->entries.begin() + static_cast<std::ptrdiff_t>(*position);
        return &entryKey(entry);
    }

    template <Integer Index>
    [[nodiscard]] std::expected<Key, DiagnosticCode> keyAt(Index index) const noexcept
        requires(kFlat)
    {
        const auto key = keyPointerAt(index);
        return key ? cloneElement(**key) : std::unexpected(key.error());
    }

    template <Integer Index>
    [[nodiscard]] std::expected<const Value*, DiagnosticCode> valuePointerAt(Index index) const noexcept
        requires(kFlat && kMap)
    {
        const auto position = arraySize(index);
        if (!position || *position >= size())
        {
            return std::unexpected(DiagnosticCode::BoundsViolation);
        }
        return mapped(*owner_.get(), owner_.get()->entries.begin() + static_cast<std::ptrdiff_t>(*position));
    }

    template <Integer Index>
    [[nodiscard]] std::expected<void, DiagnosticCode> valueAtTo(Index index, Value& destination) const noexcept
        requires(kFlat && kMap)
    {
        const auto value = valuePointerAt(index);
        return value ? assignValue(destination, **value) : std::unexpected(value.error());
    }

    [[nodiscard]] std::expected<bool, DiagnosticCode> contains(const Key& key) const noexcept
    {
        return owner_.get() != nullptr && owner_.get()->entries.contains(key);
    }

    // A locator stamps the logical owner, not its current COW allocation. The
    // token is allocated lazily, shared by COW copies, and never owns payloads.
    [[nodiscard]] std::expected<ContainerOwnerStamp, DiagnosticCode> captureMapped(MemoryDomain& memory,
                                                                                   const Key& key) const noexcept
        requires(kMap && !kMulti)
    {
        const auto found = findValue(key);
        if (!found)
        {
            return std::unexpected(found.error());
        }
        if (*found == nullptr)
        {
            return std::unexpected(DiagnosticCode::MissingMapKey);
        }
        const auto checked = checkContainerMutation(owner_.get(), memory, false);
        if (!checked)
        {
            return std::unexpected(checked.error());
        }
        return containAllocation(
            [&]() -> std::expected<ContainerOwnerStamp, DiagnosticCode>
            {
                auto& state = owner_.get()->identity();
                if (!state.identity)
                {
                    state.identity = std::allocate_shared<ContainerLogicalIdentity>(
                        std::pmr::polymorphic_allocator<ContainerLogicalIdentity>(&memory));
                }
                return ContainerOwnerStamp{state.identity, state.generation};
            });
    }

    [[nodiscard]] bool matchesMapped(const ContainerOwnerStamp& stamp) const noexcept
        requires(kMap && !kMulti)
    {
        if (owner_.get() == nullptr || owner_.get()->identity().generation != stamp.generation)
        {
            return false;
        }
        const auto identity = stamp.identity.lock();
        return identity && identity == owner_.get()->identity().identity;
    }

    [[nodiscard]] std::expected<Value*, DiagnosticCode> mutableMapped(MemoryDomain& memory, const Key& key) noexcept
        requires(kMap && !kMulti)
    {
        const auto checked = checkContainerMutation(owner_.get(), memory, false);
        if (!checked)
        {
            return std::unexpected(checked.error());
        }
        const auto present = findValue(key);
        if (!present)
        {
            return std::unexpected(present.error());
        }
        if (*present == nullptr)
        {
            return std::unexpected(DiagnosticCode::MissingMapKey);
        }
        if (referenceCount() > 1)
        {
            auto replacement = copied(memory, {}, CopyPreparation{});
            if (!replacement)
            {
                return std::unexpected(replacement.error());
            }
            owner_ = std::move(replacement->owner_);
        }
        return mapped(*owner_.get(), owner_.get()->entries.find(key));
    }

    [[nodiscard]] std::size_t count(const Key& key) const noexcept
    {
        return owner_.get() ? owner_.get()->entries.count(key) : 0;
    }

    [[nodiscard]] std::expected<const Value*, DiagnosticCode> findValue(const Key& key) const noexcept
        requires(kMap)
    {
        if (owner_.get() == nullptr)
        {
            return nullptr;
        }
        const auto found = [&]
        {
            if constexpr (kFlat || kTree)
            {
                return owner_.get()->entries.lower_bound(key);
            }
            else
            {
                // This backend's find names the first node of its equivalent
                // group, without walking the unused remainder of that group.
                return owner_.get()->entries.find(key);
            }
        }();
        if (found == owner_.get()->entries.end())
        {
            return nullptr;
        }
        if (!Equal{}(entryKey(found), key))
        {
            return nullptr;
        }
        return mapped(*owner_.get(), found);
    }

    [[nodiscard]] std::expected<bool, DiagnosticCode> tryGet(const Key& key, Value& output) const noexcept
        requires(kMap)
    {
        const auto found = findValue(key);
        if (!found)
        {
            return std::unexpected(found.error());
        }
        if (*found == nullptr)
        {
            return false;
        }
        const auto copied = assignValue(output, **found);
        return copied ? std::expected<bool, DiagnosticCode>(true) : std::unexpected(copied.error());
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> copyTo(const Key& key, Value& output) const noexcept
        requires(kMap)
    {
        const auto found = findValue(key);
        if (!found)
        {
            return std::unexpected(found.error());
        }
        if (*found == nullptr)
        {
            return std::unexpected(DiagnosticCode::MissingMapKey);
        }
        return assignValue(output, **found);
    }

    [[nodiscard]] std::expected<Value, DiagnosticCode> get(const Key& key) const noexcept
        requires(kMap && !InlineValue<Value>)
    {
        const auto found = findValue(key);
        if (!found)
        {
            return std::unexpected(found.error());
        }
        if (*found == nullptr)
        {
            return std::unexpected(DiagnosticCode::MissingMapKey);
        }
        return cloneElement(**found);
    }

    // A closed scalar write loop cannot expose an intermediate key, cursor or
    // mapped reference. Reserve the two real flat_map sequences once, then use
    // standard insert_or_assign so duplicate keys retain their last value.
    [[nodiscard]] Backend* prepareIntegerWrites(MemoryDomain& memory, std::int32_t index, std::int32_t bound) noexcept
        requires(Kind == ContainerKind::FlatMap && std::same_as<Key, std::int32_t> && std::same_as<Value, Key>)
    {
        if (owner_.get() != nullptr || index < 0 || index >= bound)
        {
            return nullptr;
        }
        // Limit anticipation to the owner's remaining local storage. A loop
        // full of duplicate keys must not trigger a large upstream reserve.
        const auto room = memory.privateContainerBytesLeft();
        constexpr auto overhead = sizeof(Storage) + alignof(Storage) + alignof(Key) + alignof(FlatValue);
        const auto count = static_cast<std::size_t>(bound - index);
        const auto slots = std::max(count, MemoryDomain::allocationBytes(sizeof(Key)) / sizeof(Key));
        if (room <= overhead || slots > (room - overhead) / (sizeof(Key) + sizeof(FlatValue)))
        {
            return nullptr;
        }
        auto fresh = Owner::create(memory);
        if (!fresh || !reserveFlat(*fresh->get(), count) || !memory.valid())
        {
            // Speculative failure leaves the ordinary per-write allocation
            // schedule and source diagnostics available.
            return nullptr;
        }
        owner_ = std::move(*fresh);
        return &owner_.get()->entries;
    }

    [[nodiscard]] static std::expected<void, DiagnosticCode>
    writePreparedInteger(Backend& entries, Key key, Value value) noexcept
        requires(Kind == ContainerKind::FlatMap && std::same_as<Key, std::int32_t> && std::same_as<Value, Key>)
    {
        return containAllocation(
            [&]() -> std::expected<void, DiagnosticCode>
            {
                entries.insert_or_assign(key, FlatValue(std::move(value)));
                return {};
            });
    }

    [[nodiscard]] std::expected<void, DiagnosticCode>
    set(MemoryDomain& memory, const Key& key, const Value& value) noexcept
        requires(kMap && !kMulti)
    {
        if constexpr (kFlat && std::same_as<Key, std::int32_t> && std::same_as<Value, Key>)
        {
            if (owner_.get() == nullptr && memory.inPrivateContainerFrame())
            {
                // Construct the first scalar pair directly in unpublished
                // storage. No prior key, generation or aliased cell exists.
                auto fresh = Owner::create(memory);
                if (!fresh)
                {
                    return std::unexpected(fresh.error());
                }
                auto& storage = *fresh->get();
                const auto reserved = reserveFlat(storage, 1);
                if (!reserved)
                {
                    return reserved;
                }
                return containAllocation(
                    [&]() -> std::expected<void, DiagnosticCode>
                    {
                        storage.entries.emplace(Key(key), FlatValue(Value(value)));
                        owner_ = std::move(*fresh);
                        return {};
                    });
            }
        }
        const auto checked = checkContainerMutation(owner_.get(), memory, false);
        if (!checked)
        {
            return checked;
        }
        if (owner_.get() != nullptr)
        {
            auto& entries = owner_.get()->entries;
            if constexpr (kFlat && std::is_integral_v<Key> && std::is_integral_v<Value> && !kPool)
            {
                // With spare capacity in both sequences, preparing these scalar copies
                // cannot call out or invalidate the insertion position.
                auto& storage = *owner_.get();
                const auto count = entries.size();
                if (referenceCount() == 1 && storage.state.borrows == 0 && memory.permitsBoundedLocalReserve() &&
                    count < std::min(entries.keys().capacity(), entries.values().capacity()) &&
                    count < static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) / 2 &&
                    checkGeneration(storage))
                {
                    return containAllocation([&]() -> std::expected<void, DiagnosticCode>
                    {
                        if (entries.insert_or_assign(Key(key), FlatValue(Value(value))).second)
                        {
                            advanceGeneration(storage);
                        }
                        return {};
                    });
                }
            }
            const auto found = [&]
            {
                if constexpr (kFlat && std::is_integral_v<Key>)
                {
                    // A strictly greater integral key cannot already be present.
                    // Preparation still performs the backend's fresh key check.
                    if (!entries.empty() && Less{}(entries.keys().back(), key))
                    {
                        return entries.end();
                    }
                }
                return entries.find(key);
            }();
            if (found != entries.end())
            {
                if (referenceCount() > 1)
                {
                    auto replacement = copied(memory, CopyPlan{&found, nullptr, &value}, CopyPreparation{});
                    if (!replacement)
                    {
                        return std::unexpected(replacement.error());
                    }
                    owner_ = std::move(replacement->owner_);
                    return {};
                }
                const auto target = mapped(*owner_.get(), found);
                return target ? assignValue(**target, value) : std::unexpected(target.error());
            }
        }
        // No callback occurs between the lookup above and structural admission.
        // The insertion backend still validates its key after preparation.
        const auto added = insert<false>(memory, key, &value);
        return added ? std::expected<void, DiagnosticCode>{} : std::unexpected(added.error());
    }

    [[nodiscard]] std::expected<bool, DiagnosticCode>
    tryAdd(MemoryDomain& memory, const Key& key, const Value& value) noexcept
        requires(kMap && !kMulti)
    {
        return insert(memory, key, &value);
    }

    [[nodiscard]] std::expected<void, DiagnosticCode>
    add(MemoryDomain& memory, const Key& key, const Value& value) noexcept
        requires(kMap && kMulti)
    {
        const auto added = insert(memory, key, &value);
        return added ? std::expected<void, DiagnosticCode>{} : std::unexpected(added.error());
    }

    [[nodiscard]] std::expected<bool, DiagnosticCode> add(MemoryDomain& memory, const Key& key) noexcept
        requires(!kMap)
    {
        return insert(memory, key, nullptr);
    }

    [[nodiscard]] std::expected<bool, DiagnosticCode>
    tryRemove(MemoryDomain& memory, const Key& key, Value& output) noexcept
        requires(kMap)
    {
        const auto removed = erase(memory, key, false, &output);
        return removed ? std::expected<bool, DiagnosticCode>(*removed != 0) : std::unexpected(removed.error());
    }

    [[nodiscard]] std::expected<bool, DiagnosticCode> tryRemove(MemoryDomain& memory, const Key& key) noexcept
        requires(!kMap)
    {
        const auto removed = erase(memory, key, false, nullptr);
        return removed ? std::expected<bool, DiagnosticCode>(*removed != 0) : std::unexpected(removed.error());
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> remove(MemoryDomain& memory, const Key& key) noexcept
    {
        const auto removed = erase(memory, key, false, nullptr);
        if (!removed)
        {
            return std::unexpected(removed.error());
        }
        return *removed != 0 ? std::expected<void, DiagnosticCode>{}
                             : std::unexpected(DiagnosticCode::MissingMapRemoveKey);
    }

    [[nodiscard]] std::expected<std::size_t, DiagnosticCode> removeAll(MemoryDomain& memory, const Key& key) noexcept
        requires(kMulti)
    {
        return erase(memory, key, true, nullptr);
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> clear() noexcept
    {
        if (owner_.get() != nullptr && owner_.get()->state.borrows != 0)
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        owner_.reset();
        return {};
    }

    [[nodiscard]] auto getAll(MemoryDomain& memory, const Key& key) const noexcept
        requires(kMap && kMulti)
    {
        const auto matches = count(key);
        const auto fill = [&](auto& output) noexcept -> std::expected<void, DiagnosticCode>
        {
            if (matches == 0)
            {
                return {};
            }
            const auto range = owner_.get()->entries.equal_range(key);
            for (auto position = range.first; position != range.second; ++position)
            {
                const auto value = mapped(*owner_.get(), position);
                if (!value)
                {
                    return std::unexpected(value.error());
                }
                const auto added = [&]() noexcept
                {
                    if constexpr (InlineValue<Value>)
                    {
                        return output.appendCopy(**value);
                    }
                    else
                    {
                        return appendArrayElement(output, **value);
                    }
                }();
                if (!added)
                {
                    return added;
                }
            }
            return {};
        };
        if constexpr (InlineValue<Value>)
        {
            return InlineArray<Value>::create(memory, matches, fill);
        }
        else
        {
            return DynamicArray<Value>::create(memory, matches, fill);
        }
    }

    class Cursor
    {
    public:
        Cursor() noexcept = default;
        Cursor(const Cursor&) = delete;
        Cursor& operator=(const Cursor&) = delete;
        Cursor(Cursor&&) noexcept = default;
        Cursor& operator=(Cursor&&) noexcept = default;

        [[nodiscard]] bool tryCompleteSnapshotSum(Value& accumulator, Key& key, Value& value,
                                                  Value& pairSum, Value& addition) noexcept
            requires(Kind == ContainerKind::FlatMap && std::same_as<Key, std::int32_t> && std::same_as<Value, Key>)
        {
            const auto* storage = lease_.snapshotStorage();
            if (generation_ != 0 || storage == nullptr || storage->entries.empty() ||
                storage->entries.size() >= std::numeric_limits<std::uint64_t>::max())
            {
                return false;
            }
            const auto count = storage->entries.size();
            const auto* keys = storage->entries.keys().data();
            const auto* values = storage->entries.values().data();
            auto sum = accumulator;
            for (std::size_t i = 0; i < count; ++i)
            {
                sum = runtime::wrappingAdd(sum, runtime::wrappingAdd(keys[i], values[i].value));
            }
            key = keys[count - 1];
            value = values[count - 1].value;
            pairSum = runtime::wrappingAdd(key, value);
            addition = sum;
            accumulator = sum;
            position_ = lease_.get()->entries.end();
            started_ = true;
            positioned_ = false;
            generation_ = static_cast<std::uint64_t>(count) + 1;
            return true;
        }

        [[nodiscard]] std::expected<bool, DiagnosticCode> next() noexcept
        {
            if (!lease_.valid())
            {
                return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
            }
            if (generation_ == std::numeric_limits<std::uint64_t>::max())
            {
                return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
            }
            ++generation_;
            auto* storage = lease_.get();
            if (storage == nullptr)
            {
                positioned_ = false;
                return false;
            }
            if (!started_)
            {
                position_ = storage->entries.begin();
                started_ = true;
            }
            else if (positioned_)
            {
                ++position_;
            }
            positioned_ = position_ != storage->entries.end();
            return positioned_;
        }

        [[nodiscard]] std::uint64_t generation() const noexcept
        {
            return generation_;
        }

        [[nodiscard]] std::expected<const Key*, DiagnosticCode> element(std::uint64_t generation) const noexcept
        {
            if (!lease_.valid() || lease_.get() == nullptr || !positioned_ || generation != generation_)
            {
                return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
            }
            return &entryKey(position_);
        }

        [[nodiscard]] std::expected<const Value*, DiagnosticCode> value(std::uint64_t generation) const noexcept
            requires(kMap)
        {
            if (!lease_.valid() || lease_.get() == nullptr || !positioned_ || generation != generation_)
            {
                return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
            }
            return mapped(*lease_.get(), position_);
        }

    private:
        friend class Associative;
        ContainerStorageLease<Storage> lease_;
        Iterator position_;
        std::uint64_t generation_ = 0;
        bool started_ = false;
        bool positioned_ = false;
    };

    [[nodiscard]] std::expected<Cursor, DiagnosticCode> cursor(ContainerCursorMode mode) const noexcept
    {
        if (mode == ContainerCursorMode::MutableBorrow || (kMap && mode != ContainerCursorMode::Snapshot))
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        auto lease = ContainerStorageLease<Storage>::create(owner_.get(), mode);
        if (!lease)
        {
            return std::unexpected(lease.error());
        }
        Cursor result;
        result.lease_ = std::move(*lease);
        return result;
    }

    template <typename Snapshot>
    [[nodiscard]] std::expected<void, DiagnosticCode> snapshotWorker(Snapshot& snapshot) noexcept
    {
        const auto children = snapshot.children(size() * (kMap ? 2 : 1));
        if (!children)
        {
            return std::unexpected(children.error());
        }
        bool rebuild = !ownsStorage(snapshot.memory) || (kContainsHostObjects && referenceCount() > 1);
        if constexpr (std::same_as<Key, String>)
        {
            if (!rebuild && owner_.get() != nullptr)
            {
                for (auto position = owner_.get()->entries.begin(); position != owner_.get()->entries.end(); ++position)
                {
                    if (!entryKey(position).ownsStorage(snapshot.memory))
                    {
                        rebuild = true;
                        break;
                    }
                }
            }
        }
        if (rebuild)
        {
            // Rebind a cloned key before node insertion. Standard map/set keys
            // are immutable: never const_cast them or pair unordered iterators
            // from different owners while preparing the worker snapshot.
            const auto prepare = [&snapshot](auto& value) noexcept -> std::expected<void, DiagnosticCode>
            {
                return snapshot.visit(value);
            };
            auto replacement = copied(snapshot.memory, {}, prepare);
            if (!replacement)
            {
                return std::unexpected(replacement.error());
            }
            if constexpr (kMap && !kMulti)
            {
                if (replacement->owner_.get() != nullptr)
                {
                    // A worker's independent root has no incoming reference
                    // locator. Never retain a source-domain identity allocation.
                    replacement->owner_.get()->identity() = {};
                }
            }
            owner_ = std::move(replacement->owner_);
            return {};
        }
        if constexpr (kMap && Snapshot::template kNeedsVisit<Value>)
        {
            if (owner_.get() != nullptr)
            {
                for (auto position = owner_.get()->entries.begin(); position != owner_.get()->entries.end(); ++position)
                {
                    const auto value = mapped(*owner_.get(), position);
                    if (!value)
                    {
                        return std::unexpected(value.error());
                    }
                    const auto prepared = snapshot.visit(**value);
                    if (!prepared)
                    {
                        return prepared;
                    }
                }
            }
        }
        // Scalar keys need no visit; String keys were checked above and their
        // same-domain snapshot operation is a no-op.
        return {};
    }

private:
    [[nodiscard]] static std::expected<void, DiagnosticCode> checkGeneration(const Storage& storage) noexcept
    {
        if constexpr (kMap && !kMulti)
        {
            if (storage.identity().identity &&
                storage.identity().generation == std::numeric_limits<std::uint64_t>::max())
            {
                return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
            }
        }
        return {};
    }

    static void advanceGeneration(Storage& storage) noexcept
    {
        if constexpr (kMap && !kMulti)
        {
            if (storage.identity().identity)
            {
                ++storage.identity().generation;
            }
        }
    }

    Owner owner_;

    [[nodiscard]] static const Key& entryKey(const Iterator& position) noexcept
    {
        if constexpr (kMap)
        {
            return position->first;
        }
        else
        {
            return *position;
        }
    }

    [[nodiscard]] static std::expected<Value*, DiagnosticCode> mapped(Storage& storage,
                                                                      const Iterator& position) noexcept
        requires(kMap)
    {
        if constexpr (kPool)
        {
            return storage.pool().get(position->second);
        }
        else if constexpr (kFlat)
        {
            return &position->second.value;
        }
        else
        {
            return &position->second.get();
        }
    }

    [[nodiscard]] static std::size_t maximumFlatCount(const Keys& keys, const Values& values) noexcept
        requires(kFlat && kMap)
    {
        constexpr auto kMaximumBytes = static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max());
        constexpr auto kPhysicalMaximum = std::min(kMaximumBytes / sizeof(Key), kMaximumBytes / sizeof(FlatValue));
        const auto keyMaximum = keys.max_size();
        const auto valueMaximum = values.max_size();
        return std::min(std::min(keyMaximum, valueMaximum), kPhysicalMaximum);
    }

    [[nodiscard]] static constexpr std::size_t
    grownFlatCapacity(std::size_t capacity, std::size_t count, std::size_t maximum) noexcept
    {
        const auto growth =
            capacity <= maximum ? std::min<std::size_t>(maximum - capacity, std::max(capacity, std::size_t{1})) : 0;
        return std::max<std::size_t>(count, capacity <= maximum ? capacity + growth : maximum);
    }

    [[nodiscard]] static std::expected<void, DiagnosticCode> reserveFlat(Storage& storage, std::size_t count) noexcept
        requires(kFlat && kMap)
    {
        return containAllocation(
            [&]() -> std::expected<void, DiagnosticCode>
            {
                auto& entries = storage.entries;
                const auto capacity = std::min(entries.keys().capacity(), entries.values().capacity());
                if (capacity >= count)
                {
                    return {};
                }
                const auto maximum = maximumFlatCount(entries.keys(), entries.values());
                if (count > maximum)
                {
                    return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
                }
                auto next = grownFlatCapacity(capacity, count, maximum);
                if constexpr (std::has_single_bit(sizeof(Key)) && std::has_single_bit(sizeof(FlatValue)))
                {
                    if (capacity == 0 && count == 1)
                    {
                        // Initial power-of-two slots can use already charged padding
                        // and meet an original growth milestone without constructing values.
                        constexpr auto kInitialCapacity =
                            std::min(MemoryDomain::allocationBytes(sizeof(Key)) / sizeof(Key),
                                     MemoryDomain::allocationBytes(sizeof(FlatValue)) / sizeof(FlatValue));
                        next = std::min(maximum, kInitialCapacity);
                    }
                }
                // Keep published sequences attached while capacity is prepared.
                // Either reserve can fail without changing their logical values;
                // extracting a checked sequence could instead fail during move.
                entries.keys().reserveCapacity(next);
                entries.values().reserveCapacity(next);
                return {};
            });
    }

    template <typename Preparation>
    [[nodiscard]] static std::expected<void, DiagnosticCode>
    appendNode(Storage& storage, const Key& key, const Value* value, bool orderedEnd, Preparation& prepare) noexcept
        requires(!kFlat)
    {
        return containAllocation(
            [&]() -> std::expected<void, DiagnosticCode>
            {
                auto copiedKey = cloneElement(key);
                if (!copiedKey)
                {
                    return std::unexpected(copiedKey.error());
                }
                const auto preparedKey = prepare(*copiedKey);
                if (!preparedKey)
                {
                    return preparedKey;
                }
                const auto insertNode = [&](auto&&... arguments)
                {
                    if constexpr (kTree && kMulti)
                    {
                        if (!orderedEnd)
                        {
                            // Unhinted multi insertion appends to the equivalent-key group.
                            return storage.entries.emplace(std::forward<decltype(arguments)>(arguments)...);
                        }
                    }
                    return storage.entries.emplace_hint(storage.entries.end(),
                                                        std::forward<decltype(arguments)>(arguments)...);
                };
                if constexpr (kMap)
                {
                    const auto position = insertNode(
                        std::piecewise_construct, std::forward_as_tuple(std::move(*copiedKey)), std::tuple<>{});
                    const auto copied = position->second.copyConstruct(*value);
                    if (!copied)
                    {
                        storage.entries.erase(position);
                        return copied;
                    }
                    const auto prepared = prepare(position->second.get());
                    if (!prepared)
                    {
                        position->second.destroy();
                        storage.entries.erase(position);
                        return prepared;
                    }
                }
                else
                {
                    insertNode(std::move(*copiedKey));
                }
                return {};
            });
    }

    template <typename Preparation>
    [[nodiscard]] static std::expected<FlatValue, DiagnosticCode>
    flatValue(Storage& storage, const Value& value, Preparation& prepare) noexcept
        requires(kFlat && kMap)
    {
        if constexpr (kPool)
        {
            auto handle = storage.pool().copy(value);
            if (!handle)
            {
                return std::unexpected(handle.error());
            }
            const auto pointer = storage.pool().get(*handle);
            const auto prepared = prepare(**pointer);
            if (!prepared)
            {
                static_cast<void>(storage.pool().erase(*handle));
                return std::unexpected(prepared.error());
            }
            return *handle;
        }
        else
        {
            auto copied = cloneElement(value);
            if (!copied)
            {
                return std::unexpected(copied.error());
            }
            const auto prepared = prepare(*copied);
            if (!prepared)
            {
                return std::unexpected(prepared.error());
            }
            return FlatValue(std::move(*copied));
        }
    }

    [[nodiscard]] static std::expected<void, DiagnosticCode>
    append(Storage& storage, const Key& key, const Value* value, std::ptrdiff_t position = -1) noexcept
    {
        const auto generation = checkGeneration(storage);
        if (!generation)
        {
            return generation;
        }
        if (storage.entries.size() == storage.entries.max_size() ||
            storage.entries.size() == static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) / 2)
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
        CopyPreparation prepare;
        if constexpr (!kFlat)
        {
            const auto added = appendNode(storage, key, value, false, prepare);
            if (added)
            {
                advanceGeneration(storage);
            }
            return added;
        }
        else
        {
            return containAllocation(
                [&]() -> std::expected<void, DiagnosticCode>
                {
                    auto copiedKey = cloneElement(key);
                    if (!copiedKey)
                    {
                        return std::unexpected(copiedKey.error());
                    }
                    if constexpr (kMap)
                    {
                        // Prepare an aliased mapped input before reserve can
                        // relocate direct cells in the committed value vector.
                        auto copiedValue = flatValue(storage, *value, prepare);
                        if (!copiedValue)
                        {
                            return std::unexpected(copiedValue.error());
                        }
                        const auto capacity = reserveFlat(storage, storage.entries.size() + 1);
                        if (!capacity)
                        {
                            if constexpr (kPool)
                            {
                                static_cast<void>(storage.pool().erase(*copiedValue));
                            }
                            return capacity;
                        }
                        static_assert(std::is_nothrow_move_constructible_v<FlatValue> &&
                                      std::is_nothrow_move_assignable_v<FlatValue>);
                        try
                        {
                            if constexpr (kMulti)
                            {
                                storage.entries.emplace(std::move(*copiedKey), std::move(*copiedValue));
                            }
                            else
                            {
                                storage.entries.emplace_hint(position < 0 ? storage.entries.end()
                                                                          : storage.entries.begin() + position,
                                                             std::move(*copiedKey),
                                                             std::move(*copiedValue));
                            }
                        }
                        catch (...)
                        {
                            if constexpr (kPool)
                            {
                                static_cast<void>(storage.pool().erase(*copiedValue));
                            }
                            throw;
                        }
                    }
                    else
                    {
                        // flat_set owns one vector and provides no capacity view.
                        // Its checked STL insertion grows that sequence directly.
                        storage.entries.emplace(std::move(*copiedKey));
                    }
                    advanceGeneration(storage);
                    return {};
                });
        }
    }

    template <bool CheckDuplicate = true>
    [[nodiscard]] std::expected<bool, DiagnosticCode>
    insert(MemoryDomain& memory, const Key& key, const Value* value) noexcept
    {
        const auto checked = checkContainerMutation(owner_.get(), memory, true);
        if (!checked)
        {
            return std::unexpected(checked.error());
        }
        if constexpr (CheckDuplicate && !kMulti)
        {
            if (owner_.get() != nullptr && owner_.get()->entries.contains(key))
            {
                return false;
            }
        }
        if (owner_.get() == nullptr || referenceCount() > 1)
        {
            CopyPlan plan;
            plan.appendEntry = true;
            // A null owner has no entries to copy. Keep the same unpublished
            // replacement and one allocation/append/publication path.
            auto replacement = owner_.get() != nullptr ? copied(memory, plan, CopyPreparation{})
                                                       : std::expected<Associative, DiagnosticCode>(std::in_place);
            if (!replacement)
            {
                return std::unexpected(replacement.error());
            }
            if (replacement->owner_.get() == nullptr)
            {
                auto allocated = Owner::create(memory);
                if (!allocated)
                {
                    return std::unexpected(allocated.error());
                }
                replacement->owner_ = std::move(*allocated);
            }
            const auto added = append(*replacement->owner_.get(), key, value);
            if (!added)
            {
                return std::unexpected(added.error());
            }
            owner_ = std::move(replacement->owner_);
        }
        else
        {
            const auto added = append(*owner_.get(), key, value);
            if (!added)
            {
                return std::unexpected(added.error());
            }
        }
        return true;
    }

    template <typename Preparation>
    [[nodiscard]] std::expected<Associative, DiagnosticCode>
    copied(MemoryDomain& memory, CopyPlan plan, Preparation prepare) const noexcept
    {
        return containAllocation(
            [&]() -> std::expected<Associative, DiagnosticCode>
            {
                Associative result;
                if (size() == 0)
                {
                    return result;
                }
                auto* const sourceStorage = owner_.get();
                auto allocated = Owner::create(memory);
                if (!allocated)
                {
                    return std::unexpected(allocated.error());
                }
                result.owner_ = std::move(*allocated);
                auto& destination = *result.owner_.get();
                if constexpr (kMap && !kMulti)
                {
                    destination.identity() = owner_.get()->identity();
                }
                // Node containers copy directly into their unpublished backend.
                // Only flat containers need temporary sequences for publication.
                auto keys = [&]()
                {
                    if constexpr (kFlat && !kMap)
                    {
                        // Keep the standard vector backend for sets. Its range
                        // constructor can report iterator bookkeeping failures;
                        // returning a prvalue avoids a noexcept vector move.
                        const std::move_iterator<Key*> empty;
                        return Keys(empty, empty, typename Keys::allocator_type(&memory));
                    }
                    else
                    {
                        return std::conditional_t<kFlat, Keys, EmptyCopyBuffer>(&memory);
                    }
                }();
                std::conditional_t<kFlat && kMap, Values, EmptyCopyBuffer> values(&memory);
                if constexpr (kFlat)
                {
                    auto capacity = size();
                    if constexpr (kMap)
                    {
                        const auto maximum = maximumFlatCount(keys, values);
                        constexpr auto kAppendLimit =
                            static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) / 2;
                        if (plan.appendEntry && capacity < maximum && capacity != kAppendLimit)
                        {
                            // An admitted append would grow these just-copied
                            // sequences immediately. Allocate its final capacity
                            // once, preserving the same bounded growth policy.
                            capacity = grownFlatCapacity(capacity, capacity + 1, maximum);
                        }
                    }
                    else
                    {
                        constexpr auto kAppendLimit =
                            static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) / 2;
                        const auto maximum = keys.max_size();
                        if (plan.appendEntry && capacity < maximum && capacity != kAppendLimit)
                        {
                            // Prepare geometric spare room before copying. Reserving
                            // only one extra key would immediately grow on the next append.
                            const auto growth = std::min<std::size_t>(
                                maximum - capacity, std::max<std::size_t>(capacity / 2, std::size_t{1}));
                            capacity += growth;
                        }
                    }
                    keys.reserve(capacity);
                    if constexpr (kMap)
                    {
                        values.reserve(capacity);
                    }
                }
                else if constexpr (!kTree)
                {
                    // A hash container can still have quadratic
                    // collision work. Reserving once prevents repeated rehash;
                    // it does not claim a portable worst-case linear copy bound.
                    auto capacity = size();
                    if (plan.appendEntry && capacity < destination.entries.max_size())
                    {
                        ++capacity;
                    }
                    destination.entries.reserve(capacity);
                }
                // Preparation only touches cloned values in unpublished storage.
                // The original owner and its iteration boundary stay unchanged.
                const auto last = sourceStorage->entries.end();
                bool skip = false;
                for (auto position = sourceStorage->entries.begin(); position != last; ++position)
                {
                    if (plan.first != nullptr && position == *plan.first && plan.replacement == nullptr)
                    {
                        skip = true;
                    }
                    if (plan.last != nullptr && position == *plan.last)
                    {
                        skip = false;
                    }
                    if (skip)
                    {
                        continue;
                    }
                    const Value* value = nullptr;
                    if constexpr (kMap)
                    {
                        const auto source = mapped(*sourceStorage, position);
                        if (!source)
                        {
                            return std::unexpected(source.error());
                        }
                        value = plan.first != nullptr && position == *plan.first ? plan.replacement : *source;
                    }
                    if constexpr (kFlat)
                    {
                        auto key = cloneElement(entryKey(position));
                        if (!key)
                        {
                            return std::unexpected(key.error());
                        }
                        const auto prepared = prepare(*key);
                        if (!prepared)
                        {
                            return std::unexpected(prepared.error());
                        }
                        keys.push_back(std::move(*key));
                        if constexpr (kMap && kPool)
                        {
                            auto copiedValue = flatValue(destination, *value, prepare);
                            if (!copiedValue)
                            {
                                return std::unexpected(copiedValue.error());
                            }
                            values.push_back(std::move(*copiedValue));
                        }
                        else if constexpr (kMap)
                        {
                            auto copiedValue = cloneElement(*value);
                            if (!copiedValue)
                            {
                                return std::unexpected(copiedValue.error());
                            }
                            const auto preparedValue = prepare(*copiedValue);
                            if (!preparedValue)
                            {
                                return std::unexpected(preparedValue.error());
                            }
                            // Construct the final cell directly. An intermediate
                            // expected<FlatValue> adds owner moves and cleanup.
                            values.emplace_back(std::move(*copiedValue));
                        }
                    }
                    else
                    {
                        const auto added = appendNode(destination, entryKey(position), value, true, prepare);
                        if (!added)
                        {
                            return std::unexpected(added.error());
                        }
                    }
                }
                // One publication after a single ordered walk. In particular,
                // no repeated replace/sorted hardening scan inside flat COW.
                if constexpr (kFlat && kMap)
                {
                    destination.entries.replace(std::move(keys), std::move(values));
                }
                else if constexpr (kFlat)
                {
                    destination.entries.replace(std::move(keys));
                }
                return result;
            });
    }

    [[nodiscard]] std::expected<std::size_t, DiagnosticCode>
    erase(MemoryDomain& memory, const Key& key, bool all, Value* output) noexcept
    {
        const auto checked = checkContainerMutation(owner_.get(), memory, true);
        if (!checked)
        {
            return std::unexpected(checked.error());
        }
        if (owner_.get() == nullptr)
        {
            return 0;
        }
        auto range = [&]
        {
            if constexpr (kFlat || kTree)
            {
                return owner_.get()->entries.equal_range(key);
            }
            else
            {
                return owner_.get()->entries.selectErase(key, all);
            }
        }();
        if (range.first == range.second)
        {
            return 0;
        }
        const auto generation = checkGeneration(*owner_.get());
        if (!generation)
        {
            return std::unexpected(generation.error());
        }
        if (!all)
        {
            range.second = std::next(range.first);
        }
        const auto removed = [&]
        {
            if constexpr (kFlat || kTree)
            {
                return static_cast<std::size_t>(std::distance(range.first, range.second));
            }
            else
            {
                return range.count;
            }
        }();
        Associative replacement;
        if (referenceCount() > 1)
        {
            auto copiedValue = copied(memory, CopyPlan{&range.first, &range.second, nullptr}, CopyPreparation{});
            if (!copiedValue)
            {
                return std::unexpected(copiedValue.error());
            }
            replacement = std::move(*copiedValue);
        }
        if constexpr (kMap)
        {
            if (output != nullptr)
            {
                const auto value = mapped(*owner_.get(), range.first);
                if (!value)
                {
                    return std::unexpected(value.error());
                }
                const auto assigned =
                    referenceCount() > 1 ? assignValue(*output, **value) : moveValue(*output, **value);
                if (!assigned)
                {
                    return std::unexpected(assigned.error());
                }
            }
        }
        if (referenceCount() > 1)
        {
            if (replacement.owner_.get() != nullptr)
            {
                advanceGeneration(*replacement.owner_.get());
            }
            owner_ = std::move(replacement.owner_);
            return removed;
        }
        if constexpr (kNeedsMappedCleanup)
        {
            const auto destroyed = owner_.get()->destroyMappedRange(range.first, range.second);
            if (!destroyed)
            {
                return std::unexpected(destroyed.error());
            }
        }
        if constexpr (kFlat || kTree)
        {
            owner_.get()->entries.erase(range.first, range.second);
        }
        else
        {
            owner_.get()->entries.erase(range);
        }
        advanceGeneration(*owner_.get());
        return removed;
    }
};

template <typename Key, ContainerKind Kind> using Set = Associative<Key, NoMappedValue, Kind>;

} // namespace litrity::cpp_runtime
