#pragma once

#include "Runtime/ContainerKind.h"
#include "VM/Value.h"

#include <atomic>
#include <deque>
#include <flat_map>
#include <flat_set>
#include <list>
#include <map>
#include <mdspan>
#include <queue>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <variant>

namespace litrity::detail
{
class VmKeyLess
{
public:
    [[nodiscard]] bool operator()(const VmValue& left, const VmValue& right) const noexcept;
    [[nodiscard]] static bool sameType(const VmValue& left, const VmValue& right) noexcept;
};

class VmKeyEqual
{
public:
    [[nodiscard]] bool operator()(const VmValue& left, const VmValue& right) const noexcept;
};

class VmKeyHash
{
public:
    [[nodiscard]] std::size_t operator()(const VmValue& key) const;
};

using VmCells = runtime::ResourceVector<VmValue>;
using VmDeque = std::deque<VmValue, runtime::ResourceAllocator<VmValue>>;
using VmList = std::list<VmValue, runtime::ResourceAllocator<VmValue>>;
using VmPairAllocator = runtime::ResourceAllocator<std::pair<const VmValue, VmValue>>;
using VmFlatMap = std::flat_map<VmValue, VmValue, VmKeyLess, VmCells, VmCells>;
using VmFlatMultimap = std::flat_multimap<VmValue, VmValue, VmKeyLess, VmCells, VmCells>;
using VmFlatSet = std::flat_set<VmValue, VmKeyLess, VmCells>;
using VmFlatMultiset = std::flat_multiset<VmValue, VmKeyLess, VmCells>;
using VmTreeMap = std::map<VmValue, VmValue, VmKeyLess, VmPairAllocator>;
using VmTreeMultimap = std::multimap<VmValue, VmValue, VmKeyLess, VmPairAllocator>;
using VmTreeSet = std::set<VmValue, VmKeyLess, runtime::ResourceAllocator<VmValue>>;
using VmTreeMultiset = std::multiset<VmValue, VmKeyLess, runtime::ResourceAllocator<VmValue>>;
using VmHashMap = std::unordered_map<VmValue, VmValue, VmKeyHash, VmKeyEqual, VmPairAllocator>;
using VmHashMultimap = std::unordered_multimap<VmValue, VmValue, VmKeyHash, VmKeyEqual, VmPairAllocator>;
using VmHashSet = std::unordered_set<VmValue, VmKeyHash, VmKeyEqual, runtime::ResourceAllocator<VmValue>>;
using VmHashMultiset = std::unordered_multiset<VmValue, VmKeyHash, VmKeyEqual, runtime::ResourceAllocator<VmValue>>;

// The adapter's backing deque is visible only to private ownership traversals.
// Litrity queue operations are still exactly the std::queue FIFO operations.
class VmQueue : public std::queue<VmValue, VmDeque>
{
public:
    explicit VmQueue(runtime::ResourceAllocator<VmValue> allocator)
        : std::queue<VmValue, VmDeque>(allocator)
    {
    }

    [[nodiscard]] VmDeque& ownershipCells() noexcept
    {
        return c;
    }

    [[nodiscard]] const VmDeque& ownershipCells() const noexcept
    {
        return c;
    }
};

template <ContainerKind Kind, class Cells> class VmContainerAlternative
{
public:
    static constexpr ContainerKind kind = Kind;
    using CellsType = Cells;

    explicit VmContainerAlternative(std::pmr::memory_resource* resource)
        : cells(runtime::ResourceAllocator<VmValue>(resource))
    {
    }

    VmContainerAlternative(const VmContainerAlternative& source)
        requires(Kind == ContainerKind::Deque || Kind == ContainerKind::Queue)
        : cells(source.iterable().get_allocator())
    {
        // Complete the deque before copying fallible owned fields. Its destructor
        // then reclaims partial elements and blocks if a field copy fails.
        iterable().assign(source.iterable().begin(), source.iterable().end());
    }

    VmContainerAlternative(const VmContainerAlternative&)
        requires(Kind != ContainerKind::Deque && Kind != ContainerKind::Queue)
    = default;

    VmContainerAlternative(VmContainerAlternative&&) = default;
    VmContainerAlternative& operator=(const VmContainerAlternative&) = default;
    VmContainerAlternative& operator=(VmContainerAlternative&&) = default;

    Cells cells;

    [[nodiscard]] auto& iterable() noexcept
    {
        if constexpr (Kind == ContainerKind::Queue)
        {
            return cells.ownershipCells();
        }
        else
        {
            return cells;
        }
    }

    [[nodiscard]] const auto& iterable() const noexcept
    {
        if constexpr (Kind == ContainerKind::Queue)
        {
            return cells.ownershipCells();
        }
        else
        {
            return cells;
        }
    }
};

template <> class VmContainerAlternative<ContainerKind::Matrix, VmCells>
{
public:
    static constexpr ContainerKind kind = ContainerKind::Matrix;
    using CellsType = VmCells;

    explicit VmContainerAlternative(std::pmr::memory_resource* resource)
        : cells(runtime::ResourceAllocator<VmValue>(resource))
        , integers(runtime::ResourceAllocator<std::int32_t>(resource))
    {
    }

    VmCells cells;
    runtime::ResourceVector<std::int32_t> integers;

    [[nodiscard]] VmCells& iterable() noexcept
    {
        return cells;
    }

    [[nodiscard]] const VmCells& iterable() const noexcept
    {
        return cells;
    }
};

using VmMatrixStorage = VmContainerAlternative<ContainerKind::Matrix, VmCells>;

using VmContainerStorageData = std::variant<VmContainerAlternative<ContainerKind::List, VmList>,
                                            VmContainerAlternative<ContainerKind::Queue, VmQueue>,
                                            VmContainerAlternative<ContainerKind::Deque, VmDeque>,
                                            VmContainerAlternative<ContainerKind::FlatMap, VmFlatMap>,
                                            VmContainerAlternative<ContainerKind::FlatMultimap, VmFlatMultimap>,
                                            VmContainerAlternative<ContainerKind::FlatSet, VmFlatSet>,
                                            VmContainerAlternative<ContainerKind::FlatMultiset, VmFlatMultiset>,
                                            VmContainerAlternative<ContainerKind::TreeMap, VmTreeMap>,
                                            VmContainerAlternative<ContainerKind::TreeMultimap, VmTreeMultimap>,
                                            VmContainerAlternative<ContainerKind::TreeSet, VmTreeSet>,
                                            VmContainerAlternative<ContainerKind::TreeMultiset, VmTreeMultiset>,
                                            VmContainerAlternative<ContainerKind::HashMap, VmHashMap>,
                                            VmContainerAlternative<ContainerKind::HashMultimap, VmHashMultimap>,
                                            VmContainerAlternative<ContainerKind::HashSet, VmHashSet>,
                                            VmContainerAlternative<ContainerKind::HashMultiset, VmHashMultiset>,
                                            VmContainerAlternative<ContainerKind::Matrix, VmCells>>;

class VmContainerStorage
{
public:
    VmContainerStorage(ContainerKind kind, std::pmr::memory_resource* resource);
    ~VmContainerStorage();
    VmContainerStorage(const VmContainerStorage& source);
    // Hash-multi COW removal preserves the association selected before copying.
    VmContainerStorage(const VmContainerStorage& source, const VmValue& excludedMapped);
    VmContainerStorage& operator=(const VmContainerStorage&) = delete;

    [[nodiscard]] ContainerKind kind() const noexcept;
    [[nodiscard]] std::pmr::memory_resource* resource() const noexcept;
    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] std::size_t rows() const noexcept;
    [[nodiscard]] std::size_t columns() const noexcept;
    [[nodiscard]] VmValue* indexed(std::size_t index);
    [[nodiscard]] const VmValue* readMatrix(std::size_t index, VmValue& scratch) const;
    [[nodiscard]] bool packedMatrix() const noexcept;
    void materializeMatrix();
    void writeMatrix(std::size_t index, const VmValue& value);
    [[nodiscard]] VmValue* coordinate(std::size_t row, std::size_t column);
    [[nodiscard]] VmValue* front();
    [[nodiscard]] const VmValue* front() const;
    [[nodiscard]] VmValue* back();
    [[nodiscard]] const VmValue* back() const;
    // Disposal only: the caller owns this dying storage exclusively. Retire
    // empty endpoints in disposal order and return the next owned value in place.
    // Endpoint removal cannot allocate or move survivors, and keys remain const.
    [[nodiscard]] VmValue* nextOwnedValue() noexcept;
    void push(const VmValue& value, bool atFront);
    void pop(bool atFront);
    void clear();
    void resize(std::size_t rows, std::size_t columns, const VmValue& fill);
    // Prepare a shared matrix's final shape without copying discarded cells.
    // Publication belongs to the caller; this storage and its aliases stay intact.
    [[nodiscard]] std::shared_ptr<VmContainerStorage>
    resizedCopy(std::size_t rows, std::size_t columns, const VmValue& fill) const;
    [[nodiscard]] const VmValue* find(const VmValue& key) const;
    [[nodiscard]] const VmValue* findFirst(const VmValue& key) const;
    [[nodiscard]] VmValue* findMapped(const VmValue& key);
    [[nodiscard]] std::size_t count(const VmValue& key) const;
    // Unique map insertion replaces only when requested; multi insertion always adds.
    [[nodiscard]] bool insert(const VmValue& key, const VmValue* value, bool replace);
    // Snapshot construction only: the key is already adopted into this storage
    // domain. The exact new mapped cell is returned, including duplicate keys.
    // Flat alternatives use one bulk replace instead of repeated insertion.
    [[nodiscard]] VmValue* appendSnapshot(const VmValue& key, const VmValue& value);
    [[nodiscard]] std::size_t remove(const VmValue& key, bool all);
    [[nodiscard]] std::optional<VmValue> takeMapped(const VmValue& key);
    void appendMatches(const VmValue& key, VmCells& destination) const;
    // Flat-map indexed traversal is retained for the existing verified map
    // instructions. New family traversal uses the typed cursor below.
    [[nodiscard]] const VmCells& flatKeys() const;
    [[nodiscard]] const VmCells& flatMapped() const;
    [[nodiscard]] std::optional<std::size_t> flatIndex(const VmValue& key) const;
    [[nodiscard]] std::optional<std::size_t> flatStringIndex(std::string_view key) const;
    void reserveFlat(std::size_t count);
    void replaceFlat(VmCells keys, VmCells values);
    void replaceMatrix(VmCells values, std::size_t rows, std::size_t columns);

    // Pins retain lifetime without becoming independent COW owners. One cursor
    // owns one pin, regardless of the number of handles to that cursor.
    void pin() noexcept;
    void unpin() noexcept;
    [[nodiscard]] std::size_t pins() const noexcept;
    [[nodiscard]] std::uint64_t generation() const noexcept;
    [[nodiscard]] const std::shared_ptr<const std::byte>& mappedIdentity();
    [[nodiscard]] const std::shared_ptr<const std::byte>& existingMappedIdentity() const noexcept;
    [[nodiscard]] bool matchesMappedOwner(const std::weak_ptr<const std::byte>& identity,
                                          std::uint64_t generation) const noexcept;

    template <class Visitor> decltype(auto) visit(Visitor&& visitor)
    {
        return std::visit(std::forward<Visitor>(visitor), data_);
    }

    template <class Visitor> decltype(auto) visit(Visitor&& visitor) const
    {
        return std::visit(std::forward<Visitor>(visitor), data_);
    }

    template <class Alternative> [[nodiscard]] Alternative& as()
    {
        return std::get<Alternative>(data_);
    }

    template <class Alternative> [[nodiscard]] const Alternative& as() const
    {
        return std::get<Alternative>(data_);
    }

private:
    std::pmr::memory_resource* resource_;
    VmContainerStorageData data_;
    std::size_t rows_ = 0;
    std::size_t columns_ = 0;
    std::atomic<std::size_t> pins_ = 0;
    std::uint64_t generation_ = 0;
    std::shared_ptr<const std::byte> mappedIdentity_;
    [[nodiscard]] VmValue* nextOwnedContainerValue() noexcept;
    void invalidateMappedOwners();
};

// A typed iterator is kept across steps; no list indexing or associative scan
// is repeated by foreach, worker transfer, or ownership traversal.
template <class Alternative, bool Constant> class VmContainerIterator
{
public:
    static constexpr ContainerKind kind = Alternative::kind;
    using Owner = std::conditional_t<Constant, const Alternative, Alternative>;
    using Iterator = decltype(std::declval<Owner&>().iterable().begin());
    Iterator next;
    Iterator end;
};

template <bool Constant> struct VmPackedMatrixIterator
{
    const VmContainerStorage* owner;
    std::size_t index;
    std::conditional_t<Constant, VmValue, VmValue*> scratch;
};

template <bool Constant, class Sequence> class VmContainerIteratorTypes;

template <bool Constant, std::size_t... Index> class VmContainerIteratorTypes<Constant, std::index_sequence<Index...>>
{
public:
    using Type =
        std::variant<std::monostate,
                     VmPackedMatrixIterator<Constant>,
                     VmContainerIterator<std::variant_alternative_t<Index, VmContainerStorageData>, Constant>...>;
};

// Keys remain const even in the mutable traversal. No const_cast is used to
// obtain an apparent writable set element or associative key.
class VmContainerCell
{
public:
    const VmValue* key = nullptr;
    const VmValue* value = nullptr;
    VmValue* writable = nullptr;
};

template <bool Constant> class VmContainerWalker
{
public:
    using Owner = std::conditional_t<Constant, const VmContainerStorage, VmContainerStorage>;
    using Iterators = typename VmContainerIteratorTypes<Constant, std::make_index_sequence<16>>::Type;

    VmContainerWalker() = default;

    explicit VmContainerWalker(Owner& owner, VmValue* readBuffer = nullptr)
    {
        if (owner.packedMatrix())
        {
            if constexpr (Constant)
            {
                iterators_.template emplace<VmPackedMatrixIterator<true>>(
                    &owner, 0U, VmValue{.managed = VmManagedPayload(owner.resource())});
                return;
            }
            else if (readBuffer)
            {
                iterators_.template emplace<VmPackedMatrixIterator<false>>(&owner, 0U, readBuffer);
                return;
            }
            else
            {
                owner.materializeMatrix();
            }
        }
        iterators_ = owner.visit(
            [](auto& alternative) -> Iterators
            {
                using Alternative = std::remove_cvref_t<decltype(alternative)>;
                using Iterator = VmContainerIterator<Alternative, Constant>;
                return Iterator{alternative.iterable().begin(), alternative.iterable().end()};
            });
    }

    [[nodiscard]] VmContainerCell next()
    {
        return std::visit(
            [](auto& iterator) -> VmContainerCell
            {
                using Iterator = std::remove_cvref_t<decltype(iterator)>;
                if constexpr (std::is_same_v<Iterator, VmPackedMatrixIterator<Constant>>)
                {
                    auto& scratch = [&]() -> VmValue&
                    {
                        if constexpr (Constant)
                        {
                            return iterator.scratch;
                        }
                        else
                        {
                            return *iterator.scratch;
                        }
                    }();
                    const auto* value = iterator.owner->readMatrix(iterator.index, scratch);
                    iterator.index += value != nullptr;
                    return {nullptr, value, nullptr};
                }
                else if constexpr (std::is_same_v<Iterator, std::monostate>)
                {
                    return {};
                }
                else
                {
                    if (iterator.next == iterator.end)
                    {
                        return {};
                    }
                    const auto current = iterator.next++;
                    if constexpr (isMapContainerKind(Iterator::kind))
                    {
                        if constexpr (Constant)
                        {
                            return {&current->first, &current->second, nullptr};
                        }
                        else
                        {
                            return {&current->first, &current->second, &current->second};
                        }
                    }
                    else if constexpr (isSetContainerKind(Iterator::kind))
                    {
                        return {&*current, &*current, nullptr};
                    }
                    else if constexpr (Constant)
                    {
                        return {nullptr, &*current, nullptr};
                    }
                    else
                    {
                        return {nullptr, &*current, &*current};
                    }
                }
            },
            iterators_);
    }

private:
    Iterators iterators_;
};
} // namespace litrity::detail
