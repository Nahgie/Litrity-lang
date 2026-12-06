#pragma once

#include "Runtime/PhysicalSize.h"
#include "Cpp/LibraryAggregate.h"
#include "Cpp/ReferencePublication.h"
#include "Cpp/PathReference.h"

#include <cstdint>
#include <array>
#include <cstring>
#include <map>
#include <memory_resource>
#include <cstddef>
#include <limits>

namespace litrity::cpp_runtime
{

// The header lives in the same allocation as its immutable view/payload. Plain
// reference counts are confined to one exclusively borrowed public owner.
struct LibraryMutationBlock
{
    std::size_t references = 1;
    const void* view = nullptr;

    void retain() noexcept
    {
        ++references;
    }

    void release() noexcept
    {
        if (--references == 0)
        {
            delete[] reinterpret_cast<std::byte*>(this);
        }
    }
};

// Reuse raw map-node allocations only. Map erasure ends every value lifetime;
// a later insertion constructs a fresh node in an exactly matching block.
// Fixed metadata makes an upstream allocation failure leave this cache unchanged.
class LibraryMutationResource final : public std::pmr::memory_resource
{
public:
    explicit LibraryMutationResource(std::pmr::memory_resource& upstream = *std::pmr::new_delete_resource()) noexcept
        : upstream_(&upstream)
    {
    }

    LibraryMutationResource(const LibraryMutationResource&) = delete;
    LibraryMutationResource& operator=(const LibraryMutationResource&) = delete;

    ~LibraryMutationResource() noexcept override
    {
        for (std::size_t index = 0; index < count_; ++index)
        {
            const auto& block = blocks_[index];
            upstream_->deallocate(block.data, block.bytes, block.alignment);
        }
    }

private:
    struct Block
    {
        void* data;
        std::size_t bytes;
        std::size_t alignment;
    };

    static constexpr std::size_t kMaximumBlocks = 8;
    static constexpr std::size_t kMaximumBytes = ::litrity::runtime::physicalSizeLimit(std::uint64_t{64} * 1024U);

    [[nodiscard]] void* do_allocate(std::size_t bytes, std::size_t alignment) override
    {
        // The common same-node request finds the last returned block immediately.
        for (auto index = count_; index != 0; --index)
        {
            const auto& block = blocks_[index - 1];
            if (block.bytes == bytes && block.alignment == alignment)
            {
                auto* result = block.data;
                retainedBytes_ -= bytes;
                blocks_[index - 1] = blocks_[--count_];
                return result;
            }
        }
        return upstream_->allocate(bytes, alignment);
    }

    void do_deallocate(void* data, std::size_t bytes, std::size_t alignment) noexcept override
    {
        if (count_ < kMaximumBlocks && bytes <= kMaximumBytes - retainedBytes_)
        {
            blocks_[count_++] = {data, bytes, alignment};
            retainedBytes_ += bytes;
            return;
        }
        upstream_->deallocate(data, bytes, alignment);
    }

    [[nodiscard]] bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override
    {
        return this == &other;
    }

    std::pmr::memory_resource* upstream_;
    std::array<Block, kMaximumBlocks> blocks_;
    std::size_t count_ = 0;
    std::size_t retainedBytes_ = 0;
};

// A result's original contiguous allocation remains its base. Only independently
// replaced managed subtrees need additional ownership records. Scalar writes
// never create a record. Nodes are addressed by stable tree iterators, so a
// prepared publication does not allocate or move metadata during commit.
class LibraryMutationStorage
{
public:
    struct Node
    {
        Node* parent = nullptr;
        Node* first = nullptr;
        Node* previous = nullptr;
        Node* next = nullptr;
        std::size_t index = 0;
        LibraryMutationBlock* storage = nullptr;
        std::size_t capacity = 0;
    };

    explicit LibraryMutationStorage(std::pmr::memory_resource& upstream = *std::pmr::new_delete_resource())
        : pool_(upstream)
        , nodes_(&pool_)
    {
    }

    LibraryMutationStorage(const LibraryMutationStorage&) = delete;
    LibraryMutationStorage& operator=(const LibraryMutationStorage&) = delete;

    ~LibraryMutationStorage()
    {
        // The map owns every record directly. Destruction never recurses through
        // a user-shaped nested value and every independently allocated block is
        // released exactly once, even after a partially prepared write.
        for (const auto& entry : nodes_)
        {
            if (entry.second.storage)
            {
                entry.second.storage->release();
            }
        }
        if (root_.storage)
        {
            root_.storage->release();
        }
    }

    [[nodiscard]] Node& root() noexcept
    {
        return root_;
    }

    [[nodiscard]] Node* find(Node& parent, std::size_t index) noexcept
    {
        const auto found = nodes_.find(Key{&parent, index});
        return found == nodes_.end() ? nullptr : &found->second;
    }

    [[nodiscard]] std::expected<Node*, DiagnosticCode> child(Node& parent, std::size_t index) noexcept
    {
        return containAllocation(
            [&]() -> std::expected<Node*, DiagnosticCode>
            {
                const auto [entry, inserted] = nodes_.try_emplace(Key{&parent, index});
                auto& result = entry->second;
                if (inserted)
                {
                    result.parent = &parent;
                    result.index = index;
                    result.next = parent.first;
                    if (result.next)
                    {
                        result.next->previous = &result;
                    }
                    parent.first = &result;
                }
                else if (parent.first != &result)
                {
                    // A prepared fill brings its consecutive new slots to the
                    // front. Commit can visit exactly that prefix without a
                    // lookup, allocation or a scan of old array elements.
                    result.previous->next = result.next;
                    if (result.next)
                    {
                        result.next->previous = result.previous;
                    }
                    result.previous = nullptr;
                    result.next = parent.first;
                    parent.first->previous = &result;
                    parent.first = &result;
                }
                return &result;
            });
    }

    // Child blocks no longer belong to the replacement. The base allocation is
    // owned by the public root separately and is never released here.
    void replace(Node& node, LibraryMutationBlock* storage, std::size_t capacity) noexcept
    {
        clearChildren(node);
        if (node.storage)
        {
            node.storage->release();
        }
        node.storage = storage;
        node.capacity = capacity;
    }

    void clearChildren(Node& node) noexcept
    {
        auto* current = node.first;
        while (current)
        {
            if (current->first)
            {
                current = current->first;
                continue;
            }
            auto* parent = current->parent;
            unlink(*current);
            if (parent == &node)
            {
                current = node.first;
            }
            else
            {
                current = parent;
            }
        }
    }

    void eraseChildrenFrom(Node& parent, std::size_t begin) noexcept
    {
        auto* child = parent.first;
        while (child)
        {
            auto* next = child->next;
            if (child->index >= begin)
            {
                clearChildren(*child);
                unlink(*child);
            }
            child = next;
        }
    }

    void discardPreparedChildren(Node& parent, std::size_t begin) noexcept
    {
        // child() puts every newly prepared slot at the front. Slots past the
        // current public extent have no committed payload or capacity yet.
        // Stop at existing metadata; failed preparation scans only its prefix.
        while (parent.first && parent.first->index >= begin && !parent.first->storage && !parent.first->first &&
               parent.first->capacity == 0)
        {
            unlink(*parent.first);
        }
    }

    void pruneEmpty(Node& node) noexcept
    {
        auto* current = &node;
        while (current->parent && !current->storage && !current->first && current->capacity == 0)
        {
            auto* parent = current->parent;
            unlink(*current);
            current = parent;
        }
    }

    void removeElement(Node& parent, std::size_t index) noexcept
    {
        auto first = nodes_.lower_bound(Key{&parent, index});
        if (first != nodes_.end() && first->first.parent == &parent && first->first.index == index)
        {
            clearChildren(first->second);
            unlink(first->second);
        }
        // Extracted map nodes keep their allocation and address. Processing in
        // increasing order vacates each destination key before the next shift.
        auto current = nodes_.lower_bound(Key{&parent, index});
        while (current != nodes_.end() && current->first.parent == &parent)
        {
            auto next = std::next(current);
            auto entry = nodes_.extract(current);
            --entry.key().index;
            --entry.mapped().index;
            nodes_.insert(std::move(entry));
            current = next;
        }
    }

private:
    struct Key
    {
        const Node* parent;
        std::size_t index;
    };

    struct Order
    {
        [[nodiscard]] bool operator()(const Key& left, const Key& right) const noexcept
        {
            const auto order = std::less<const Node*>{};
            return left.parent == right.parent ? left.index < right.index : order(left.parent, right.parent);
        }
    };

    void unlink(Node& node) noexcept
    {
        if (node.previous)
        {
            node.previous->next = node.next;
        }
        else
        {
            node.parent->first = node.next;
        }
        if (node.next)
        {
            node.next->previous = node.previous;
        }
        if (node.storage)
        {
            node.storage->release();
        }
        nodes_.erase(Key{node.parent, node.index});
    }

    Node root_;
    LibraryMutationResource pool_;
    std::pmr::map<Key, Node, Order> nodes_;
};

template <typename Graph, typename Array, typename View, std::size_t Type, std::size_t Child>
struct LibraryEditedArrayGraph
{
    static constexpr std::size_t kMaximumDepth = Graph::kMaximumDepth;
    using ChildView = std::remove_const_t<std::remove_pointer_t<decltype(View::data)>>;

    struct Input
    {
        const Array& source;
        const ReferenceArrayEdit& edit;
        std::size_t capacity;
    };

    [[nodiscard]] static std::expected<std::optional<LibraryGraphNode>, DiagnosticCode>
    exportNext(LibraryGraphNode& node, LibraryGraphArena& arena) noexcept
    {
        if (node.type != Type)
        {
            return Graph::exportNext(node, arena);
        }
        // Validated type graphs are acyclic: this exact array type cannot be a
        // descendant of itself. Only this root uses the edited sequence adapter.
        const auto& input = *static_cast<const Input*>(node.source);
        auto* output = static_cast<View*>(node.destination);
        if (node.next == 0)
        {
            const auto cells = arena.template allocate<ChildView>(input.capacity);
            if (!cells)
            {
                return std::unexpected(cells.error());
            }
            node.elements = *cells;
            if (output)
            {
                *output = {*cells, input.edit.count};
            }
        }
        if (node.next == input.edit.count)
        {
            return std::optional<LibraryGraphNode>{};
        }
        if constexpr (!Graph::indirectMutable(Child))
        {
            if (input.edit.count > input.source.size() && node.next > input.source.size())
            {
                // Each public element has its own scalar/descriptor cell. A
                // repeated fill whose descendants contain no mutable cells can
                // share the first fill's immutable bytes within this one arena.
                if (node.elements)
                {
                    auto* cells = static_cast<ChildView*>(node.elements);
                    std::fill(cells + node.next, cells + input.edit.count, cells[input.source.size()]);
                }
                node.next = input.edit.count;
                return std::optional<LibraryGraphNode>{};
            }
        }
        auto index = node.next++;
        const void* value = input.edit.element;
        if (input.edit.kind == ReferenceArrayEditKind::Remove && index >= input.edit.index)
        {
            ++index;
        }
        if (index < input.source.size())
        {
            const auto element = input.source.element(index);
            if (!element)
            {
                return std::unexpected(element.error());
            }
            value = *element;
        }
        if (!value)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        auto* destination = node.elements ? static_cast<ChildView*>(node.elements) + node.next - 1 : nullptr;
        return LibraryGraphNode{value, destination, Child};
    }
};

template <typename Graph, typename View, std::size_t Child> struct LibraryRepeatedGraph
{
    static constexpr std::size_t kMaximumDepth = Graph::kMaximumDepth + 1;

    struct Input
    {
        const void* value;
        std::size_t count;
    };

    struct Output
    {
        View* values;
        std::size_t count;
    };

    [[nodiscard]] static std::expected<std::optional<LibraryGraphNode>, DiagnosticCode>
    exportNext(LibraryGraphNode& node, LibraryGraphArena& arena) noexcept
    {
        if (node.type != std::numeric_limits<std::size_t>::max())
        {
            return Graph::exportNext(node, arena);
        }
        const auto& input = *static_cast<const Input*>(node.source);
        if (node.next == 0)
        {
            const auto cells = arena.template allocate<View>(input.count);
            if (!cells)
            {
                return std::unexpected(cells.error());
            }
            node.elements = *cells;
            if (node.destination)
            {
                *static_cast<Output*>(node.destination) = {*cells, input.count};
            }
        }
        if (node.next == input.count)
        {
            return std::optional<LibraryGraphNode>{};
        }
        auto* destination = node.elements ? static_cast<View*>(node.elements) + node.next : nullptr;
        ++node.next;
        return LibraryGraphNode{input.value, destination, Child};
    }
};

// This context exists only for one admitted synchronous call. The owner and all
// borrowed descriptors remain alive through joined execution. Generated exact
// graph policies validate private types and select the real public subobject;
// no reinterpretation of a different public layout is permitted.
template <typename Graph> class LibraryPublishedRoot
{
public:
    using Install = void (*)(void*, void*&, std::byte*, const void*) noexcept;

    LibraryPublishedRoot(MemoryDomain& memory,
                         void* owner,
                         void* root,
                         std::size_t type,
                         void*& mutations,
                         std::size_t& capacity,
                         Install install) noexcept
        : memory_(memory)
        , owner_(owner)
        , root_(root)
        , type_(type)
        , mutations_(mutations)
        , capacity_(capacity)
        , install_(install)
        , publication_{this, prepare, publishScalar, publishBuffer, prepareArray}
    {
    }

    [[nodiscard]] ReferencePublication* publication() noexcept
    {
        return &publication_;
    }

    template <typename Value, typename View, std::size_t Type>
    [[nodiscard]] std::expected<ReferencePublicationStage, DiagnosticCode>
    stage(LibraryGraphNode target, const void* candidate, std::span<const ReferencePathStep> path) noexcept
    {
        if constexpr (std::is_arithmetic_v<Value>)
        {
            static_assert(sizeof(View) <= ReferencePublicationStageData{}.scalar.size());
            View converted;
            LibraryGraphNode node{candidate, &converted, Type};
            LibraryGraphArena arena;
            const auto checked = Graph::exportNext(node, arena);
            if (!checked || *checked)
            {
                return std::unexpected(checked ? DiagnosticCode::InternalFailure : checked.error());
            }
            ReferencePublicationStageData data;
            data.target = target.destination;
            std::memcpy(data.scalar.data(), &converted, sizeof(View));
            return ReferencePublicationStage{data,
                                             [](auto& prepared) noexcept
                                             {
                                                 View value;
                                                 std::memcpy(&value, prepared.scalar.data(), sizeof(View));
                                                 *static_cast<View*>(prepared.target) = value;
                                             },
                                             nullptr};
        }
        else
        {
            auto copied = LibraryAggregateBuffer<View>::template copy<Graph, Type, LibraryMutationBlock>(
                memory_, *static_cast<const Value*>(candidate));
            if (!copied)
            {
                return std::unexpected(copied.error());
            }
            return stageCopied(target,
                               *copied,
                               path,
                               [&]() noexcept -> std::size_t
                               {
                                   if constexpr (requires { static_cast<const Value*>(candidate)->size(); })
                                   {
                                       return static_cast<const Value*>(candidate)->size();
                                   }
                                   else
                                   {
                                       return 0;
                                   }
                               }());
        }
    }

    template <typename Array, typename View, std::size_t Type, std::size_t Child>
    [[nodiscard]] std::expected<ReferencePublicationStage, DiagnosticCode>
    stageArray(LibraryGraphNode target,
               const void* candidate,
               std::span<const ReferencePathStep> path,
               const ReferenceArrayEdit& edit) noexcept
    {
        using Edited = LibraryEditedArrayGraph<Graph, Array, View, Type, Child>;
        using ChildView = typename Edited::ChildView;
        const auto& source = *static_cast<const Array*>(candidate);
        auto& view = *static_cast<View*>(target.destination);
        auto* node = findOwnership(path);
        const auto savedCapacity = path.empty() ? capacity_ : (node ? node->capacity : 0);
        const auto capacity = std::max<std::size_t>(view.size, savedCapacity);
        if (view.size != source.size() ||
            (edit.count > view.size && (!edit.element || edit.elementType != Graph::privateIdentity(Child))))
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        if (edit.count > capacity)
        {
            constexpr auto kMaximum =
                static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) / sizeof(ChildView);
            if (edit.count > kMaximum)
            {
                return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
            }
            const auto grown = capacity > kMaximum / 2 ? kMaximum : std::max<std::size_t>(std::size_t{4}, capacity * 2);
            const auto nextCapacity = std::max<std::size_t>(edit.count, grown);
            const typename Edited::Input input{source, edit, nextCapacity};
            auto copied =
                LibraryAggregateBuffer<View>::template copy<Edited, Type, LibraryMutationBlock>(memory_, input);
            if (!copied)
            {
                return std::unexpected(copied.error());
            }
            return stageCopied(target, *copied, path, nextCapacity);
        }

        ReferencePublicationStageData data;
        data.context = this;
        data.target = &view;
        data.size = edit.count;
        data.tag = edit.index;
        data.scalar.back() = static_cast<std::byte>(edit.kind);
        data.scalar[data.scalar.size() - 2] = static_cast<std::byte>(path.empty());
        if (edit.count > view.size)
        {
            if constexpr (std::is_arithmetic_v<ChildView> || std::is_enum_v<ChildView>)
            {
                static_assert(sizeof(ChildView) < data.scalar.size());
                ChildView converted;
                LibraryGraphNode child{edit.element, &converted, Child};
                LibraryGraphArena arena;
                const auto checked = Graph::exportNext(child, arena);
                if (!checked || *checked)
                {
                    return std::unexpected(checked ? DiagnosticCode::InternalFailure : checked.error());
                }
                std::memcpy(data.scalar.data(), &converted, sizeof(ChildView));
            }
            else
            {
                using Pointer = typename decltype(source.element(std::size_t{}))::value_type;
                using Value = std::remove_const_t<std::remove_pointer_t<Pointer>>;
                using Repeated = LibraryRepeatedGraph<Graph, ChildView, Child>;
                const auto makeBlock = [&]() noexcept -> std::expected<LibraryMutationBlock*, DiagnosticCode>
                {
                    if constexpr (Graph::indirectMutable(Child))
                    {
                        const typename Repeated::Input input{edit.element, edit.count - view.size};
                        auto copied = LibraryAggregateBuffer<typename Repeated::Output>::
                            template copy<Repeated, std::numeric_limits<std::size_t>::max(), LibraryMutationBlock>(
                                memory_, input);
                        if (!copied)
                        {
                            return std::unexpected(copied.error());
                        }
                        const typename Repeated::Output* output = nullptr;
                        auto* block = reinterpret_cast<LibraryMutationBlock*>(copied->releaseOwnership(output));
                        block->view = output;
                        return block;
                    }
                    else
                    {
                        auto copied =
                            LibraryAggregateBuffer<ChildView>::template copy<Graph, Child, LibraryMutationBlock>(
                                memory_, *static_cast<const Value*>(edit.element));
                        if (!copied)
                        {
                            return std::unexpected(copied.error());
                        }
                        const ChildView* output = nullptr;
                        auto* block = reinterpret_cast<LibraryMutationBlock*>(copied->releaseOwnership(output));
                        block->view = output;
                        return block;
                    }
                };
                const auto copied = makeBlock();
                if (!copied)
                {
                    return std::unexpected(copied.error());
                }
                auto* block = *copied;
                const auto owner = ownershipAt(path);
                if (!owner)
                {
                    block->release();
                    return std::unexpected(owner.error());
                }
                node = *owner;
                // Bring exactly the prepared destination range to the front.
                // Failure removes that empty prefix; only the bounded raw-node
                // cache may retain its allocations after the records die.
                for (auto index = view.size; index < edit.count; ++index)
                {
                    const auto child = mutations().child(*node, index);
                    if (!child)
                    {
                        block->release();
                        mutations().discardPreparedChildren(*node, view.size);
                        mutations().pruneEmpty(*node);
                        return std::unexpected(child.error());
                    }
                }
                data.prepared = block;
            }
        }
        data.auxiliary = node;
        return ReferencePublicationStage{
            data,
            [](auto& prepared) noexcept
            {
                auto& context = *static_cast<LibraryPublishedRoot*>(prepared.context);
                auto& output = *static_cast<View*>(prepared.target);
                auto* destination = const_cast<ChildView*>(output.data);
                auto* owner = static_cast<LibraryMutationStorage::Node*>(prepared.auxiliary);
                const auto kind =
                    static_cast<ReferenceArrayEditKind>(std::to_integer<std::uint8_t>(prepared.scalar.back()));
                const auto oldSize = output.size;
                if (prepared.scalar[prepared.scalar.size() - 2] != std::byte{})
                {
                    context.capacity_ = std::max(context.capacity_, oldSize);
                }
                else if (owner)
                {
                    owner->capacity = std::max(owner->capacity, oldSize);
                }
                if (prepared.size > oldSize)
                {
                    if constexpr (std::is_arithmetic_v<ChildView> || std::is_enum_v<ChildView>)
                    {
                        ChildView value;
                        std::memcpy(&value, prepared.scalar.data(), sizeof(ChildView));
                        std::fill(destination + oldSize, destination + prepared.size, value);
                    }
                    else
                    {
                        auto* block = static_cast<LibraryMutationBlock*>(prepared.prepared);
                        auto* child = owner->first;
                        for (auto index = oldSize; index < prepared.size; ++index)
                        {
                            auto* next = child->next;
                            // The prepared prefix has one node per new slot.
                            // Its count is bounded by the checked array extent,
                            // so these private references cannot overflow.
                            block->retain();
                            context.mutations().replace(*child, block, 0);
                            if constexpr (Graph::indirectMutable(Child))
                            {
                                using Repeated = LibraryRepeatedGraph<Graph, ChildView, Child>;
                                const auto& values = *static_cast<const typename Repeated::Output*>(block->view);
                                destination[child->index] = values.values[child->index - oldSize];
                            }
                            else
                            {
                                destination[child->index] = *static_cast<const ChildView*>(block->view);
                            }
                            child = next;
                        }
                        block->release();
                    }
                }
                else if (kind == ReferenceArrayEditKind::Remove)
                {
                    std::move(destination + prepared.tag + 1, destination + oldSize, destination + prepared.tag);
                    if (owner)
                    {
                        context.mutations().removeElement(*owner, prepared.tag);
                    }
                }
                else if (owner)
                {
                    context.mutations().eraseChildrenFrom(*owner, prepared.size);
                }
                output.size = prepared.size;
                if (prepared.scalar[prepared.scalar.size() - 2] != std::byte{})
                {
                    context.install_(context.owner_, context.root_, nullptr, &output);
                }
            },
            [](auto& prepared) noexcept
            {
                if (auto* block = static_cast<LibraryMutationBlock*>(prepared.prepared))
                {
                    block->release();
                    auto& context = *static_cast<LibraryPublishedRoot*>(prepared.context);
                    auto& owner = *static_cast<LibraryMutationStorage::Node*>(prepared.auxiliary);
                    const auto& output = *static_cast<const View*>(prepared.target);
                    context.mutations().discardPreparedChildren(owner, output.size);
                    context.mutations().pruneEmpty(owner);
                }
            }};
    }

private:
    template <typename View>
    [[nodiscard]] std::expected<ReferencePublicationStage, DiagnosticCode>
    stageCopied(LibraryGraphNode target,
                LibraryAggregateBuffer<View>& copied,
                std::span<const ReferencePathStep> path,
                std::size_t capacity) noexcept
    {
        LibraryMutationStorage::Node* ownership = nullptr;
        if (!path.empty())
        {
            const auto selected = ownershipAt(path);
            if (!selected)
            {
                return std::unexpected(selected.error());
            }
            ownership = *selected;
        }
        const View* view = nullptr;
        auto* storage = copied.releaseOwnership(view);
        auto* block = reinterpret_cast<LibraryMutationBlock*>(storage);
        block->view = view;
        ReferencePublicationStageData data;
        data.context = this;
        data.target = target.destination;
        data.prepared = storage;
        data.auxiliary = ownership;
        data.size = capacity;
        return ReferencePublicationStage{
            data,
            [](auto& prepared) noexcept
            {
                auto& context = *static_cast<LibraryPublishedRoot*>(prepared.context);
                auto* block = static_cast<LibraryMutationBlock*>(prepared.prepared);
                const auto* value = static_cast<const View*>(block->view);
                if (auto* node = static_cast<LibraryMutationStorage::Node*>(prepared.auxiliary))
                {
                    // Every descriptor is an actually mutable subobject of
                    // an owned block; the public accessors expose it as const.
                    *static_cast<View*>(prepared.target) = *value;
                    context.mutations().replace(*node, block, prepared.size);
                }
                else
                {
                    if (context.mutations_)
                    {
                        context.mutations().clearChildren(context.mutations().root());
                    }
                    context.install_(context.owner_, context.root_, reinterpret_cast<std::byte*>(block), value);
                    context.capacity_ = prepared.size;
                }
            },
            [](auto& prepared) noexcept
            {
                static_cast<LibraryMutationBlock*>(prepared.prepared)->release();
                if (auto* node = static_cast<LibraryMutationStorage::Node*>(prepared.auxiliary))
                {
                    auto& context = *static_cast<LibraryPublishedRoot*>(prepared.context);
                    context.mutations().pruneEmpty(*node);
                }
            }};
    }

    [[nodiscard]] LibraryMutationStorage& mutations() noexcept
    {
        return *static_cast<LibraryMutationStorage*>(mutations_);
    }

    [[nodiscard]] LibraryMutationStorage::Node* findOwnership(std::span<const ReferencePathStep> path) noexcept
    {
        if (!mutations_)
        {
            return nullptr;
        }
        auto* node = &mutations().root();
        for (const auto& step : path)
        {
            node = mutations().find(*node, step.index);
            if (!node)
            {
                return nullptr;
            }
        }
        return node;
    }

    [[nodiscard]] std::expected<LibraryMutationStorage::Node*, DiagnosticCode>
    ownershipAt(std::span<const ReferencePathStep> path) noexcept
    {
        if (!mutations_)
        {
            const auto created = containAllocation(
                [&]() -> std::expected<void, DiagnosticCode>
                {
                    mutations_ = new LibraryMutationStorage;
                    return {};
                });
            if (!created)
            {
                return std::unexpected(created.error());
            }
        }
        auto* node = &mutations().root();
        for (const auto& step : path)
        {
            const auto selected = mutations().child(*node, step.index);
            if (!selected)
            {
                mutations().pruneEmpty(*node);
                return std::unexpected(selected.error());
            }
            node = *selected;
        }
        return node;
    }

    [[nodiscard]] std::expected<LibraryGraphNode, DiagnosticCode> target(std::span<const ReferencePathStep> path,
                                                                         const void* type) noexcept
    {
        LibraryGraphNode node{nullptr, root_, type_};
        for (const auto& step : path)
        {
            const auto selected = Graph::select(node, step.index);
            if (!selected)
            {
                return std::unexpected(selected.error());
            }
            node = *selected;
        }
        if (Graph::privateIdentity(node.type) != type)
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        return node;
    }

    [[nodiscard]] static std::expected<ReferencePublicationStage, DiagnosticCode>
    prepare(void* opaque, std::span<const ReferencePathStep> path, const void* value, const void* type) noexcept
    {
        auto& context = *static_cast<LibraryPublishedRoot*>(opaque);
        const auto selected = context.target(path, type);
        if (!selected)
        {
            return std::unexpected(selected.error());
        }
        return Graph::stage(context, *selected, value, path);
    }

    [[nodiscard]] static std::expected<void, DiagnosticCode>
    publishScalar(void* opaque, std::span<const ReferencePathStep> path, const void* value, const void* type) noexcept
    {
        auto& context = *static_cast<LibraryPublishedRoot*>(opaque);
        const auto selected = context.target(path, type);
        if (!selected)
        {
            return std::unexpected(selected.error());
        }
        if (!Graph::scalar(selected->type))
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        auto prepared = Graph::stage(context, *selected, value, path);
        if (!prepared)
        {
            return std::unexpected(prepared.error());
        }
        prepared->commit();
        return {};
    }

    [[nodiscard]] static std::expected<void, DiagnosticCode>
    publishBuffer(void* opaque, std::span<const ReferencePathStep> path, const void* value, const void* type) noexcept
    {
        auto& context = *static_cast<LibraryPublishedRoot*>(opaque);
        const auto selected = context.target(path, type);
        if (!selected)
        {
            return std::unexpected(selected.error());
        }
        return Graph::publishBuffer(*selected, value);
    }

    [[nodiscard]] static std::expected<ReferencePublicationStage, DiagnosticCode>
    prepareArray(void* opaque,
                 std::span<const ReferencePathStep> path,
                 const void* value,
                 const void* type,
                 const ReferenceArrayEdit& edit) noexcept
    {
        auto& context = *static_cast<LibraryPublishedRoot*>(opaque);
        const auto selected = context.target(path, type);
        if (!selected)
        {
            return std::unexpected(selected.error());
        }
        return Graph::stageArray(context, *selected, value, path, edit);
    }

    MemoryDomain& memory_;
    void* owner_;
    void* root_;
    std::size_t type_;
    void*& mutations_;
    std::size_t& capacity_;
    Install install_;
    ReferencePublication publication_;
};

}
