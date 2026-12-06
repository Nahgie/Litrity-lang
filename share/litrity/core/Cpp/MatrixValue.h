#pragma once

#include "Cpp/ContainerStorage.h"
#include "Runtime/IntegerWrapping.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <mdspan>
#include <memory>
#include <memory_resource>
#include <numeric>
#include <optional>
#include <span>

namespace litrity::cpp_runtime
{

// Convert a sum of floors to truncation toward zero. Each negative numerator
// contributes one unless divisible by Divisor. The emitter proves both endpoints
// and every intervening affine numerator fit i32 before calling this function.
template <std::int32_t Slope, std::uint32_t Divisor>
[[nodiscard]] constexpr std::uint32_t negativeFractionRows(std::int32_t origin, std::uint32_t rows) noexcept
{
    static_assert(std::has_single_bit(Divisor));
    if constexpr (Slope == 0)
    {
        return origin < 0 && (static_cast<std::uint32_t>(origin) & (Divisor - 1U)) != 0 ? rows : 0U;
    }
    else
    {
        constexpr auto step = Slope < 0 ? 0U - static_cast<std::uint32_t>(Slope) : static_cast<std::uint32_t>(Slope);
        constexpr auto gcd = std::gcd(step, Divisor);
        constexpr auto period = Divisor / gcd;
        static_assert(period <= 8);
        if (rows == 0)
        {
            return 0;
        }
        // Walk the same values in ascending order. The negative rows form one prefix.
        auto first = static_cast<std::uint32_t>(origin);
        if constexpr (Slope < 0)
        {
            first -= step * (rows - 1U);
        }
        if (static_cast<std::int32_t>(first) >= 0)
        {
            return 0;
        }
        // For this negative first value, ~first is its magnitude minus one.
        const auto negative = std::min(rows, 1U + (~first / step));
        if ((first & (gcd - 1U)) != 0)
        {
            return negative;
        }
        // For a power of two up to eight, every odd residue is its own inverse.
        const auto exactRow = ((0U - first) / gcd * (step / gcd)) & (period - 1U);
        return negative - (negative + (period - 1U - exactRow)) / period;
    }
}

template <typename T> class Matrix
{
    using Slot = RawValueSlot<T>;
    using Extents = std::dextents<std::size_t, 2>;
    static constexpr auto kMaximumCells =
        static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) / sizeof(Slot);

    struct Storage
    {
        Storage(MemoryDomain& memory, std::span<Slot> cells) noexcept
            : state(memory)
            , slots(cells)
        {
        }

        Storage(MemoryDomain& memory, std::size_t count)
            : state(memory)
            , slots(std::pmr::polymorphic_allocator<Slot>(&memory).allocate(count), count)
        {
            static_assert(std::is_nothrow_default_constructible_v<Slot>);
            // Typed allocation starts the array lifetime, not its elements.
            // Begin only Slot lifetimes here; T is constructed by its checked
            // producer and remains tracked by the owning initialized prefix.
            std::uninitialized_value_construct_n(slots.data(), count);
        }

        ~Storage()
        {
            static_assert(std::is_nothrow_destructible_v<T>);
            const auto live = slots.first(initialized);
            // Releasing the backing storage ends trivial element lifetimes.
            // Managed elements still release their resources in reverse order.
            if constexpr (!std::is_trivially_destructible_v<T>)
            {
                for (auto index = live.size(); index != 0; --index)
                {
                    live[index - 1].destroy();
                }
            }
            std::destroy_n(slots.data(), slots.size());
            if (!slots.empty())
            {
                std::pmr::polymorphic_allocator<Slot>(state.memory).deallocate(slots.data(), slots.size());
            }
        }

        ContainerStorageState state;
        // Every owner has its final nonzero extent. No capacity, relocation or
        // diagnostic iterator proxy is needed for this fixed allocation.
        std::span<Slot> slots;
        std::size_t initialized = 0;
    };

    // Only an unpublished unique resize has two noncontiguous live prefixes.
    // Keep that temporary cleanup state on the stack, outside every live owner.
    class ConstructionGuard
    {
    public:
        ConstructionGuard(Storage& storage, std::size_t columns, std::size_t overlapRows, std::size_t overlapColumns)
            : storage_(&storage)
            , columns_(columns)
            , overlapRows_(overlapRows)
            , overlapColumns_(overlapColumns)
        {
        }

        ConstructionGuard(const ConstructionGuard&) = delete;
        ConstructionGuard& operator=(const ConstructionGuard&) = delete;
        ConstructionGuard(ConstructionGuard&&) = delete;
        ConstructionGuard& operator=(ConstructionGuard&&) = delete;

        ~ConstructionGuard()
        {
            if (storage_ == nullptr)
            {
                return;
            }
            for (std::size_t index = 0; index < moved_; ++index)
            {
                storage_->slots[(index / overlapColumns_) * columns_ + index % overlapColumns_].destroy();
            }
            for (std::size_t index = 0, remaining = filled_; remaining != 0; ++index)
            {
                if (index / columns_ >= overlapRows_ || index % columns_ >= overlapColumns_)
                {
                    storage_->slots[index].destroy();
                    --remaining;
                }
            }
        }

        [[nodiscard]] std::expected<void, DiagnosticCode> copyFill(std::size_t index, const T& source) noexcept
        {
            const auto copied = storage_->slots[index].copyConstruct(source);
            if (copied)
            {
                ++filled_;
            }
            return copied;
        }

        [[nodiscard]] std::expected<void, DiagnosticCode> moveSurvivor(std::size_t index, T& source) noexcept
        {
            const auto moved = storage_->slots[index].moveConstruct(source);
            if (moved)
            {
                ++moved_;
            }
            return moved;
        }

        void commit() noexcept
        {
            storage_->initialized = storage_->slots.size();
            storage_ = nullptr;
        }

    private:
        Storage* storage_;
        std::size_t columns_;
        std::size_t overlapRows_;
        std::size_t overlapColumns_;
        std::size_t filled_ = 0;
        std::size_t moved_ = 0;
    };

    using Owner = ContainerStorageOwner<Storage>;

    static constexpr auto kNoIndex = std::numeric_limits<std::size_t>::max();

public:
    static constexpr bool kContainsHostObjects = cpp_runtime::kContainsHostObjects<T>;
    static constexpr ContainerKind kKind = ContainerKind::Matrix;
    using Element = T;
    static constexpr std::size_t kLocalCellCapacity = 1024 / sizeof(Slot);

    // Encloses the complete lifetime of a compiler-proven nonescaping leaf frame.
    // Its private reference keeps the header alive without affecting COW or borrows.
    class LocalStorage
    {
        friend class Matrix;
        static_assert(std::is_arithmetic_v<T>);
        std::array<Slot, kLocalCellCapacity> cells_;
        std::optional<Storage> header_;

    public:
        LocalStorage() noexcept = default;
        LocalStorage(const LocalStorage&) = delete;
        LocalStorage& operator=(const LocalStorage&) = delete;

        ~LocalStorage()
        {
            if (header_)
            {
                // cells_ owns the Slot array; its destruction ends the trivial scalar lifetimes.
                header_->initialized = 0;
                header_->slots = {};
            }
        }
    };

    Matrix() noexcept = default;
    Matrix(const Matrix&) = delete;
    Matrix& operator=(const Matrix&) = delete;

    Matrix(Matrix&& other) noexcept
        : owner_(std::move(other.owner_))
        , rows_(std::exchange(other.rows_, 0))
        , columns_(std::exchange(other.columns_, 0))
    {
    }

    Matrix& operator=(Matrix&& other) noexcept
    {
        if (this != &other)
        {
            owner_ = std::move(other.owner_);
            rows_ = std::exchange(other.rows_, 0);
            columns_ = std::exchange(other.columns_, 0);
        }
        return *this;
    }

    // The generated caller keeps this view only across scalar operations that
    // cannot borrow, replace, or resize the matrix or re-enter the runtime.
    [[nodiscard]] std::span<Slot>
    writableRowPrefix(MemoryDomain& memory, std::int32_t first, std::int32_t limit, std::size_t width) noexcept
        requires std::is_arithmetic_v<T>
    {
        if (first < 0 || limit <= first || width == 0 || width != columns_ || std::cmp_greater(limit, rows_))
        {
            return {};
        }
        auto& storage = *owner_.get(); // A nonempty rectangle has an owner.
        if (storage.state.owners != 1 || storage.state.borrows != 0 || storage.state.memory != &memory ||
            storage.initialized != storage.slots.size() || !memory.exclusivelyValid())
        {
            return {};
        }
        // A published matrix has rows_ * columns_ slots, as checked on resize.
        return storage.slots.subspan(static_cast<std::size_t>(first) * width,
                                     static_cast<std::size_t>(limit - first) * width);
    }

    // First and last stores execute in the original CFG. Only the intervening
    // non-calling, row-major wrapping additions can use this initialized span.
    void fillLinearMiddle(
        MemoryDomain& memory, std::int32_t& index, std::int32_t bound, std::size_t width, std::int32_t offset) noexcept
        requires std::same_as<T, std::int32_t>
    {
        if (index < 0 || bound <= index || bound - index <= 2 || width != columns_ || std::cmp_greater(bound, size()))
        {
            return;
        }
        auto& storage = *owner_.get();
        if (storage.state.owners != 1 || storage.state.borrows != 0 || storage.state.memory != &memory ||
            !memory.exclusivelyValid())
        {
            return;
        }
        const auto first = static_cast<std::size_t>(index + 1);
        auto value = runtime::wrappingAdd(offset, index + 1);
        for (auto& slot : storage.slots.subspan(first, static_cast<std::size_t>(bound - index - 2)))
        {
            slot.get() = value;
            value = runtime::wrappingAdd(value, std::int32_t{1});
        }
        index = bound - 2;
    }

    [[nodiscard]] std::size_t rows() const noexcept
    {
        return rows_;
    }

    [[nodiscard]] std::size_t columns() const noexcept
    {
        return columns_;
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return owner_.get() ? owner_.get()->slots.size() : 0;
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

    [[nodiscard]] std::expected<Matrix, DiagnosticCode> clone() const noexcept
    {
        auto copied = owner_.clone();
        if (!copied)
        {
            return std::unexpected(copied.error());
        }
        Matrix result;
        result.owner_ = std::move(*copied);
        result.rows_ = rows_;
        result.columns_ = columns_;
        return result;
    }

    template <Integer Row, Integer Column>
    [[nodiscard]] std::expected<const T*, DiagnosticCode> element(Row row, Column column) const noexcept
    {
        const auto position = checkedCoordinates(row, column);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        const std::mdspan<const Slot, Extents, std::layout_right> view(owner_.get()->slots.data(), rows_, columns_);
        return &view[(*position)[0], (*position)[1]].get();
    }

    struct ScalarTarget
    {
        T* element;
        bool writable;
    };

    // The emitter has two already-evaluated scalar assignments in the same row.
    // A rejected pair has no effect; its caller executes both original stores
    // with their individual bounds, COW, source locations and lifetime checks.
    template <Integer Row, Integer Column>
    [[nodiscard]] bool
    trySetAdjacent(MemoryDomain& memory, Row row, Column column, const T& first, const T& second) noexcept
        requires std::is_arithmetic_v<T>
    {
        const auto position = checkedCoordinates(row, column);
        if (!position || columns_ - (*position)[1] < 2 || !memory.exclusivelyValid())
        {
            return false;
        }
        auto& storage = *owner_.get();
        if (storage.state.owners != 1 || storage.state.borrows != 0 || storage.state.memory != &memory)
        {
            return false;
        }
        const auto offset = (*position)[0] * columns_ + (*position)[1];
        storage.slots[offset].get() = first;
        storage.slots[offset + 1].get() = second;
        return true;
    }

    template <Integer Row, Integer Column>
    [[nodiscard]] std::expected<ScalarTarget, DiagnosticCode>
    scalarTarget(MemoryDomain& memory, Row row, Column column) noexcept
        requires std::is_arithmetic_v<T>
    {
        const auto position = checkedCoordinates(row, column);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        // Only a compiler-proven non-calling scalar RHS may keep this address.
        // A shared or foreign owner must reach set() after evaluation of the RHS.
        auto& storage = *owner_.get();
        const std::mdspan<Slot, Extents, std::layout_right> view(storage.slots.data(), rows_, columns_);
        return ScalarTarget{&view[(*position)[0], (*position)[1]].get(),
                            storage.state.owners == 1 && storage.state.memory == &memory};
    }

    template <Integer Row, Integer Column>
    [[nodiscard]] std::expected<T*, DiagnosticCode>
    mutableElement(MemoryDomain& memory, Row row, Column column) noexcept
    {
        const auto position = checkedCoordinates(row, column);
        if (!position)
        {
            return std::unexpected(position.error());
        }
        const auto prepared = prepare(memory);
        if (!prepared)
        {
            return std::unexpected(prepared.error());
        }
        const std::mdspan<Slot, Extents, std::layout_right> view(owner_.get()->slots.data(), rows_, columns_);
        return &view[(*position)[0], (*position)[1]].get();
    }

    template <Integer Row, Integer Column>
    [[nodiscard]] std::expected<void, DiagnosticCode>
    set(MemoryDomain& memory, Row row, Column column, const T& value) noexcept
    {
        const auto position = checkedCoordinates(row, column);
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
            const auto index = (*position)[0] * columns_ + (*position)[1];
            auto replacement = copied(memory, index, &value);
            if (!replacement)
            {
                return std::unexpected(replacement.error());
            }
            owner_ = std::move(replacement->owner_);
            return {};
        }
        const std::mdspan<Slot, Extents, std::layout_right> view(owner_.get()->slots.data(), rows_, columns_);
        return assignValue(view[(*position)[0], (*position)[1]].get(), value);
    }

    template <Integer Row, Integer Column>
    [[nodiscard]] std::expected<bool, DiagnosticCode> tryGet(Row row, Column column, T& output) const noexcept
    {
        const auto source = element(row, column);
        if (!source)
        {
            // Every failing coordinate leaves output untouched, including a
            // negative or nonrepresentable index. No default T is constructed.
            return false;
        }
        const auto assigned = assignValue(output, **source);
        return assigned ? std::expected<bool, DiagnosticCode>(true) : std::unexpected(assigned.error());
    }

    template <Integer Rows, Integer Columns>
    [[nodiscard]] std::expected<void, DiagnosticCode>
    resize(MemoryDomain& memory, LocalStorage* local, Rows rows, Columns columns, const T& fill) noexcept
        requires std::is_arithmetic_v<T>
    {
        if (local != nullptr && !local->header_ && owner_.get() == nullptr && memory.permitsBoundedLocalReserve())
        {
            const auto shape = checkedShape(rows, columns);
            if (!shape)
            {
                return std::unexpected(shape.error());
            }
            const auto count = (*shape)[0] * (*shape)[1];
            if (count != 0 && count <= local->cells_.size())
            {
                auto& storage = local->header_.emplace(memory, std::span(local->cells_).first(count));
                ++storage.state.references;
                for (auto& slot : storage.slots)
                {
                    slot.constructDefault() = fill;
                }
                storage.initialized = count;
                owner_ = Owner::adopt(storage);
                rows_ = (*shape)[0];
                columns_ = (*shape)[1];
                return {};
            }
        }
        return resize(memory, rows, columns, fill);
    }

    template <Integer Rows, Integer Columns>
    [[nodiscard]] std::expected<void, DiagnosticCode>
    resize(MemoryDomain& memory, Rows rows, Columns columns, const T& fill) noexcept
    {
        const auto checked = checkContainerMutation(owner_.get(), memory, true);
        if (!checked)
        {
            return checked;
        }
        const auto shape = checkedShape(rows, columns);
        if (!shape)
        {
            return std::unexpected(shape.error());
        }
        const auto newRows = (*shape)[0];
        const auto newColumns = (*shape)[1];
        if (newRows == rows_ && newColumns == columns_)
        {
            return {};
        }
        const auto count = newRows * newColumns;

        if constexpr (std::is_arithmetic_v<T>)
        {
            if (count != 0 && count == size() && referenceCount() == 1)
            {
                if (!memory.valid())
                {
                    return std::unexpected(DiagnosticCode::InternalFailure);
                }
                reshapeScalar(newRows, newColumns, fill);
                return {};
            }
        }

        Owner replacement;
        if (count != 0)
        {
            auto allocated = Owner::create(memory, count);
            if (!allocated)
            {
                return std::unexpected(allocated.error());
            }
            replacement = std::move(*allocated);
            auto& storage = *replacement.get();
            if (owner_.get() == nullptr)
            {
                if constexpr (std::is_arithmetic_v<T>)
                {
                    // Scalar construction cannot fail or call out. Publish the
                    // initialized count once, after the contiguous fill.
                    const T value = fill;
                    for (auto& slot : storage.slots)
                    {
                        slot.constructDefault() = value;
                    }
                    storage.initialized = count;
                }
                else
                {
                    for (auto& slot : storage.slots)
                    {
                        const auto copied = slot.copyConstruct(fill);
                        if (!copied)
                        {
                            return copied;
                        }
                        ++storage.initialized;
                    }
                }
            }
            else if (referenceCount() == 1)
            {
                const auto overlapRows = std::min(rows_, newRows);
                const auto overlapColumns = std::min(columns_, newColumns);
                ConstructionGuard construction(storage, newColumns, overlapRows, overlapColumns);
                for (std::size_t row = 0; row < newRows; ++row)
                {
                    // Existing coordinates need no fill. Visit only the new
                    // row suffix, preserving the checked row-major copy order.
                    const auto firstNewColumn = row < overlapRows ? overlapColumns : std::size_t{0};
                    for (auto column = firstNewColumn; column < newColumns; ++column)
                    {
                        const auto copied = construction.copyFill(row * newColumns + column, fill);
                        if (!copied)
                        {
                            return copied;
                        }
                    }
                }
                // Every allocation and fill copy has succeeded while the old
                // owner is untouched, including when fill aliases a survivor.
                // Generated moves transfer existing owners without allocation;
                // invariant failures still clean up both constructed regions.
                for (std::size_t row = 0; row < overlapRows; ++row)
                {
                    for (std::size_t column = 0; column < overlapColumns; ++column)
                    {
                        const auto moved = construction.moveSurvivor(
                            row * newColumns + column, owner_.get()->slots[row * columns_ + column].get());
                        if (!moved)
                        {
                            return moved;
                        }
                    }
                }
                construction.commit();
            }
            else
            {
                const auto overlapRows = std::min(rows_, newRows);
                const auto overlapColumns = std::min(columns_, newColumns);
                const std::span<const Slot> oldSlots(owner_.get()->slots);
                for (std::size_t row = 0; row < overlapRows; ++row)
                {
                    auto destination = storage.slots.subspan(row * newColumns, newColumns);
                    const auto sourceRow = oldSlots.subspan(row * columns_, overlapColumns);
                    auto source = sourceRow.begin();
                    // Keep copied overlap and new cells in row-major order,
                    // including the first checked failure and cleanup prefix.
                    for (auto& slot : destination.first(overlapColumns))
                    {
                        const auto copied = slot.copyConstruct((*source).get());
                        if (!copied)
                        {
                            storage.initialized = static_cast<std::size_t>(std::addressof(slot) - storage.slots.data());
                            return copied;
                        }
                        ++source;
                    }
                    for (auto& slot : destination.subspan(overlapColumns))
                    {
                        const auto copied = slot.copyConstruct(fill);
                        if (!copied)
                        {
                            storage.initialized = static_cast<std::size_t>(std::addressof(slot) - storage.slots.data());
                            return copied;
                        }
                    }
                }
                for (auto& slot : storage.slots.subspan(overlapRows * newColumns))
                {
                    const auto copied = slot.copyConstruct(fill);
                    if (!copied)
                    {
                        storage.initialized = static_cast<std::size_t>(std::addressof(slot) - storage.slots.data());
                        return copied;
                    }
                }
                storage.initialized = count;
            }
        }
        // Publish dimensions and the completely constructed contiguous owner
        // together. fill may alias the old owner until this final publication.
        owner_ = std::move(replacement);
        rows_ = newRows;
        columns_ = newColumns;
        return {};
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> clear() noexcept
    {
        if (owner_.get() != nullptr && owner_.get()->state.borrows != 0)
        {
            return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
        }
        owner_.reset();
        rows_ = 0;
        columns_ = 0;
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

        // A retained snapshot fixes the extent and the values. Publish the final
        // read, add, move and unsuccessful next in their original order.
        [[nodiscard]] bool tryCompleteSnapshotSum(T& accumulator, T& element, T& addition) noexcept
            requires runtime::WrappingInteger<T>
        {
            const auto* storage = lease_.snapshotStorage();
            if (generation_ != 0 || storage == nullptr || storage->slots.empty() ||
                storage->slots.size() >= std::numeric_limits<std::uint64_t>::max())
            {
                return false;
            }
            auto sum = accumulator;
            for (const auto& slot : storage->slots)
            {
                sum = runtime::wrappingAdd(sum, slot.get());
            }
            element = storage->slots.back().get();
            addition = sum;
            accumulator = sum;
            generation_ = static_cast<std::uint64_t>(storage->slots.size()) + 1;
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
            const auto count = lease_.get() ? lease_.get()->slots.size() : 0;
            return generation_ <= count;
        }

        [[nodiscard]] std::uint64_t generation() const noexcept
        {
            return generation_;
        }

        [[nodiscard]] std::expected<const T*, DiagnosticCode> element(std::uint64_t generation) const noexcept
        {
            if (!positioned(generation))
            {
                return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
            }
            return &lease_.get()->slots[static_cast<std::size_t>(generation - 1)].get();
        }

        [[nodiscard]] std::expected<T*, DiagnosticCode> mutableElement(std::uint64_t generation) noexcept
        {
            if (!positioned(generation) || !lease_.writable())
            {
                return std::unexpected(DiagnosticCode::InvalidReferenceAccess);
            }
            return &lease_.get()->slots[static_cast<std::size_t>(generation - 1)].get();
        }

    private:
        friend class Matrix;
        ContainerStorageLease<Storage> lease_;
        // The leased storage has a fixed extent, so its cursor generation is
        // also the one-based row-major index. Zero denotes an unstarted cursor.
        std::uint64_t generation_ = 0;

        [[nodiscard]] bool positioned(std::uint64_t generation) const noexcept
        {
            return lease_.valid() && lease_.get() != nullptr && generation != 0 && generation == generation_ &&
                   generation <= lease_.get()->slots.size();
        }
    };

    [[nodiscard]] std::expected<Cursor, DiagnosticCode> cursor(MemoryDomain& memory, ContainerCursorMode mode) noexcept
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
                for (auto& slot : owner_.get()->slots)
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
    std::size_t rows_ = 0;
    std::size_t columns_ = 0;

    void reshapeScalar(std::size_t newRows, std::size_t newColumns, const T& sourceFill) noexcept
        requires std::is_arithmetic_v<T>
    {
        const T fill = sourceFill;
        auto slots = owner_.get()->slots;
        // Dimensions have different strides but the same nonzero product.
        // The first row's survivors stay in place. Choose the traversal that
        // does not overwrite any surviving cell before it is read.
        if (newColumns < columns_)
        {
            for (std::size_t row = 1; row < rows_; ++row)
            {
                const auto source = slots.subspan(row * columns_, newColumns);
                const auto destination = slots.subspan(row * newColumns, newColumns);
                for (std::size_t column = 0; column < newColumns; ++column)
                {
                    destination[column].get() = source[column].get();
                }
            }
            for (auto& slot : slots.subspan(rows_ * newColumns))
            {
                slot.get() = fill;
            }
        }
        else
        {
            for (auto row = newRows; row != 0;)
            {
                --row;
                const auto destination = slots.subspan(row * newColumns, newColumns);
                if (row != 0)
                {
                    const auto source = slots.subspan(row * columns_, columns_);
                    for (auto column = columns_; column != 0;)
                    {
                        --column;
                        destination[column].get() = source[column].get();
                    }
                }
                // The fill starts beyond this row's old cells and cannot
                // overlap the unread rows, which all precede this one.
                for (auto& slot : destination.subspan(columns_))
                {
                    slot.get() = fill;
                }
            }
        }

        rows_ = newRows;
        columns_ = newColumns;
    }

    template <Integer Row, Integer Column>
    [[nodiscard]] std::expected<std::array<std::size_t, 2>, DiagnosticCode>
    checkedCoordinates(Row row, Column column) const noexcept
    {
        const auto rowIndex = arraySize(row);
        const auto columnIndex = arraySize(column);
        if (!rowIndex || !columnIndex || *rowIndex >= rows_ || *columnIndex >= columns_)
        {
            return std::unexpected(DiagnosticCode::BoundsViolation);
        }
        return std::array{*rowIndex, *columnIndex};
    }

    template <Integer Rows, Integer Columns>
    [[nodiscard]] static std::expected<std::array<std::size_t, 2>, DiagnosticCode>
    checkedShape(Rows rows, Columns columns) noexcept
    {
        const auto rowCount = arraySize(rows);
        const auto columnCount = arraySize(columns);
        constexpr auto kMaximumIndex = static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max());
        // Validate both axes before considering a zero product. An unrepresentable
        // second axis cannot be smuggled through resize(0, huge, fill).
        if (!rowCount || !columnCount || *rowCount > kMaximumIndex || *columnCount > kMaximumIndex)
        {
            return std::unexpected(DiagnosticCode::BoundsViolation);
        }
        if (*rowCount == 0 || *columnCount == 0)
        {
            return std::array{*rowCount, *columnCount};
        }
        // This owner allocates exactly the checked Slot array. Bound its actual
        // byte extent before multiplication or any memory-domain allocation.
        if (*columnCount > kMaximumCells / *rowCount)
        {
            return std::unexpected(DiagnosticCode::BoundsViolation);
        }
        return std::array{*rowCount, *columnCount};
    }

    [[nodiscard]] std::expected<Matrix, DiagnosticCode>
    copied(MemoryDomain& memory, std::size_t replace = kNoIndex, const T* replacement = nullptr) const noexcept
    {
        Matrix result;
        result.rows_ = rows_;
        result.columns_ = columns_;
        if (size() == 0)
        {
            return result;
        }
        auto allocated = Owner::create(memory, size());
        if (!allocated)
        {
            return std::unexpected(allocated.error());
        }
        result.owner_ = std::move(*allocated);
        auto& destination = *result.owner_.get();
        if constexpr (std::is_arithmetic_v<T>)
        {
            // Scalar lifetimes can all start without failure or callbacks.
            // Keep the source owner live through a possibly aliased replacement.
            const auto source = owner_.get()->slots;
            auto* target = destination.slots.data();
            for (const auto& slot : source)
            {
                target->constructDefault() = slot.get();
                ++target;
            }
            destination.initialized = source.size();
            if (replacement != nullptr)
            {
                destination.slots[replace].get() = *replacement;
            }
            return result;
        }
        while (destination.initialized < size())
        {
            const auto index = destination.initialized;
            const auto& source = index == replace ? *replacement : owner_.get()->slots[index].get();
            const auto copied = destination.slots[index].copyConstruct(source);
            if (!copied)
            {
                return std::unexpected(copied.error());
            }
            ++destination.initialized;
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
};

} // namespace litrity::cpp_runtime
