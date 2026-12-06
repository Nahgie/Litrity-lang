#pragma once

#include "Runtime/VerificationAlgorithms.h"

#include "Compiler/SourceManager.h"
#include "Compiler/TypedIR.h"
#include "Runtime/ContainerOperation.h"

#include <array>
#include "Runtime/BorrowVerificationMemory.h"
#include "Runtime/StoragePath.h"

#include <algorithm>
#include <expected>
#include <optional>
#include "Runtime/VerificationBuffer.h"
#include <cstdint>
#include <limits>

namespace litrity::runtime
{
class ReferenceArgumentOrigins
{
public:
    struct Cancelled
    {
    };

    using Result = std::expected<std::optional<SourceRange>, Cancelled>;

    ReferenceArgumentOrigins(std::pmr::memory_resource* resource, std::uint64_t scratch, std::uint64_t work) noexcept
        : memory_(resource, scratch)
        , remainingWork_(work)
    {
    }

    [[nodiscard]] std::uint64_t workUnits() const noexcept
    {
        return work_;
    }

    template <class Visit,
              class Parameter,
              class Argument,
              class IsReference,
              class ReadOnly,
              class RegisterType,
              class Cancellation>
    [[nodiscard]] Result verify(std::uint32_t firstRegister,
                                std::uint32_t registerCount,
                                std::uint32_t parameterCount,
                                Visit&& visit,
                                Parameter&& parameter,
                                Argument&& argument,
                                IsReference&& isReference,
                                ReadOnly&& readOnly,
                                RegisterType&& registerType,
                                Cancellation& cancellation)
    {
        // The control latches a successful poll until this call ends. Each
        // interrupted enumeration exits before any partial CSR is consumed.
        if (cancellation.requested())
        {
            return std::unexpected(Cancelled{});
        }
        spend(1);
        const auto callRegister = [&](const auto& instruction, std::uint32_t index)
        {
            return index == std::numeric_limits<std::uint32_t>::max() ? instruction.first
                                                                      : argument(instruction.argumentOffset + index);
        };
        const auto candidate = [&](const auto& instruction)
        {
            using Opcode = decltype(instruction.opcode);
            switch (instruction.opcode)
            {
            case Opcode::ContainerCall:
            case Opcode::LibraryCall:
            case Opcode::Call:
            case Opcode::HostCall:
            case Opcode::NativeCall:
            case Opcode::CreateOperation:
            case Opcode::SpawnOperation:
            case Opcode::GeneratorCreate:
                break;
            default:
                return false;
            }
            const bool containerCall = instruction.opcode == Opcode::ContainerCall;
            if (instruction.argumentCount < (containerCall ? 1U : 2U))
            {
                return false;
            }
            std::uint32_t references = containerCall ? 1U : 0U;
            bool mutableReference = containerCall;
            for (std::uint32_t index = 0; index < instruction.argumentCount; ++index)
            {
                if (cancellation.poll())
                {
                    return false;
                }
                spend(1);
                const auto reg = argument(instruction.argumentOffset + index);
                if (!isReference(reg))
                {
                    continue;
                }
                ++references;
                mutableReference |= !readOnly(reg);
                if (references >= 2 && mutableReference)
                {
                    return true;
                }
            }
            return false;
        };
        bool needed = false;
        visit(
            [&](const auto& instruction)
            {
                if (cancellation.poll())
                {
                    return false;
                }
                spend(1);
                needed = candidate(instruction);
                return !needed && !cancellation.cancelled();
            });
        if (cancellation.requested())
        {
            return std::unexpected(Cancelled{});
        }
        if (!needed)
        {
            return {};
        }
        bool hasProjections = false;
        bool hasArrayElements = false;
        const auto enumerate = [&](auto&& edge)
        {
            if (cancellation.requested())
            {
                return false;
            }
            spend(parameterCount);
            for (std::uint32_t index = 0; index < parameterCount; ++index)
            {
                if (cancellation.poll())
                {
                    return false;
                }
                const auto reg = parameter(index);
                if (isReference(reg))
                {
                    edge(reg - firstRegister, kStorageRoot | reg);
                }
            }
            visit(
                [&](const auto& instruction)
                {
                    if (cancellation.poll())
                    {
                        return false;
                    }
                    using Opcode = decltype(instruction.opcode);
                    spend(1);
                    switch (instruction.opcode)
                    {
                    case Opcode::MakeReference:
                        edge(instruction.result - firstRegister,
                             instruction.global != std::numeric_limits<std::uint32_t>::max()
                                 ? kStorageRoot | kGlobalRoot | instruction.global
                                 : kStorageRoot | instruction.first);
                        break;
                    case Opcode::Move:
                        if (isReference(instruction.result))
                        {
                            edge(instruction.result - firstRegister,
                                 static_cast<std::uint64_t>(instruction.first - firstRegister));
                        }
                        break;
                    case Opcode::ContainerCursorBegin:
                        if (instruction.immediate != static_cast<std::int64_t>(ContainerIterationMode::Snapshot))
                        {
                            edge(instruction.result - firstRegister,
                                 static_cast<std::uint64_t>(instruction.first - firstRegister));
                        }
                        break;
                    case Opcode::ContainerCursorReference:
                        hasProjections = true;
                        edge(instruction.result - firstRegister,
                             static_cast<std::uint64_t>(instruction.first - firstRegister));
                        break;
                    case Opcode::ReferenceContainerElement:
                    case Opcode::ReferenceArrayElement:
                    case Opcode::ReferenceStructField:
                        hasProjections = true;
                        hasArrayElements |= instruction.opcode == Opcode::ReferenceArrayElement ||
                                            instruction.opcode == Opcode::ReferenceContainerElement;
                        edge(instruction.result - firstRegister,
                             isReference(instruction.first)
                                 ? static_cast<std::uint64_t>(instruction.first - firstRegister)
                                 : kStorageRoot | instruction.first);
                        break;
                    default:
                        break;
                    }
                    return true;
                });
            return !cancellation.requested();
        };
        std::uint64_t edgeCount = 0;
        if (!enumerate(
                [&](auto, auto)
                {
                    ++edgeCount;
                }))
        {
            return std::unexpected(Cancelled{});
        }
        if (edgeCount >= std::numeric_limits<std::uint32_t>::max() ||
            registerCount == std::numeric_limits<std::uint32_t>::max())
        {
            throw OperationFailure{OperationFailureKind::ResourceLimit,
                                   "reference argument origin index limit exceeded"};
        }
        spend(4ULL * registerCount + edgeCount + 2);
        VerificationBuffer<std::uint32_t> offsets(static_cast<std::size_t>(registerCount) + 1, 0, &memory_);
        if (!enumerate(
                [&](std::uint32_t node, auto)
                {
                    ++offsets[node + 1];
                }))
        {
            return std::unexpected(Cancelled{});
        }
        for (std::size_t node = 1; node < offsets.size(); ++node)
        {
            if (cancellation.poll())
            {
                return std::unexpected(Cancelled{});
            }
            offsets[node] += offsets[node - 1];
        }
        VerificationBuffer<std::uint32_t> pending(offsets, &memory_), visited(registerCount, 0, &memory_);
        VerificationBuffer<std::uint64_t> parents(static_cast<std::size_t>(edgeCount), 0, &memory_);
        if (!enumerate(
                [&](std::uint32_t node, std::uint64_t parent)
                {
                    parents[pending[node]++] = parent;
                }))
        {
            return std::unexpected(Cancelled{});
        }
        spend((hasProjections ? 2ULL * registerCount : 0) + (hasArrayElements ? 2ULL * registerCount : 0));
        VerificationBuffer<std::uint64_t> constants(
            hasArrayElements ? registerCount : 0, std::numeric_limits<std::uint64_t>::max(), &memory_);
        VerificationBuffer<std::uint8_t> definitions(hasArrayElements ? registerCount : 0, 0, &memory_);
        VerificationBuffer<std::array<StorageProjection, 2>> projections(hasProjections ? registerCount : 0, &memory_);
        VerificationBuffer<std::uint8_t> projected(hasProjections ? registerCount : 0, 0, &memory_);
        if (cancellation.requested())
        {
            return std::unexpected(Cancelled{});
        }
        if (hasArrayElements)
        {
            for (std::uint32_t index = 0; index < parameterCount; ++index)
            {
                if (cancellation.poll())
                {
                    return std::unexpected(Cancelled{});
                }
                definitions[parameter(index) - firstRegister] = 2;
            }
            visit(
                [&](const auto& instruction)
                {
                    if (cancellation.poll())
                    {
                        return false;
                    }
                    using Opcode = decltype(instruction.opcode);
                    spend(1);
                    if (instruction.result >= firstRegister && instruction.result - firstRegister < registerCount)
                    {
                        const std::uint32_t local = instruction.result - firstRegister;
                        if (definitions[local] < 2)
                        {
                            ++definitions[local];
                        }
                        if (instruction.opcode == Opcode::LoadI32)
                        {
                            const auto type = registerType(instruction.result);
                            if (isUnsignedIntegerType(type))
                            {
                                constants[local] = instruction.unsignedImmediate;
                            }
                            else if (isSignedIntegerType(type) && instruction.immediate >= 0)
                            {
                                constants[local] = static_cast<std::uint64_t>(instruction.immediate);
                            }
                        }
                    }
                    const auto invalidateConstant = [&](std::uint32_t reg)
                    {
                        if (reg >= firstRegister && reg - firstRegister < registerCount)
                        {
                            definitions[reg - firstRegister] = 2;
                        }
                    };
                    if (instruction.opcode == Opcode::MakeReference)
                    {
                        invalidateConstant(instruction.first);
                    }
                    // These instructions also write operands outside result. A
                    // previous literal cannot prove a later projection disjoint.
                    if (instruction.opcode == Opcode::StringCodepointNext ||
                        instruction.opcode == Opcode::StringGraphemeNext)
                    {
                        invalidateConstant(instruction.second);
                        invalidateConstant(instruction.third);
                    }
                    else if (instruction.opcode == Opcode::GeneratorNext)
                    {
                        invalidateConstant(instruction.first);
                    }
                    return true;
                });
            if (cancellation.requested())
            {
                return std::unexpected(Cancelled{});
            }
        }
        if (hasProjections)
        {
            visit(
                [&](const auto& instruction)
                {
                    if (cancellation.poll())
                    {
                        return false;
                    }
                    using Opcode = decltype(instruction.opcode);
                    spend(1);
                    switch (instruction.opcode)
                    {
                    case Opcode::ReferenceStructField:
                        projected[instruction.result - firstRegister] = 1;
                        projections[instruction.result - firstRegister][0] = {StorageProjectionKind::Field,
                                                                              instruction.fieldIndex};
                        break;
                    case Opcode::ReferenceContainerElement:
                    {
                        const std::uint32_t local = instruction.result - firstRegister;
                        const auto constant = [&](std::uint32_t reg)
                        {
                            if (reg == std::numeric_limits<std::uint32_t>::max())
                            {
                                return std::numeric_limits<std::uint64_t>::max();
                            }
                            const std::uint32_t index = reg - firstRegister;
                            return definitions[index] == 1 ? constants[index]
                                                           : std::numeric_limits<std::uint64_t>::max();
                        };
                        if (instruction.immediate == static_cast<std::int64_t>(ContainerProjection::Matrix))
                        {
                            projected[local] = 2;
                            projections[local][0] = {StorageProjectionKind::MatrixRow, constant(instruction.second)};
                            projections[local][1] = {StorageProjectionKind::MatrixColumn, constant(instruction.third)};
                        }
                        else
                        {
                            projected[local] = 1;
                            projections[local][0] = {StorageProjectionKind::Element,
                                                     instruction.immediate ==
                                                             static_cast<std::int64_t>(ContainerProjection::Index)
                                                         ? constant(instruction.second)
                                                         : std::numeric_limits<std::uint64_t>::max()};
                        }
                        break;
                    }
                    case Opcode::ContainerCursorReference:
                        projected[instruction.result - firstRegister] = 1;
                        projections[instruction.result - firstRegister][0] = {
                            StorageProjectionKind::Element, std::numeric_limits<std::uint64_t>::max()};
                        break;
                    case Opcode::ReferenceArrayElement:
                    {
                        const std::uint32_t index = instruction.second - firstRegister;
                        projected[instruction.result - firstRegister] = 1;
                        projections[instruction.result - firstRegister][0] = {
                            StorageProjectionKind::Element,
                            definitions[index] == 1 ? constants[index] : std::numeric_limits<std::uint64_t>::max()};
                        break;
                    }
                    default:
                        break;
                    }
                    return true;
                });
        }
        if (cancellation.requested())
        {
            return std::unexpected(Cancelled{});
        }
        VerificationBuffer<StorageProjection> leftPath(&memory_), rightPath(&memory_);
        const auto path = [&](std::uint32_t reg, auto& result)
        {
            result.clear();
            if (!isReference(reg))
            {
                return true;
            }
            if (!hasProjections)
            {
                return false;
            }
            std::uint32_t node = reg - firstRegister;
            for (std::uint32_t step = 0; step < registerCount; ++step)
            {
                if (cancellation.poll())
                {
                    return false;
                }
                spend(1);
                if (offsets[node + 1] - offsets[node] != 1)
                {
                    return false;
                }
                for (auto index = projected[node]; index != 0; --index)
                {
                    result.push_back(projections[node][index - 1]);
                }
                const auto parent = parents[offsets[node]];
                if (parent & kStorageRoot)
                {
                    spend(result.size());
                    std::reverse(result.begin(), result.end());
                    return true;
                }
                node = static_cast<std::uint32_t>(parent);
            }
            return false;
        };
        VerificationBuffer<RootUse> roots(&memory_);
        std::uint32_t generation = 0;
        std::optional<SourceRange> conflict;
        visit(
            [&](const auto& instruction)
            {
                if (cancellation.poll())
                {
                    return false;
                }
                spend(1);
                if (!candidate(instruction))
                {
                    return !cancellation.cancelled();
                }
                roots.clear();
                using Opcode = decltype(instruction.opcode);
                const bool containerCall = instruction.opcode == Opcode::ContainerCall;
                const std::uint64_t argumentCount =
                    static_cast<std::uint64_t>(instruction.argumentCount) + containerCall;
                for (std::uint64_t position = 0; position < argumentCount; ++position)
                {
                    const bool receiver = position == instruction.argumentCount;
                    const auto index =
                        receiver ? std::numeric_limits<std::uint32_t>::max() : static_cast<std::uint32_t>(position);
                    if (cancellation.poll())
                    {
                        return false;
                    }
                    spend(1);
                    const auto reg = callRegister(instruction, index);
                    if (!isReference(reg))
                    {
                        if (receiver)
                        {
                            roots.push_back({kStorageRoot | reg, index, true});
                        }
                        continue;
                    }
                    if (++generation == 0)
                    {
                        spend(visited.size());
                        std::fill(visited.begin(), visited.end(), std::uint32_t{0});
                        generation = 1;
                    }
                    const auto before = roots.size();
                    const bool writable = !readOnly(reg);
                    pending.clear();
                    pending.push_back(reg - firstRegister);
                    visited[reg - firstRegister] = generation;
                    for (std::size_t next = 0; next < pending.size(); ++next)
                    {
                        if (cancellation.poll())
                        {
                            return false;
                        }
                        const auto node = pending[next];
                        spend(1ULL + offsets[node + 1] - offsets[node]);
                        for (auto at = offsets[node]; at < offsets[node + 1]; ++at)
                        {
                            if (cancellation.poll())
                            {
                                return false;
                            }
                            const auto parent = parents[at];
                            if (parent & kStorageRoot)
                            {
                                roots.push_back({parent, index, writable});
                            }
                            else if (visited[static_cast<std::size_t>(parent)] != generation)
                            {
                                visited[static_cast<std::size_t>(parent)] = generation;
                                pending.push_back(static_cast<std::uint32_t>(parent));
                            }
                        }
                    }
                    if (roots.size() == before)
                    {
                        conflict = instruction.range;
                        return false;
                    }
                }
                if (!sortVerificationValues(
                        std::span{roots},
                        [&](const RootUse& left, const RootUse& right)
                        {
                            spend(1);
                            return left.storage != right.storage ? left.storage < right.storage
                                                                 : left.argument < right.argument;
                        },
                        cancellation))
                {
                    return false;
                }
                spend(roots.size());
                for (std::size_t begin = 0; begin < roots.size();)
                {
                    if (cancellation.poll())
                    {
                        return false;
                    }
                    auto end = begin + 1;
                    while (end < roots.size() && roots[end].storage == roots[begin].storage)
                    {
                        if (cancellation.poll())
                        {
                            return false;
                        }
                        ++end;
                    }
                    if (!hasProjections)
                    {
                        bool writable = roots[begin].writable;
                        bool multiple = false;
                        for (auto at = begin + 1; at < end; ++at)
                        {
                            if (cancellation.poll())
                            {
                                return false;
                            }
                            writable |= roots[at].writable;
                            multiple |= roots[at].argument != roots[begin].argument;
                        }
                        if (writable && multiple)
                        {
                            conflict = instruction.range;
                            return false;
                        }
                        begin = end;
                        continue;
                    }
                    for (auto left = begin; left < end; ++left)
                    {
                        if (cancellation.poll())
                        {
                            return false;
                        }
                        for (auto right = left + 1; right < end; ++right)
                        {
                            if (cancellation.poll())
                            {
                                return false;
                            }
                            spend(1);
                            if (roots[left].argument == roots[right].argument ||
                                (!roots[left].writable && !roots[right].writable))
                            {
                                continue;
                            }
                            const bool resolved = path(callRegister(instruction, roots[left].argument), leftPath) &&
                                                  path(callRegister(instruction, roots[right].argument), rightPath);
                            if (cancellation.requested())
                            {
                                return false;
                            }
                            spend(std::min(leftPath.size(), rightPath.size()));
                            if (!resolved || !storagePathsDisjoint(leftPath, rightPath))
                            {
                                conflict = instruction.range;
                                return false;
                            }
                        }
                    }
                    begin = end;
                }
                return true;
            });
        if (cancellation.requested())
        {
            return std::unexpected(Cancelled{});
        }
        return conflict;
    }

private:
    struct RootUse
    {
        std::uint64_t storage;
        std::uint32_t argument;
        bool writable;
    };

    static constexpr std::uint64_t kStorageRoot = std::uint64_t{1} << 63;
    static constexpr std::uint64_t kGlobalRoot = std::uint64_t{1} << 62;

    void spend(std::uint64_t work)
    {
        if (work > remainingWork_)
        {
            throw OperationFailure{OperationFailureKind::ResourceLimit,
                                   "reference argument verification work limit exceeded"};
        }
        remainingWork_ -= work;
        work_ += work;
    }

    BorrowVerificationMemory memory_;
    std::uint64_t remainingWork_;
    std::uint64_t work_ = 0;
};
}
