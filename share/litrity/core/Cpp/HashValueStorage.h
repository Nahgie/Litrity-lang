#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iterator>
#include <limits>
#include <memory>
#include <memory_resource>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>

namespace litrity::cpp_runtime
{

// A node stays at its final address until erased. Each bucket occupies one
// contiguous segment of the forward chain; its directory entry points to the
// predecessor of that segment. No second per-node iteration link is needed.
template <class Key, class Mapped, class Hash, class Equal, bool IsMap, bool IsMulti> class HashValueStorage
{
    static_assert(std::is_nothrow_move_constructible_v<Key> && std::is_nothrow_destructible_v<Key>);
    static_assert(std::is_nothrow_invocable_v<Hash, const Key&> &&
                  std::is_nothrow_invocable_v<Equal, const Key&, const Key&>);
    struct Node;

    struct Link
    {
        Node* next = nullptr;
    };

    using NodeValue = std::conditional_t<IsMap, std::pair<const Key, Mapped>, const Key>;
    static_assert(std::is_nothrow_destructible_v<NodeValue>);

    struct Node : Link
    {
        template <class... Arguments>
        explicit Node(std::size_t hashValue, Arguments&&... arguments)
            : hash(hashValue)
            , value(std::forward<Arguments>(arguments)...)
        {
        }

        std::size_t hash;
        NodeValue value;
    };

public:
    using value_type = std::conditional_t<IsMap, std::pair<const Key, Mapped>, Key>;
    using size_type = std::size_t;

    template <bool IsConst> class Iterator
    {
    public:
        using iterator_category = std::forward_iterator_tag;
        using iterator_concept = std::forward_iterator_tag;
        using value_type = HashValueStorage::value_type;
        using difference_type = std::ptrdiff_t;
        using reference = std::conditional_t<IsConst || !IsMap, const value_type&, value_type&>;
        using pointer = std::conditional_t<IsConst || !IsMap, const value_type*, value_type*>;

        Iterator() noexcept = default;

        template <bool OtherConst>
        Iterator(const Iterator<OtherConst>& other) noexcept
            requires(IsConst && !OtherConst)
            : node_(other.node_)
        {
        }

        [[nodiscard]] reference operator*() const noexcept
        {
            if (node_ == nullptr)
            {
                std::terminate();
            }
            return node_->value;
        }

        [[nodiscard]] pointer operator->() const noexcept
        {
            return std::addressof(**this);
        }

        Iterator& operator++() noexcept
        {
            if (node_ == nullptr)
            {
                std::terminate();
            }
            node_ = node_->next;
            return *this;
        }

        Iterator operator++(int) noexcept
        {
            auto previous = *this;
            ++*this;
            return previous;
        }

        friend bool operator==(const Iterator&, const Iterator&) noexcept = default;

    private:
        friend class HashValueStorage;
        template <bool> friend class Iterator;
        Node* node_ = nullptr;

        explicit Iterator(Node* node) noexcept
            : node_(node)
        {
        }
    };

    using iterator = Iterator<false>;
    using const_iterator = Iterator<true>;

    class EraseSelection
    {
    public:
        iterator first;
        iterator second;
        size_type count;

    private:
        friend class HashValueStorage;
        Link* previous_;

        EraseSelection(Node* firstNode, Node* lastNode, size_type selectedCount, Link* previous) noexcept
            : first(firstNode)
            , second(lastNode)
            , count(selectedCount)
            , previous_(previous)
        {
        }
    };

    explicit HashValueStorage(std::pmr::memory_resource* memory) noexcept
        : memory_(memory)
    {
        if (memory == nullptr)
        {
            std::terminate();
        }
    }

    HashValueStorage(const HashValueStorage&) = delete;
    HashValueStorage& operator=(const HashValueStorage&) = delete;
    HashValueStorage(HashValueStorage&&) = delete;
    HashValueStorage& operator=(HashValueStorage&&) = delete;

    ~HashValueStorage()
    {
        auto* node = before_.next;
        while (node != nullptr)
        {
            auto* next = node->next;
            destroyNode(node);
            node = next;
        }
        if (buckets_ != nullptr)
        {
            std::pmr::polymorphic_allocator<Link*>(memory_).deallocate(buckets_, bucketCount_);
        }
    }

    [[nodiscard]] iterator begin() noexcept
    {
        return iterator(before_.next);
    }

    [[nodiscard]] const_iterator begin() const noexcept
    {
        return const_iterator(before_.next);
    }

    [[nodiscard]] iterator end() noexcept
    {
        return iterator();
    }

    [[nodiscard]] const_iterator end() const noexcept
    {
        return const_iterator();
    }

    [[nodiscard]] size_type size() const noexcept
    {
        return size_;
    }

    [[nodiscard]] bool empty() const noexcept
    {
        return size_ == 0;
    }

    [[nodiscard]] static constexpr size_type max_size() noexcept
    {
        constexpr auto kMaximum = std::min(
            static_cast<size_type>(std::numeric_limits<std::ptrdiff_t>::max()) / sizeof(Node),
            std::bit_floor(static_cast<size_type>(std::numeric_limits<std::ptrdiff_t>::max()) / sizeof(Link*)));
        return kMaximum;
    }

    [[nodiscard]] iterator find(const Key& key) noexcept
    {
        return iterator(findNode(hashKey(key), key));
    }

    [[nodiscard]] const_iterator find(const Key& key) const noexcept
    {
        return const_iterator(findNode(hashKey(key), key));
    }

    [[nodiscard]] bool contains(const Key& key) const noexcept
    {
        return findNode(hashKey(key), key) != nullptr;
    }

    [[nodiscard]] std::pair<iterator, iterator> equal_range(const Key& key) noexcept
    {
        auto* first = findNode(hashKey(key), key);
        return {iterator(first), iterator(groupEnd(first, key))};
    }

    [[nodiscard]] std::pair<const_iterator, const_iterator> equal_range(const Key& key) const noexcept
    {
        auto* first = findNode(hashKey(key), key);
        return {const_iterator(first), const_iterator(groupEnd(first, key))};
    }

    [[nodiscard]] size_type count(const Key& key) const noexcept
    {
        const auto hash = hashKey(key);
        auto* first = findNode(hash, key);
        if constexpr (IsMulti)
        {
            if (first == nullptr)
            {
                return 0;
            }
            size_type result = 1;
            auto* next = first->next;
            while (next != nullptr && matchesKey(*next, hash, key))
            {
                ++result;
                next = next->next;
            }
            return result;
        }
        else
        {
            return first != nullptr;
        }
    }

    // Consume immediately while this table's topology is unchanged. The owner
    // can prepare outputs or destroy mapped payloads between selection and erase;
    // neither operation changes nodes, links or the bucket directory.
    [[nodiscard]] EraseSelection selectErase(const Key& key, bool all) noexcept
    {
        if (bucketCount_ == 0)
        {
            return {nullptr, nullptr, 0, nullptr};
        }
        const auto hash = hashKey(key);
        const auto bucket = bucketIndex(hash);
        auto* previous = buckets_[bucket];
        if (previous == nullptr)
        {
            return {nullptr, nullptr, 0, nullptr};
        }
        auto* node = previous->next;
        while (node != nullptr)
        {
            if (matchesKey(*node, hash, key))
            {
                size_type selectedCount = 1;
                auto* last = node->next;
                if constexpr (IsMulti)
                {
                    if (all)
                    {
                        while (last != nullptr && matchesKey(*last, hash, key))
                        {
                            ++selectedCount;
                            last = last->next;
                        }
                    }
                }
                return {node, last, selectedCount, previous};
            }
            if (bucketIndex(node->hash) != bucket)
            {
                break;
            }
            previous = node;
            node = node->next;
        }
        return {nullptr, nullptr, 0, nullptr};
    }

    iterator erase(const EraseSelection& selected) noexcept
    {
        if (selected.first == selected.second)
        {
            return selected.second;
        }
        return eraseNodes(selected.previous_, selected.first.node_, selected.second.node_);
    }

    void reserve(size_type requested)
    {
        if (requested > max_size())
        {
            throw std::length_error("hash value storage limit");
        }
        if (requested <= bucketCount_)
        {
            return;
        }
        const auto count = std::max(size_type{8}, std::bit_ceil(requested));
        const auto shift = static_cast<std::uint32_t>(std::countl_zero(count) + 1);
        auto allocator = std::pmr::polymorphic_allocator<Link*>(memory_);
        auto** replacement = allocator.allocate(count);
        std::uninitialized_value_construct_n(replacement, count);

        // All fallible work is complete. During partition each directory entry
        // stores a circular chain's tail, whose next points to its first node.
        // Appending preserves each bucket's order in one visit per original node.
        // The retired directory is no longer queried. Use it to queue the first
        // node of each occupied replacement bucket: occupied <= size_ <=
        // bucketCount_. An empty table queues nothing, including initial reserve.
        size_type occupied = 0;
        auto* node = before_.next;
        while (node != nullptr)
        {
            auto* next = node->next;
            const auto bucket = node->hash >> shift;
            auto* tail = replacement[bucket];
            if (tail == nullptr)
            {
                node->next = node;
                buckets_[occupied++] = node;
            }
            else
            {
                node->next = tail->next;
                tail->next = node;
            }
            replacement[bucket] = node;
            node = next;
        }
        before_.next = nullptr;
        Link* previous = &before_;
        for (size_type index = 0; index != occupied; ++index)
        {
            const auto bucket = static_cast<Node*>(buckets_[index])->hash >> shift;
            auto* tail = replacement[bucket];
            auto* first = tail->next;
            tail->next = nullptr;
            previous->next = first;
            replacement[bucket] = previous;
            previous = tail;
        }
        auto** retired = buckets_;
        const auto retiredCount = bucketCount_;
        buckets_ = replacement;
        bucketCount_ = count;
        bucketShift_ = shift;
        if (retired != nullptr)
        {
            allocator.deallocate(retired, retiredCount);
        }
    }

    template <class... KeyArguments, class... MappedArguments>
    iterator emplace_hint(iterator,
                          std::piecewise_construct_t,
                          std::tuple<KeyArguments...> keyArguments,
                          std::tuple<MappedArguments...> mappedArguments)
        requires IsMap
    {
        static_assert(sizeof...(KeyArguments) == 1);
        const auto hash = hashKey(std::get<0>(keyArguments));
        return insertNode(hash, std::piecewise_construct, std::move(keyArguments), std::move(mappedArguments));
    }

    iterator emplace_hint(iterator, Key&& key)
        requires(!IsMap)
    {
        const auto hash = hashKey(key);
        return insertNode(hash, std::move(key));
    }

    iterator erase(iterator position) noexcept
    {
        if (position == end())
        {
            std::terminate();
        }
        return erase(position, std::next(position));
    }

    iterator erase(iterator first, iterator last) noexcept
    {
        if (first == last)
        {
            return last;
        }
        return eraseNodes(predecessor(first.node_), first.node_, last.node_);
    }

private:
    iterator eraseNodes(Link* previous, Node* node, Node* last) noexcept
    {
        auto bucket = bucketIndex(node->hash);
        while (node != last)
        {
            if (node == nullptr)
            {
                std::terminate();
            }
            auto* next = node->next;
            const auto nextBucket = next == nullptr ? bucket : bucketIndex(next->hash);
            if (next == nullptr || nextBucket != bucket)
            {
                if (buckets_[bucket] == previous)
                {
                    buckets_[bucket] = nullptr;
                }
                if (next != nullptr)
                {
                    buckets_[nextBucket] = previous;
                }
            }
            previous->next = next;
            --size_;
            destroyNode(node);
            node = next;
            bucket = nextBucket;
        }
        return iterator(last);
    }

    Link before_;
    size_type size_ = 0;
    std::pmr::memory_resource* memory_;
    Link** buckets_ = nullptr;
    size_type bucketCount_ = 0;
    std::uint32_t bucketShift_ = 0;

    // Keep the high bits of a width-sized product. Repeating this bit pattern
    // also covers size_t widths other than 32 and 64; an odd multiplier preserves
    // distinct full hashes modulo 2^width. uintmax_t avoids small-integer promotion.
    static constexpr size_type kHashMultiplier = []
    {
        constexpr std::uintmax_t kPattern = 0x9e3779b97f4a7c15ULL;
        std::uintmax_t value = 0;
        for (std::uint32_t bit = 0; bit != std::numeric_limits<size_type>::digits; ++bit)
        {
            value = (value << 1) | ((kPattern >> (63U - bit % 64U)) & 1U);
        }
        return static_cast<size_type>(value | 1U);
    }();

    [[nodiscard]] static const Key& keyOf(const Node& node) noexcept
    {
        if constexpr (IsMap)
        {
            return node.value.first;
        }
        else
        {
            return node.value;
        }
    }

    [[nodiscard]] static size_type hashKey(const Key& key) noexcept
    {
        return static_cast<size_type>(static_cast<std::uintmax_t>(Hash{}(key)) * kHashMultiplier);
    }

    [[nodiscard]] static bool matchesKey(const Node& node, size_type hash, const Key& key) noexcept
    {
        if constexpr (std::is_integral_v<Key> || std::is_enum_v<Key>)
        {
            // Equal keys have equal hashes. A direct scalar comparison can prove
            // a hit without loading its cached hash; expensive keys retain it.
            return Equal{}(keyOf(node), key);
        }
        else
        {
            return node.hash == hash && Equal{}(keyOf(node), key);
        }
    }

    [[nodiscard]] size_type bucketIndex(size_type hash) const noexcept
    {
        // An allocated directory has at least eight power-of-two buckets, so
        // reserve establishes a shift strictly smaller than the size_t width.
        // Every result is below its directory size; private directory access
        // uses this invariant without repeating an element bounds check.
        return hash >> bucketShift_;
    }

    [[nodiscard]] Node* findNode(size_type hash, const Key& key) const noexcept
    {
        if (bucketCount_ == 0)
        {
            return nullptr;
        }
        const auto bucket = bucketIndex(hash);
        const auto* previous = buckets_[bucket];
        if (previous == nullptr)
        {
            return nullptr;
        }
        auto* node = previous->next;
        while (node != nullptr)
        {
            if (matchesKey(*node, hash, key))
            {
                return node;
            }
            if (bucketIndex(node->hash) != bucket)
            {
                return nullptr;
            }
            node = node->next;
        }
        return nullptr;
    }

    [[nodiscard]] static Node* groupEnd(Node* first, const Key& key) noexcept
    {
        if (first == nullptr)
        {
            return nullptr;
        }
        auto* next = first->next;
        if constexpr (IsMulti)
        {
            while (next != nullptr && matchesKey(*next, first->hash, key))
            {
                next = next->next;
            }
        }
        return next;
    }

    [[nodiscard]] Link* predecessor(Node* target) noexcept
    {
        if (target == nullptr || bucketCount_ == 0)
        {
            std::terminate();
        }
        const auto bucket = bucketIndex(target->hash);
        auto* previous = buckets_[bucket];
        while (previous != nullptr && previous->next != target)
        {
            auto* next = previous->next;
            if (next == nullptr || bucketIndex(next->hash) != bucket)
            {
                std::terminate();
            }
            previous = next;
        }
        if (previous == nullptr)
        {
            std::terminate();
        }
        return previous;
    }

    template <class... Arguments> iterator insertNode(size_type hash, Arguments&&... arguments)
    {
        if (size_ == max_size())
        {
            throw std::length_error("hash value storage limit");
        }
        auto allocator = std::pmr::polymorphic_allocator<Node>(memory_);
        auto* node = allocator.allocate(1);
        try
        {
            std::construct_at(node, hash, std::forward<Arguments>(arguments)...);
        }
        catch (...)
        {
            allocator.deallocate(node, 1);
            throw;
        }
        try
        {
            if (size_ == bucketCount_)
            {
                reserve(size_ + 1);
            }
        }
        catch (...)
        {
            destroyNode(node);
            throw;
        }
        const auto bucket = bucketIndex(hash);
        auto* previous = buckets_[bucket];
        if (previous == nullptr)
        {
            node->next = before_.next;
            if (node->next != nullptr)
            {
                buckets_[bucketIndex(node->next->hash)] = node;
            }
            before_.next = node;
            buckets_[bucket] = &before_;
        }
        else
        {
            // Prepending to an existing equivalent group is constant-time once
            // found and retains group contiguity. Hash multi order is unspecified.
            auto* current = previous->next;
            while (current != nullptr)
            {
                if (matchesKey(*current, hash, keyOf(*node)))
                {
                    if constexpr (!IsMulti)
                    {
                        destroyNode(node);
                        throw std::logic_error("duplicate private hash insertion");
                    }
                    else
                    {
                        // Equal keys have equal hashes, so this successor is in the
                        // same bucket. No following bucket predecessor can change.
                        node->next = current;
                        previous->next = node;
                        ++size_;
                        return iterator(node);
                    }
                }
                if (bucketIndex(current->hash) != bucket)
                {
                    break;
                }
                previous = current;
                current = current->next;
            }
            node->next = current;
            previous->next = node;
            if (current != nullptr && bucketIndex(current->hash) != bucket)
            {
                buckets_[bucketIndex(current->hash)] = node;
            }
        }
        ++size_;
        return iterator(node);
    }

    void destroyNode(Node* node) noexcept
    {
        std::destroy_at(node);
        std::pmr::polymorphic_allocator<Node>(memory_).deallocate(node, 1);
    }
};

} // namespace litrity::cpp_runtime
