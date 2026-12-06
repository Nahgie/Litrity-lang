#pragma once

#include "Runtime/PhysicalSize.h"

#include "VM/Value.h"

#include <array>
#include <cstddef>
#include <limits>
#include <memory>
#include <memory_resource>
#include <new>
#include <stdexcept>
#include <utility>
#include <cstdint>

namespace litrity::detail
{
class FrameRegisters
{
public:
    explicit FrameRegisters(std::pmr::memory_resource* resource) noexcept
        : resource_(resource)
    {
    }

    FrameRegisters(FrameRegisters&& other) noexcept
        : resource_(other.resource_)
        , cells_(std::exchange(other.cells_, nullptr))
        , count_(std::exchange(other.count_, 0))
        , function_(other.function_)
        , first_(other.first_)
    {
    }

    FrameRegisters& operator=(FrameRegisters&& other) noexcept
    {
        if (this != &other)
        {
            destroy();
            resource_ = other.resource_;
            cells_ = std::exchange(other.cells_, nullptr);
            count_ = std::exchange(other.count_, 0);
            function_ = other.function_;
            first_ = other.first_;
        }
        return *this;
    }

    FrameRegisters(const FrameRegisters&) = delete;
    FrameRegisters& operator=(const FrameRegisters&) = delete;

    ~FrameRegisters()
    {
        destroy();
    }

    [[nodiscard]] bool contains(IrRegister reg) const noexcept
    {
        return reg >= first_ && static_cast<std::size_t>(reg - first_) < count_;
    }

    [[nodiscard]] VmValue* find(IrRegister reg) noexcept
    {
        return contains(reg) ? &cells_[static_cast<std::size_t>(reg - first_) + 1].value : nullptr;
    }

    [[nodiscard]] VmValue& get(IrRegister reg)
    {
        if (!contains(reg))
        {
            throw std::out_of_range("frame register is outside the current function");
        }
        return cells_[static_cast<std::size_t>(reg - first_) + 1].value;
    }

    [[nodiscard]] const VmValue& get(IrRegister reg) const
    {
        if (!contains(reg))
        {
            throw std::out_of_range("frame register is outside the current function");
        }
        return cells_[static_cast<std::size_t>(reg - first_) + 1].value;
    }

    [[nodiscard]] VmValue& local(std::uint32_t offset)
    {
        if (offset >= count_)
        {
            throw std::out_of_range("local frame register is outside the current function");
        }
        return cells_[static_cast<std::size_t>(offset) + 1].value;
    }

    // Opaque storage identity only. The members of different cells are not a
    // VmValue array: all element access must go through cells_[index].value.
    [[nodiscard]] void* data() noexcept
    {
        return cells_ ? static_cast<void*>(cells_ + 1) : nullptr;
    }

private:
    friend class FrameRegisterPool;
    union Cell;

    class Header
    {
    public:
        std::size_t capacity = 0;
        std::size_t count = 0;
        IrFunctionId function = kInvalidIrFunctionId;
        IrRegister first = 0;
        Cell* next = nullptr;
    };

    union Cell
    {
        Cell() noexcept
        {
        }

        ~Cell() noexcept
        {
        }

        Header header;
        VmValue value;
    };

    [[nodiscard]] Header& header() noexcept
    {
        return cells_[0].header;
    }

    [[nodiscard]] const Header& header() const noexcept
    {
        return cells_[0].header;
    }

    [[nodiscard]] std::size_t allocationBytes() const noexcept
    {
        return cells_ ? (header().capacity + 1) * sizeof(Cell) : 0;
    }

    void clear() noexcept
    {
        if (!cells_)
        {
            return;
        }
        // Publish the shortened lifetime before a destructor can reenter.
        while (count_ != 0)
        {
            const auto index = count_--;
            std::destroy_at(&cells_[index].value);
        }
    }

    void destroy() noexcept
    {
        clear();
        if (!cells_)
        {
            return;
        }
        Cell* cells = std::exchange(cells_, nullptr);
        const auto length = cells[0].header.capacity + 1;
        std::destroy_at(&cells[0].header);
        std::destroy_n(cells, length);
        std::pmr::polymorphic_allocator<Cell>(resource_).deallocate(cells, length);
    }

    void reserve(std::size_t count)
    {
        if (count == 0 || (cells_ && count <= header().capacity))
        {
            return;
        }
        constexpr auto maximumCells = std::numeric_limits<std::size_t>::max() / sizeof(Cell);
        if (count >= maximumCells)
        {
            throw std::bad_array_new_length{};
        }
        // Typed allocation starts the Cell array lifetime; construct each cell
        // and its selected union member explicitly. No VmValue array is formed.
        const auto length = count + 1;
        Cell* prepared = std::pmr::polymorphic_allocator<Cell>(resource_).allocate(length);
        std::uninitialized_value_construct_n(prepared, length);
        std::construct_at(&prepared[0].header, Header{.capacity = count});
        destroy();
        cells_ = prepared;
    }

    [[nodiscard]] static bool
    coversRegisterRange(const BytecodeProgram& program, IrRegister first, std::uint32_t count) noexcept
    {
        const auto size = program.registerTypes.size();
        if (first > size || count > size - first)
        {
            return false;
        }

        // The primary range check proves the sum fits the physical index type.
        const auto end = static_cast<std::size_t>(first) + static_cast<std::size_t>(count);
        return count == 0 ||
               (end <= program.registerEnumTypes.size() && end <= program.registerStructTypes.size() &&
                end <= program.registerArrayTypes.size() && end <= program.registerContainerTypes.size() &&
                end <= program.registerReferenceTypes.size());
    }

    void initialize(const BytecodeProgram& program, IrFunctionId functionId)
    {
        const auto& function = program.functions.at(functionId);
        const auto first = function.firstRegister;
        const auto count = function.registerCount;
        if (!coversRegisterRange(program, first, count))
        {
            throw std::out_of_range("invalid frame register range");
        }
        if (count == 0 && !cells_)
        {
            return;
        }

        clear();
        reserve(count);
        if (!cells_)
        {
            return;
        }
        function_ = functionId;
        first_ = first;

        // A frame borrows immutable program metadata. The checked range covers
        // each array, and aggregate construction has no allocation or callback.
        const auto* types = program.registerTypes.data();
        const auto* enums = program.registerEnumTypes.data();
        const auto* structures = program.registerStructTypes.data();
        const auto* arrays = program.registerArrayTypes.data();
        const auto* containers = program.registerContainerTypes.data();
        const auto* references = program.registerReferenceTypes.data();
        for (std::size_t offset = 0; offset < count; ++offset)
        {
            const auto index = first + offset;
            ::new (static_cast<void*>(std::addressof(cells_[offset + 1].value))) VmValue{
                .type = types[index],
                .enumType = enums[index],
                .structType = structures[index],
                .arrayType = arrays[index],
                .containerType = containers[index],
                .referenceType = references[index],
                .managed = VmManagedPayload(resource_),
            };
        }
        count_ = count;
    }

    void retire(const BytecodeProgram& program) noexcept
    {
        if (!cells_)
        {
            return;
        }
        if (function_ >= program.functions.size())
        {
            clear();
            function_ = kInvalidIrFunctionId;
            return;
        }
        const auto& function = program.functions[function_];
        const auto first = function.firstRegister;
        const auto count = function.registerCount;
        if (first_ != first || count_ != count || !coversRegisterRange(program, first, count))
        {
            clear();
            function_ = kInvalidIrFunctionId;
            return;
        }

        for (std::size_t offset = count; offset != 0; --offset)
        {
            auto& value = cells_[offset].value;
            value.endLifetime();
            if (value.managed.resource() != resource_)
            {
                value.managed = VmManagedPayload(resource_);
            }
            const auto index = first + offset - 1;
            value.type = program.registerTypes.data()[index];
            value.enumType = program.registerEnumTypes.data()[index];
            value.structType = program.registerStructTypes.data()[index];
            value.arrayType = program.registerArrayTypes.data()[index];
            value.containerType = program.registerContainerTypes.data()[index];
            value.referenceType = program.registerReferenceTypes.data()[index];
        }
    }

    FrameRegisters(std::pmr::memory_resource* resource, Cell* cells) noexcept
        : resource_(resource)
        , cells_(cells)
        , count_(cells[0].header.count)
        , function_(cells[0].header.function)
        , first_(cells[0].header.first)
    {
    }

    // Register reads use inline metadata; the allocation header records these
    // fields only while the slab belongs to the idle directory.
    std::pmr::memory_resource* resource_;
    Cell* cells_ = nullptr;
    std::size_t count_ = 0;
    IrFunctionId function_ = kInvalidIrFunctionId;
    IrRegister first_ = 0;
};

// Only empty lifetimes enter these buckets. The byte limit includes every cell
// and allocation alignment padding; the directory itself is fixed owner state.
class FrameRegisterPool
{
public:
    FrameRegisterPool(const BytecodeProgram& program, std::pmr::memory_resource* resource) noexcept
        : program_(program)
        , resource_(resource)
    {
    }

    FrameRegisterPool(const FrameRegisterPool&) = delete;
    FrameRegisterPool& operator=(const FrameRegisterPool&) = delete;

    ~FrameRegisterPool()
    {
        clear();
    }

    [[nodiscard]] FrameRegisters acquire(IrFunctionId function)
    {
        // Every retained slab contributes positive bytes. An empty directory
        // needs neither a bucket search nor eviction before fresh allocation.
        if (idleBytes_ != 0)
        {
            for (auto* link = &idle_[bucket(function)]; *link; link = &(*link)[0].header.next)
            {
                if ((*link)[0].header.function == function)
                {
                    return take(*link, function);
                }
            }
            const auto count = program_.functions.at(function).registerCount;
            Cell** selected = nullptr;
            for (auto& head : idle_)
            {
                for (auto* link = &head; *link; link = &(*link)[0].header.next)
                {
                    if ((*link)[0].header.capacity >= count &&
                        (!selected || (*link)[0].header.capacity < (*selected)[0].header.capacity))
                    {
                        selected = link;
                    }
                }
            }
            if (selected)
            {
                return take(*selected, function);
            }
            // Evict unsuitable idle bytes before fresh allocation. Never retry
            // an allocator failure or allocate bookkeeping while releasing.
            clear();
        }
        FrameRegisters registers(resource_);
        registers.initialize(program_, function);
        return registers;
    }

    void release(FrameRegisters&& registers) noexcept
    {
        if (!registers.cells_)
        {
            return;
        }
        const auto bytes = registers.allocationBytes();
        const auto mayRetain = [&]() noexcept
        {
            return !clearing_ && registers.resource_ == resource_ && bytes <= kMaximumIdleBytes - idleBytes_;
        };
        if (mayRetain())
        {
            registers.retire(program_);
        }
        else
        {
            registers.clear();
        }
        // Destructors may have cleared or filled the pool. Nothing has been
        // published yet, so repeat admission after all value cleanup finishes.
        if (!mayRetain())
        {
            registers.clear();
            return;
        }
        registers.header().count = std::exchange(registers.count_, 0);
        registers.header().function = registers.function_;
        registers.header().first = registers.first_;
        Cell* cells = std::exchange(registers.cells_, nullptr);
        auto& head = idle_[bucket(cells[0].header.function)];
        cells[0].header.next = head;
        head = cells;
        idleBytes_ += bytes;
    }

    void clear() noexcept
    {
        if (idleBytes_ == 0)
        {
            // A nested clear during detached-slab destruction must preserve the
            // outer clearing flag, which prevents callbacks from retaining slabs.
            return;
        }
        const bool wasClearing = std::exchange(clearing_, true);
        auto detached = idle_;
        idle_.fill(nullptr);
        idleBytes_ = 0;
        for (auto* head : detached)
        {
            while (head)
            {
                FrameRegisters registers(resource_, head);
                head = head[0].header.next;
                registers.header().next = nullptr;
            }
        }
        clearing_ = wasClearing;
    }

private:
    using Cell = FrameRegisters::Cell;

    [[nodiscard]] static std::size_t bucket(IrFunctionId function) noexcept
    {
        return function % kBucketCount;
    }

    [[nodiscard]] FrameRegisters take(Cell*& link, IrFunctionId function)
    {
        FrameRegisters registers(resource_, link);
        link = link[0].header.next;
        registers.header().next = nullptr;
        idleBytes_ -= registers.allocationBytes();
        if (registers.function_ != function || registers.count_ == 0)
        {
            registers.initialize(program_, function);
        }
        return registers;
    }

    static constexpr std::size_t kMaximumIdleBytes = runtime::physicalSizeLimit(std::uint64_t{1024} * 1024U);
    static constexpr std::size_t kBucketCount = 64;
    const BytecodeProgram& program_;
    std::pmr::memory_resource* resource_;
    std::array<Cell*, kBucketCount> idle_{};
    std::size_t idleBytes_ = 0;
    bool clearing_ = false;
};
}
