#pragma once

#include "Runtime/OperationFailure.h"
#include "Runtime/ContainerOperation.h"
#include "Runtime/StoragePath.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory_resource>
#include <vector>
#include <cstddef>
#include <limits>

namespace litrity::runtime
{
class ReferenceOrigins
{
    struct Uncancelled
    {
        [[nodiscard]] static constexpr bool poll() noexcept
        {
            return false;
        }

        [[nodiscard]] static constexpr bool pollBatch(std::uint32_t) noexcept
        {
            return false;
        }

        [[nodiscard]] static constexpr bool requested() noexcept
        {
            return false;
        }
    };

public:
    explicit ReferenceOrigins(std::pmr::memory_resource* memory) noexcept
        : offsets_(memory)
        , children_(memory)
        , visited_(memory)
        , pending_(memory)
        , projections_(memory)
        , projectionCounts_(memory)
        , leftPath_(memory)
        , rightPath_(memory)
    {
    }

    [[nodiscard]] static std::uint64_t
    requiredBytes(std::uint32_t registers, std::uint32_t edges, bool storagePaths = false, bool reverseEdges = true)
    {
        if (storagePaths && !reverseEdges)
        {
            throw OperationFailure{OperationFailureKind::InternalFailure,
                                   "reference-origin storage paths require reverse edges"};
        }
        return edges == 0
                   ? 0
                   : ((reverseEdges ? 4ULL : 3ULL) * registers + (reverseEdges ? 2ULL : 1ULL) +
                      (reverseEdges ? 2ULL : 1ULL) * edges) *
                             sizeof(std::uint32_t) +
                         (storagePaths ? registers * (6ULL * sizeof(StorageProjection) + sizeof(std::uint64_t) + 2)
                                       : 0);
    }

    template <class Visit, class Constant, class Parameter>
    void buildStoragePaths(Visit&& visit, Constant&& constant, std::uint32_t parameterCount, Parameter&& parameter)
    {
        Uncancelled cancellation;
        static_cast<void>(buildStoragePaths(visit, constant, parameterCount, parameter, cancellation));
    }

    template <class Visit, class Constant, class Parameter, class Cancellation>
    [[nodiscard]] bool buildStoragePaths(Visit&& visit,
                                         Constant&& constant,
                                         std::uint32_t parameterCount,
                                         Parameter&& parameter,
                                         Cancellation& cancellation)
    {
        if (cancellation.requested())
        {
            return false;
        }
        requireReverseEdges();
        if (offsets_.empty())
        {
            return !cancellation.requested();
        }
        const auto count = visited_.size();
        auto* memory = projections_.get_allocator().resource();
        std::pmr::vector<std::uint64_t> constants(count, std::numeric_limits<std::uint64_t>::max(), memory);
        if (cancellation.requested())
        {
            return false;
        }
        std::pmr::vector<std::uint8_t> definitions(count, 0, memory);
        if (cancellation.requested())
        {
            return false;
        }
        projections_.resize(count);
        if (cancellation.requested())
        {
            return false;
        }
        projectionCounts_.resize(count, 0);
        if (cancellation.requested())
        {
            return false;
        }
        leftPath_.reserve(2 * count);
        if (cancellation.requested())
        {
            return false;
        }
        rightPath_.reserve(2 * count);
        if (cancellation.requested())
        {
            return false;
        }
        spend(6 * count);
        for (std::uint32_t index = 0; index < parameterCount; ++index)
        {
            if (cancellation.poll())
            {
                return false;
            }
            spend(1);
            definitions[parameter(index) - first_] = 2;
        }
        if (!visit(
                [&](const auto& instruction)
                {
                    if (cancellation.poll())
                    {
                        return false;
                    }
                    spend(1);
                    using Op = decltype(instruction.opcode);
                    if (instruction.result != std::numeric_limits<std::uint32_t>::max())
                    {
                        const std::uint32_t local = instruction.result - first_;
                        definitions[local] = std::min<std::uint8_t>(2, definitions[local] + 1);
                        if (instruction.opcode == Op::LoadI32)
                        {
                            constants[local] = constant(instruction);
                        }
                    }
                    if (instruction.opcode == Op::MakeReference &&
                        instruction.first != std::numeric_limits<std::uint32_t>::max())
                    {
                        definitions[instruction.first - first_] = 2;
                    }
                    return true;
                }))
        {
            return false;
        }
        return visit(
                   [&](const auto& instruction)
                   {
                       if (cancellation.poll())
                       {
                           return false;
                       }
                       spend(1);
                       if (instruction.result == std::numeric_limits<std::uint32_t>::max())
                       {
                           return true;
                       }
                       const std::uint32_t local = instruction.result - first_;
                       if (definitions[local] != 1)
                       {
                           projectionCounts_[local] = (+std::numeric_limits<std::uint8_t>::max());
                           return true;
                       }
                       const auto index = [&](std::uint32_t reg)
                       {
                           return reg != std::numeric_limits<std::uint32_t>::max() && definitions[reg - first_] == 1
                                      ? constants[reg - first_]
                                      : std::numeric_limits<std::uint64_t>::max();
                       };
                       const auto projection = [&](StorageProjectionKind kind, std::uint64_t value)
                       {
                           projectionCounts_[local] = 1;
                           projections_[local][0] = {kind, value};
                       };
                       using Op = decltype(instruction.opcode);
                       switch (instruction.opcode)
                       {
                       case Op::ReferenceStructField:
                       case Op::LoadStructField:
                           projection(StorageProjectionKind::Field, instruction.fieldIndex);
                           break;
                       case Op::ReferenceArrayElement:
                       case Op::LoadArrayElement:
                           projection(StorageProjectionKind::Element, index(instruction.second));
                           break;
                       case Op::ReferenceContainerElement:
                           if (instruction.immediate == static_cast<std::int64_t>(ContainerProjection::Matrix))
                           {
                               projectionCounts_[local] = 2;
                               projections_[local][0] = {StorageProjectionKind::MatrixRow, index(instruction.second)};
                               projections_[local][1] = {StorageProjectionKind::MatrixColumn, index(instruction.third)};
                           }
                           else
                           {
                               projection(StorageProjectionKind::Element,
                                          instruction.immediate == static_cast<std::int64_t>(ContainerProjection::Index)
                                              ? index(instruction.second)
                                              : std::numeric_limits<std::uint64_t>::max());
                           }
                           break;
                       case Op::ContainerCursorReference:
                       case Op::LoadMapValue:
                       case Op::LoadMapKeyAt:
                       case Op::LoadMapValueAt:
                           projection(StorageProjectionKind::Element, std::numeric_limits<std::uint64_t>::max());
                           break;
                       default:
                           break;
                       }
                       return true;
                   }) &&
               !cancellation.requested();
    }

    template <class Enumerate>
    void build(std::uint32_t first,
               std::uint32_t registers,
               std::uint32_t edges,
               Enumerate&& enumerate,
               bool reverseEdges = true)
    {
        Uncancelled cancellation;
        // Existing bytecode enumerators ignore callback results and always finish.
        const auto complete = [&](auto&& edge)
        {
            enumerate(edge);
            return true;
        };
        static_cast<void>(build(first, registers, edges, complete, cancellation, reverseEdges));
    }

    template <class Enumerate, class Cancellation>
    [[nodiscard]] bool build(std::uint32_t first,
                             std::uint32_t registers,
                             std::uint32_t edges,
                             Enumerate&& enumerate,
                             Cancellation& cancellation,
                             bool reverseEdges = true)
    {
        // Register ranges and operand types are verified before this graph is built.
        // Enumerate must propagate a false edge result. A false build result
        // requires discarding this graph before any invalidation/traversal.
        if (cancellation.requested())
        {
            return false;
        }
        if (hasBuild_)
        {
            // Drop omitted storage only when switching to lifetime-only use.
            // Ordinary rebuilds retain their bounded reusable capacities.
            if (reverseEdges_ && !reverseEdges)
            {
                const auto release = []<class T>(std::pmr::vector<T>& values)
                {
                    std::pmr::vector<T> empty(values.get_allocator());
                    values.swap(empty);
                };
                release(offsets_);
                release(children_);
                release(projections_);
                release(projectionCounts_);
                release(leftPath_);
                release(rightPath_);
            }
            offsets_.clear();
            children_.clear();
            visited_.clear();
            pending_.clear();
            projections_.clear();
            projectionCounts_.clear();
            leftPath_.clear();
            rightPath_.clear();
        }
        hasBuild_ = true;
        reverseEdges_ = reverseEdges;
        first_ = first;
        reverseOffset_ = 0;
        generation_ = 0;
        if (edges == 0)
        {
            return true;
        }
        if (edges > std::numeric_limits<std::uint32_t>::max() / 2 ||
            requiredBytes(registers, edges, false, reverseEdges) > std::numeric_limits<std::size_t>::max())
        {
            throw OperationFailure{OperationFailureKind::ResourceLimit, "reference-origin index limit exceeded"};
        }
        reverseOffset_ = static_cast<std::size_t>(registers) + 1;
        offsets_.resize((reverseEdges ? 2 : 1) * reverseOffset_, 0);
        if (cancellation.requested())
        {
            return false;
        }
        children_.resize((reverseEdges ? 2 : 1) * static_cast<std::size_t>(edges));
        if (cancellation.requested())
        {
            return false;
        }
        visited_.resize(registers, 0);
        if (cancellation.requested())
        {
            return false;
        }
        pending_.resize(registers);
        if (cancellation.requested())
        {
            return false;
        }
        if (!enumerate(
                [&](std::uint32_t parent, std::uint32_t child)
                {
                    if (cancellation.poll())
                    {
                        return false;
                    }
                    if (parent == child)
                    {
                        return true;
                    }
                    ++offsets_[parent - first + 1];
                    if (reverseEdges)
                    {
                        ++offsets_[reverseOffset_ + child - first + 1];
                    }
                    return true;
                }) ||
            cancellation.requested())
        {
            return false;
        }
        for (std::uint32_t begin = 0; begin < registers;)
        {
            const std::uint32_t end = begin + std::min<std::uint32_t>(registers - begin, std::uint32_t{1024});
            for (auto index = begin; index < end; ++index)
            {
                offsets_[index + 1] += offsets_[index];
                pending_[index] = offsets_[index];
            }
            if (cancellation.pollBatch(end - begin))
            {
                return false;
            }
            begin = end;
        }
        if (!enumerate(
                [&](std::uint32_t parent, std::uint32_t child)
                {
                    if (cancellation.poll())
                    {
                        return false;
                    }
                    if (parent != child)
                    {
                        children_[pending_[parent - first]++] = child - first;
                    }
                    return true;
                }) ||
            cancellation.requested())
        {
            return false;
        }
        if (!reverseEdges)
        {
            return true;
        }
        offsets_[reverseOffset_] = edges;
        for (std::uint32_t begin = 0; begin < registers;)
        {
            const std::uint32_t end = begin + std::min<std::uint32_t>(registers - begin, std::uint32_t{1024});
            for (auto index = begin; index < end; ++index)
            {
                offsets_[reverseOffset_ + index + 1] += offsets_[reverseOffset_ + index];
                pending_[index] = offsets_[reverseOffset_ + index];
            }
            if (cancellation.pollBatch(end - begin))
            {
                return false;
            }
            begin = end;
        }
        if (!enumerate(
                [&](std::uint32_t parent, std::uint32_t child)
                {
                    if (cancellation.poll())
                    {
                        return false;
                    }
                    if (parent != child)
                    {
                        children_[pending_[child - first]++] = parent - first;
                    }
                    return true;
                }))
        {
            return false;
        }
        return !cancellation.requested();
    }

    void setWorkLimit(std::uint64_t work) noexcept
    {
        remainingWork_ = work;
        workUnits_ = 0;
    }

    [[nodiscard]] std::uint64_t workUnits() const noexcept
    {
        return workUnits_;
    }

    template <class Clear> void invalidate(std::uint32_t root, Clear&& clear)
    {
        Uncancelled cancellation;
        static_cast<void>(invalidate(root, clear, cancellation));
    }

    template <class Clear, class Cancellation>
    [[nodiscard]] bool invalidate(std::uint32_t root, Clear&& clear, Cancellation& cancellation)
    {
        if (cancellation.requested())
        {
            return false;
        }
        if (offsets_.empty() || root < first_ || root - first_ >= visited_.size())
        {
            return true;
        }
        const std::uint32_t local = root - first_;
        if (offsets_[local] == offsets_[local + 1])
        {
            return true;
        }
        if (++generation_ == 0)
        {
            spend(visited_.size());
            std::fill(visited_.begin(), visited_.end(), 0);
            generation_ = 1;
        }
        std::size_t count = 1;
        pending_[0] = local;
        visited_[local] = generation_;
        for (std::size_t index = 0; index < count; ++index)
        {
            if (cancellation.poll())
            {
                return false;
            }
            const auto parent = pending_[index];
            spend(1ULL + offsets_[parent + 1] - offsets_[parent]);
            for (auto edge = offsets_[parent]; edge < offsets_[parent + 1]; ++edge)
            {
                if (cancellation.poll())
                {
                    return false;
                }
                const auto child = children_[edge];
                if (visited_[child] == generation_)
                {
                    continue;
                }
                visited_[child] = generation_;
                clear(first_ + child);
                pending_[count++] = child;
            }
        }
        return !cancellation.requested();
    }

    template <class Clear>
    void invalidateStorage(std::uint32_t root, Clear&& clear, std::span<const StorageProjection> suffix = {})
    {
        Uncancelled cancellation;
        static_cast<void>(invalidateStorage(root, clear, cancellation, suffix));
    }

    template <class Clear, class Cancellation>
    [[nodiscard]] bool invalidateStorage(std::uint32_t root,
                                         Clear&& clear,
                                         Cancellation& cancellation,
                                         std::span<const StorageProjection> suffix = {})
    {
        if (cancellation.requested())
        {
            return false;
        }
        requireReverseEdges();
        if (offsets_.empty() || root < first_ || root - first_ >= visited_.size())
        {
            return true;
        }
        // The mutation path is invariant across candidates; build it once.
        const auto storageRoot = projections_.empty() ? std::numeric_limits<std::uint32_t>::max()
                                                      : storagePath(root, leftPath_, cancellation);
        if (cancellation.requested())
        {
            return false;
        }
        if (storageRoot != std::numeric_limits<std::uint32_t>::max())
        {
            if (suffix.size() > 2 * visited_.size() - leftPath_.size())
            {
                throw OperationFailure{OperationFailureKind::ResourceLimit, "reference-origin path limit exceeded"};
            }
            spend(suffix.size());
            leftPath_.insert(leftPath_.end(), suffix.begin(), suffix.end());
        }
        if (++generation_ == 0)
        {
            spend(visited_.size());
            std::fill(visited_.begin(), visited_.end(), 0);
            generation_ = 1;
        }
        std::size_t count = 1;
        pending_[0] = root - first_;
        visited_[root - first_] = generation_;
        const auto append = [&](std::size_t offset)
        {
            spend(1ULL + offsets_[offset + 1] - offsets_[offset]);
            for (auto edge = offsets_[offset]; edge < offsets_[offset + 1]; ++edge)
            {
                if (cancellation.poll())
                {
                    return false;
                }
                const auto next = children_[edge];
                if (visited_[next] == generation_)
                {
                    continue;
                }
                visited_[next] = generation_;
                pending_[count++] = next;
            }
            return true;
        };
        for (std::size_t index = 0; index < count; ++index)
        {
            if (cancellation.poll() || !append(reverseOffset_ + pending_[index]))
            {
                return false;
            }
        }
        const auto ancestors = count;
        for (std::size_t index = 0; index < count; ++index)
        {
            if (cancellation.poll())
            {
                return false;
            }
            const auto node = pending_[index];
            const bool disjoint = storageDisjoint(storageRoot, first_ + node, cancellation);
            if (cancellation.requested())
            {
                return false;
            }
            if (!disjoint)
            {
                clear(first_ + node, index < ancestors);
            }
            if (!append(node))
            {
                return false;
            }
        }
        return !cancellation.requested();
    }

private:
    template <class Cancellation>
    [[nodiscard]] std::uint32_t
    storagePath(std::uint32_t reg, std::pmr::vector<StorageProjection>& result, Cancellation& cancellation)
    {
        result.clear();
        std::uint32_t local = reg - first_;
        for (std::size_t step = 0; step < visited_.size(); ++step)
        {
            if (cancellation.poll())
            {
                return std::numeric_limits<std::uint32_t>::max();
            }
            spend(1);
            const auto begin = offsets_[reverseOffset_ + local];
            const auto end = offsets_[reverseOffset_ + local + 1];
            if (begin == end)
            {
                spend(result.size());
                std::reverse(result.begin(), result.end());
                return local;
            }
            if (end - begin != 1 || projectionCounts_[local] == (+std::numeric_limits<std::uint8_t>::max()))
            {
                return std::numeric_limits<std::uint32_t>::max();
            }
            for (auto index = projectionCounts_[local]; index != 0; --index)
            {
                result.push_back(projections_[local][index - 1]);
            }
            local = children_[begin];
        }
        return std::numeric_limits<std::uint32_t>::max();
    }

    template <class Cancellation>
    [[nodiscard]] bool storageDisjoint(std::uint32_t storageRoot, std::uint32_t right, Cancellation& cancellation)
    {
        if (storageRoot == std::numeric_limits<std::uint32_t>::max() ||
            storagePath(right, rightPath_, cancellation) != storageRoot)
        {
            return false;
        }
        spend(std::min(leftPath_.size(), rightPath_.size()));
        return storagePathsDisjoint(leftPath_, rightPath_, cancellation);
    }

    void requireReverseEdges() const
    {
        if (!reverseEdges_)
        {
            throw OperationFailure{OperationFailureKind::InternalFailure,
                                   "reference-origin graph does not support this traversal"};
        }
    }

    void spend(std::uint64_t work)
    {
        if (work > remainingWork_)
        {
            throw OperationFailure{OperationFailureKind::ResourceLimit,
                                   "reference-origin verification work limit exceeded"};
        }
        remainingWork_ -= work;
        workUnits_ += work;
    }

    std::pmr::vector<std::uint32_t> offsets_;
    std::pmr::vector<std::uint32_t> children_;
    std::pmr::vector<std::uint32_t> visited_;
    std::pmr::vector<std::uint32_t> pending_;
    std::pmr::vector<std::array<StorageProjection, 2>> projections_;
    std::pmr::vector<std::uint8_t> projectionCounts_;
    std::pmr::vector<StorageProjection> leftPath_;
    std::pmr::vector<StorageProjection> rightPath_;
    std::size_t reverseOffset_ = 0;
    std::uint32_t first_ = 0;
    std::uint32_t generation_ = 0;
    std::uint64_t remainingWork_ = std::uint64_t{64} * std::uint64_t{1024} * 1024;
    std::uint64_t workUnits_ = 0;
    bool reverseEdges_ = true;
    bool hasBuild_ = false;
};
}
