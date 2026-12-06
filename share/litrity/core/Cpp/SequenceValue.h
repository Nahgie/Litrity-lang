#pragma once

#include "Cpp/ContainerStorage.h"
#include "Runtime/IntegerWrapping.h"

#include <deque>
#include <iterator>
#include <list>
#include <queue>

namespace litrity::cpp_runtime
{

template <typename T, ContainerKind Kind> class SequenceElements
{
    using Container = std::
        conditional_t<Kind == ContainerKind::List, std::pmr::list<RawValueSlot<T>>, std::pmr::deque<RawValueSlot<T>>>;

public:
    explicit SequenceElements(MemoryDomain& memory)
        : elements_(&memory)
    {
    }

    [[nodiscard]] Container& values() noexcept
    {
        return elements_;
    }

    [[nodiscard]] const Container& values() const noexcept
    {
        return elements_;
    }

    RawValueSlot<T>& append()
    {
        return elements_.emplace_back();
    }

    void removeFront() noexcept
    {
        elements_.pop_front();
    }

private:
    Container elements_;
};

template <typename T>
class SequenceElements<T, ContainerKind::Queue> : private std::queue<RawValueSlot<T>, std::pmr::deque<RawValueSlot<T>>>
{
    using Base = std::queue<RawValueSlot<T>, std::pmr::deque<RawValueSlot<T>>>;

public:
    explicit SequenceElements(MemoryDomain& memory)
        : Base(std::pmr::polymorphic_allocator<RawValueSlot<T>>(&memory))
    {
    }

    [[nodiscard]] auto& values() noexcept
    {
        return this->c;
    }

    [[nodiscard]] const auto& values() const noexcept
    {
        return this->c;
    }

    RawValueSlot<T>& append()
    {
        return Base::emplace();
    }

    void removeFront() noexcept
    {
        Base::pop();
    }
};

template <typename T, ContainerKind Kind> class Sequence
{
    static_assert(isSequenceContainerKind(Kind));

    struct Storage
    {
        explicit Storage(MemoryDomain& memory)
            : state(memory)
            , elements(memory)
        {
        }

        ~Storage()
        {
            auto& values = elements.values();
            for (auto position = values.rbegin(); position != values.rend(); ++position)
            {
                position->destroy();
            }
        }

        ContainerStorageState state;
        SequenceElements<T, Kind> elements;
    };

    using Owner = ContainerStorageOwner<Storage>;
    using Elements = std::remove_reference_t<decltype(std::declval<Storage&>().elements.values())>;
    static constexpr auto kNoIndex = std::numeric_limits<std::size_t>::max();

public:
    static constexpr bool kContainsHostObjects = cpp_runtime::kContainsHostObjects<T>;
    static constexpr ContainerKind kKind = Kind;
    using Element = T;

    Sequence() noexcept = default;
    Sequence(const Sequence&) = delete;
    Sequence& operator=(const Sequence&) = delete;
    Sequence(Sequence&&) noexcept = default;
    Sequence& operator=(Sequence&&) noexcept = default;

    [[nodiscard]] std::size_t size() const noexcept
    {
        return owner_.get() ? owner_.get()->elements.values().size() : 0;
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

    [[nodiscard]] std::expected<Sequence, DiagnosticCode> clone() const noexcept
    {
        auto copied = owner_.clone();
        if (!copied)
        {
            return std::unexpected(copied.error());
        }
        Sequence result;
        result.owner_ = std::move(*copied);
        return result;
    }

    template <Integer Index>
    [[nodiscard]] std::expected<const T*, DiagnosticCode> element(Index index) const noexcept
        requires(Kind != ContainerKind::Queue)
    {
        const auto position = checkedIndex(index);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        return &slotAt(*position).get();
    }

    template <Integer Index>
    [[nodiscard]] std::expected<T*, DiagnosticCode> mutableElement(MemoryDomain& memory, Index index) noexcept
        requires(Kind != ContainerKind::Queue)
    {
        const auto position = checkedIndex(index);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        const auto prepared = prepare(memory);
        if (!prepared)
        {
            return std::unexpected(prepared.error());
        }
        return &slotAt(*position).get();
    }

    template <Integer Index>
    [[nodiscard]] std::expected<void, DiagnosticCode> set(MemoryDomain& memory, Index index, const T& value) noexcept
        requires(Kind != ContainerKind::Queue)
    {
        const auto position = checkedIndex(index);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        const auto checked = checkContainerMutation(owner_.get(), memory, false);
        if (!checked)
        {
            return checked;
        }
        if (referenceCount() > 1)
        {
            auto replacement = copied(memory, kNoIndex, *position, &value);
            if (!replacement)
            {
                return std::unexpected(replacement.error());
            }
            owner_ = std::move(replacement->owner_);
            return {};
        }
        return assignValue(slotAt(*position).get(), value);
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> pushBack(MemoryDomain& memory, const T& value) noexcept
    {
        return push(memory, value, false);
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> pushFront(MemoryDomain& memory, const T& value) noexcept
        requires(Kind != ContainerKind::Queue)
    {
        return push(memory, value, true);
    }

    [[nodiscard]] std::expected<bool, DiagnosticCode> tryFront(T& output) const noexcept
    {
        if (size() == 0)
        {
            return false;
        }
        const auto copied = assignValue(output, owner_.get()->elements.values().front().get());
        return copied ? std::expected<bool, DiagnosticCode>(true) : std::unexpected(copied.error());
    }

    [[nodiscard]] std::expected<bool, DiagnosticCode> tryBack(T& output) const noexcept
        requires(Kind != ContainerKind::Queue)
    {
        if (size() == 0)
        {
            return false;
        }
        const auto copied = assignValue(output, owner_.get()->elements.values().back().get());
        return copied ? std::expected<bool, DiagnosticCode>(true) : std::unexpected(copied.error());
    }

    [[nodiscard]] std::expected<bool, DiagnosticCode> tryPopFront(MemoryDomain& memory, T& output) noexcept
    {
        return pop(memory, output, false);
    }

    [[nodiscard]] std::expected<bool, DiagnosticCode> tryPopBack(MemoryDomain& memory, T& output) noexcept
        requires(Kind != ContainerKind::Queue)
    {
        return pop(memory, output, true);
    }

    // Build the whole range before publishing. The emitter reconstructs the
    // last scalar value and executes the original final latch.
    template <bool Front>
    [[nodiscard]] std::expected<bool, DiagnosticCode>
    tryBuildLinear(MemoryDomain& memory, std::int32_t index, std::int32_t bound, std::int32_t base) noexcept
        requires(std::same_as<T, std::int32_t> && Kind != ContainerKind::List)
    {
        if (owner_.get() != nullptr || index < 0 || bound <= index || !memory.inPrivateContainerFrame())
        {
            return false;
        }
        auto created = Owner::create(memory);
        if (!created)
        {
            return std::unexpected(created.error());
        }
        auto& elements = created->get()->elements;
        if (static_cast<std::size_t>(bound - index) > elements.values().max_size())
        {
            return false;
        }
        return containAllocation(
            [&]() -> std::expected<bool, DiagnosticCode>
            {
                for (; index != bound; ++index)
                {
                    auto& slot = Front ? elements.values().emplace_front() : elements.append();
                    slot.constructDefault() = runtime::wrappingAdd(base, index);
                }
                owner_ = std::move(*created);
                return true;
            });
    }

    template <bool Front>
    [[nodiscard]] std::expected<void, DiagnosticCode> pushLinearMiddle(
        MemoryDomain& memory, std::int32_t& index, std::int32_t bound, std::int32_t base) noexcept
        requires(std::same_as<T, std::int32_t> && Kind != ContainerKind::List)
    {
        auto* storage = middleStorage(memory, index, bound);
        if (storage != nullptr)
        {
            while (index < bound - 2)
            {
                ++index;
                const auto added = append(*storage, runtime::wrappingAdd(base, index), Front);
                if (!added)
                {
                    return added;
                }
            }
        }
        return {};
    }

    template <bool Back>
    [[nodiscard]] bool tryDrainSum(
        MemoryDomain& memory, std::int32_t index, std::int32_t bound, std::int32_t& sum, std::int32_t& last) noexcept
        requires(std::same_as<T, std::int32_t> && Kind != ContainerKind::List)
    {
        auto* storage = owner_.get();
        if (index < 0 || index >= bound || storage == nullptr ||
            (storage->state.owners == 1 && !memory.inPrivateContainerFrame()) || storage->state.borrows != 0 ||
            storage->state.memory != &memory || !memory.permitsBoundedLocalReserve() ||
            storage->elements.values().size() != static_cast<std::size_t>(bound - index))
        {
            return false;
        }
        // Every element is consumed. A private unique owner releases the
        // whole deque once; a snapshot keeps its original storage.
        const auto& elements = storage->elements.values();
        auto total = sum;
        for (const auto& slot : elements)
        {
            total = runtime::wrappingAdd(total, slot.get());
        }
        last = Back ? elements.front().get() : elements.back().get();
        sum = total;
        owner_.reset();
        return true;
    }

    template <bool Back>
    void popSumMiddle(MemoryDomain& memory, std::int32_t& index, std::int32_t bound, std::int32_t& sum) noexcept
        requires(std::same_as<T, std::int32_t> && Kind != ContainerKind::List)
    {
        auto* storage = middleStorage(memory, index, bound);
        if (storage == nullptr || static_cast<std::size_t>(bound - index - 2) > storage->elements.values().size())
        {
            return;
        }
        auto& elements = storage->elements.values();
        while (index < bound - 2)
        {
            auto& slot = Back ? elements.back() : elements.front();
            sum = runtime::wrappingAdd(sum, slot.get());
            slot.destroy();
            if constexpr (Back)
            {
                elements.pop_back();
            }
            else
            {
                storage->elements.removeFront();
            }
            ++index;
        }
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

    class Cursor
    {
    public:
        Cursor() noexcept = default;
        Cursor(const Cursor&) = delete;
        Cursor& operator=(const Cursor&) = delete;
        Cursor(Cursor&&) noexcept = default;
        Cursor& operator=(Cursor&&) noexcept = default;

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
                position_ = storage->elements.values().begin();
                started_ = true;
            }
            else if (positioned_)
            {
                ++position_;
            }
            positioned_ = position_ != storage->elements.values().end();
            return positioned_;
        }

        [[nodiscard]] std::uint64_t generation() const noexcept
        {
            return generation_;
        }

        [[nodiscard]] std::expected<const T*, DiagnosticCode> element(std::uint64_t generation) const noexcept
        {
            if (!lease_.valid() || lease_.get() == nullptr || !positioned_ || generation != generation_)
            {
                return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
            }
            return &position_->get();
        }

        [[nodiscard]] std::expected<T*, DiagnosticCode> mutableElement(std::uint64_t generation) noexcept
        {
            if (!lease_.valid() || lease_.get() == nullptr || !positioned_ || generation != generation_ ||
                !lease_.writable())
            {
                return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
            }
            return &position_->get();
        }

    private:
        friend class Sequence;
        ContainerStorageLease<Storage> lease_;
        typename Elements::iterator position_;
        std::uint64_t generation_ = 0;
        bool started_ = false;
        bool positioned_ = false;
    };

    [[nodiscard]] std::expected<Cursor, DiagnosticCode> cursor(MemoryDomain& memory, ContainerCursorMode mode) noexcept
        requires(Kind != ContainerKind::Queue)
    {
        if (mode == ContainerCursorMode::MutableBorrow)
        {
            const auto prepared = prepare(memory);
            if (!prepared)
            {
                return std::unexpected(prepared.error());
            }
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

    [[nodiscard]] std::expected<Cursor, DiagnosticCode> cursor([[maybe_unused]] MemoryDomain& memory,
                                                               ContainerCursorMode mode) const noexcept
        requires(Kind != ContainerKind::Queue)
    {
        if (mode == ContainerCursorMode::MutableBorrow)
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
        const auto children = snapshot.children(size());
        if (!children)
        {
            return std::unexpected(children.error());
        }
        if (!ownsStorage(snapshot.memory) || (kContainsHostObjects && referenceCount() > 1))
        {
            auto replacement = copied(snapshot.memory);
            if (!replacement)
            {
                return std::unexpected(replacement.error());
            }
            owner_ = std::move(replacement->owner_);
        }
        if constexpr (Snapshot::template kNeedsVisit<T>)
        {
            if (owner_.get() != nullptr)
            {
                for (auto& slot : owner_.get()->elements.values())
                {
                    const auto visited = snapshot.visit(slot.get());
                    if (!visited)
                    {
                        return visited;
                    }
                }
            }
        }
        return {};
    }

private:
    Owner owner_;

    [[nodiscard]] Storage* middleStorage(MemoryDomain& memory, std::int32_t index, std::int32_t bound) noexcept
    {
        auto* storage = owner_.get();
        return index >= 0 && bound > 2 && index < bound - 2 && memory.permitsBoundedLocalReserve() &&
                       storage != nullptr && storage->state.owners == 1 && storage->state.borrows == 0 &&
                       storage->state.memory == &memory
                   ? storage
                   : nullptr;
    }

    template <Integer Index>
    [[nodiscard]] std::expected<std::size_t, DiagnosticCode> checkedIndex(Index index) const noexcept
    {
        const auto position = arraySize(index);
        if (!position || *position >= size())
        {
            return std::unexpected(DiagnosticCode::BoundsViolation);
        }
        return *position;
    }

    [[nodiscard]] RawValueSlot<T>& slotAt(std::size_t index) const noexcept
    {
        auto& values = owner_.get()->elements.values();
        if constexpr (Kind == ContainerKind::List)
        {
            if (index < values.size() / 2)
            {
                return *std::next(values.begin(), static_cast<std::ptrdiff_t>(index));
            }
            return *std::prev(values.end(), static_cast<std::ptrdiff_t>(values.size() - index));
        }
        else
        {
            return values[index];
        }
    }

    [[nodiscard]] static std::expected<void, DiagnosticCode>
    append(Storage& storage, const T& value, bool front) noexcept
    {
        return containAllocation(
            [&]() -> std::expected<void, DiagnosticCode>
            {
                auto& values = storage.elements.values();
                if (values.size() == values.max_size() ||
                    values.size() == static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()))
                {
                    return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
                }
                auto& slot = front ? values.emplace_front() : storage.elements.append();
                const auto copied = slot.copyConstruct(value);
                if (!copied)
                {
                    if (front)
                    {
                        storage.elements.removeFront();
                    }
                    else
                    {
                        values.pop_back();
                    }
                }
                return copied;
            });
    }

    [[nodiscard]] std::expected<Sequence, DiagnosticCode> copied(MemoryDomain& memory,
                                                                 std::size_t skip = kNoIndex,
                                                                 std::size_t replace = kNoIndex,
                                                                 const T* replacement = nullptr) const noexcept
    {
        Sequence result;
        if (size() == 0 || (size() == 1 && skip != kNoIndex))
        {
            return result;
        }
        auto allocated = Owner::create(memory);
        if (!allocated)
        {
            return std::unexpected(allocated.error());
        }
        result.owner_ = std::move(*allocated);
        std::size_t index = 0;
        for (const auto& slot : owner_.get()->elements.values())
        {
            if (index != skip)
            {
                const auto added = append(*result.owner_.get(), index == replace ? *replacement : slot.get(), false);
                if (!added)
                {
                    return std::unexpected(added.error());
                }
            }
            ++index;
        }
        return result;
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> prepare(MemoryDomain& memory) noexcept
    {
        const auto checked = checkContainerMutation(owner_.get(), memory, false);
        if (!checked || referenceCount() <= 1)
        {
            return checked;
        }
        auto replacement = copied(memory);
        if (!replacement)
        {
            return std::unexpected(replacement.error());
        }
        owner_ = std::move(replacement->owner_);
        return {};
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> push(MemoryDomain& memory, const T& value, bool front) noexcept
    {
        const auto checked = checkContainerMutation(owner_.get(), memory, true);
        if (!checked)
        {
            return checked;
        }
        if (owner_.get() == nullptr || referenceCount() > 1)
        {
            auto replacement = copied(memory);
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
            const auto added = append(*replacement->owner_.get(), value, front);
            if (!added)
            {
                return added;
            }
            owner_ = std::move(replacement->owner_);
            return {};
        }
        return append(*owner_.get(), value, front);
    }

    [[nodiscard]] std::expected<bool, DiagnosticCode> pop(MemoryDomain& memory, T& output, bool back) noexcept
    {
        const auto checked = checkContainerMutation(owner_.get(), memory, true);
        if (!checked)
        {
            return std::unexpected(checked.error());
        }
        if (size() == 0)
        {
            return false;
        }
        const auto index = back ? size() - 1 : 0;
        if (referenceCount() > 1)
        {
            auto replacement = copied(memory, index);
            if (!replacement)
            {
                return std::unexpected(replacement.error());
            }
            const auto assigned = assignValue(output, slotAt(index).get());
            if (!assigned)
            {
                return std::unexpected(assigned.error());
            }
            owner_ = std::move(replacement->owner_);
        }
        else
        {
            auto& values = owner_.get()->elements.values();
            auto& slot = back ? values.back() : values.front();
            const auto assigned = moveValue(output, slot.get());
            if (!assigned)
            {
                return std::unexpected(assigned.error());
            }
            slot.destroy();
            if (back)
            {
                values.pop_back();
            }
            else
            {
                owner_.get()->elements.removeFront();
            }
        }
        return true;
    }
};

} // namespace litrity::cpp_runtime
