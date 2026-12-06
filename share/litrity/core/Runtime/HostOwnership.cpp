#include "Runtime/HostOwnership.h"
#include "Runtime/VerificationBuffer.h"

#include <stdexcept>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace litrity::runtime
{
namespace
{
constexpr std::uint8_t unique = 1;
constexpr std::uint8_t host = 2;
constexpr std::uint8_t kQueued = 64;
constexpr std::uint8_t kExecutorShift = 2;
constexpr OperationFailure resourceLimit{OperationFailureKind::ResourceLimit,
                                         "host ownership type graph exceeds its resource limit"};
constexpr OperationFailure invalidType{OperationFailureKind::InternalFailure, "invalid host ownership type graph"};

struct Edge
{
    std::uint32_t owner;
    std::uint32_t next;
};

struct TypedTypes
{
    const TypedProgram& program;

    auto structureCount() const
    {
        return program.structTypeCount();
    }

    auto arrayCount() const
    {
        return program.arrayTypeCount();
    }

    auto containerCount() const
    {
        return program.containerTypeCount();
    }

    auto contract(std::uint32_t id) const
    {
        return program.structType(id).hostObject;
    }

    auto fieldCount(std::uint32_t id) const
    {
        return program.structType(id).fieldCount;
    }

    auto field(std::uint32_t id, std::uint32_t field) const
    {
        return program.structFieldType(program.structType(id).fieldOffset + field);
    }

    auto element(std::uint32_t id) const
    {
        return program.arrayType(id).element;
    }

    bool hasElements(std::uint32_t id) const
    {
        const auto& type = program.arrayType(id);
        return !type.dynamic && type.length != 0;
    }

    auto containerValue(std::uint32_t id) const
    {
        return program.containerType(id).value;
    }
};

struct SchemaTypes
{
    TypeSchemaView types;

    auto structureCount() const
    {
        return types.structTypes.size();
    }

    auto arrayCount() const
    {
        return types.arrayTypes.size();
    }

    auto containerCount() const
    {
        return types.containerTypes.size();
    }

    auto contract(std::uint32_t id) const
    {
        return types.structTypes[id].hostObject;
    }

    auto fieldCount(std::uint32_t id) const
    {
        return types.structTypes[id].fields.size();
    }

    auto field(std::uint32_t id, std::uint32_t field) const
    {
        return types.structTypes[id].fields[field];
    }

    auto element(std::uint32_t id) const
    {
        return types.arrayTypes[id].element;
    }

    bool hasElements(std::uint32_t id) const
    {
        const auto& type = types.arrayTypes[id];
        return !type.dynamic && type.length != 0;
    }

    auto containerValue(std::uint32_t id) const
    {
        return types.containerTypes[id].value;
    }
};
}

std::uint32_t HostOwnershipTypes::index(IrTypeMetadata type) const noexcept
{
    switch (type.type)
    {
    case ValueType::Struct:
        return type.structType < structures_ ? type.structType : std::numeric_limits<std::uint32_t>::max();
    case ValueType::FixedArray:
    case ValueType::DynamicArray:
        return type.arrayType < arrays_ ? structures_ + type.arrayType : std::numeric_limits<std::uint32_t>::max();
    case ValueType::Container:
        return type.containerType < containers_ ? structures_ + arrays_ + type.containerType
                                                : std::numeric_limits<std::uint32_t>::max();
    default:
        return std::numeric_limits<std::uint32_t>::max();
    }
}

std::uint8_t HostOwnershipTypes::flags(IrTypeMetadata type) const noexcept
{
    if (!flags_)
    {
        return 0;
    }
    const auto id = index(type);
    return id < flags_.get_deleter().count ? flags_[id] : 0;
}

bool HostOwnershipTypes::containsUnique(IrTypeMetadata type) const noexcept
{
    return (flags(type) & unique) != 0;
}

bool HostOwnershipTypes::containsHost(IrTypeMetadata type) const noexcept
{
    return (flags(type) & host) != 0;
}

std::uint8_t HostOwnershipTypes::requiredExecutors(IrTypeMetadata type) const noexcept
{
    return (flags(type) >> kExecutorShift) & 15;
}

template <class Types>
std::expected<HostOwnershipTypes, OperationFailure> HostOwnershipTypes::buildTypes(const Types& types,
                                                                                   std::pmr::memory_resource* resource,
                                                                                   HostOwnershipLimits limits) noexcept
{
    if (!resource)
    {
        return std::unexpected(invalidType);
    }
    try
    {
        HostOwnershipTypes result(resource);
        const auto structures = types.structureCount();
        const auto arrays = types.arrayCount();
        const auto containers = types.containerCount();
        if (structures > std::numeric_limits<std::uint32_t>::max() ||
            arrays > std::numeric_limits<std::uint32_t>::max() ||
            containers > std::numeric_limits<std::uint32_t>::max())
        {
            return std::unexpected(resourceLimit);
        }
        const auto count = static_cast<std::uint64_t>(structures) + arrays + containers;
        if (count > std::numeric_limits<std::uint32_t>::max() || structures > limits.maximumWork)
        {
            return std::unexpected(resourceLimit);
        }
        result.structures_ = static_cast<std::uint32_t>(structures);
        result.arrays_ = static_cast<std::uint32_t>(arrays);
        result.containers_ = static_cast<std::uint32_t>(containers);
        bool hasHost = false;
        result.work_ = structures;
        std::uint64_t edgeLimit = static_cast<std::uint64_t>(arrays) + containers;
        for (std::uint32_t id = 0; id < structures; ++id)
        {
            const auto contract = types.contract(id);
            if (!interop::validHostObjectType(contract) ||
                (contract.kind != interop::HostObjectKind::None && types.fieldCount(id)))
            {
                return std::unexpected(invalidType);
            }
            hasHost |= contract.kind != interop::HostObjectKind::None;
            result.unique_ |= contract.kind == interop::HostObjectKind::Unique;
            edgeLimit += types.fieldCount(id);
            if (edgeLimit > std::numeric_limits<std::uint32_t>::max())
            {
                return std::unexpected(resourceLimit);
            }
        }
        if (!hasHost)
        {
            return result;
        }
        result.work_ = count * 3 + edgeLimit * 2;
        const auto scratch = count * (sizeof(std::uint8_t) + 2 * sizeof(std::uint32_t)) + edgeLimit * sizeof(Edge);
        if (scratch > limits.maximumScratchBytes || scratch > std::numeric_limits<std::size_t>::max() ||
            result.work_ > limits.maximumWork)
        {
            return std::unexpected(resourceLimit);
        }
        const auto size = static_cast<std::size_t>(count);
        auto* flags = std::pmr::polymorphic_allocator<std::uint8_t>{resource}.allocate(size);
        std::uninitialized_fill_n(flags, size, std::uint8_t{0});
        result.flags_.get_deleter().count = size;
        result.flags_.reset(flags);
        VerificationBuffer<std::uint32_t> heads(size, std::numeric_limits<std::uint32_t>::max(), resource);
        VerificationBuffer<Edge> edges(resource);
        VerificationBuffer<std::uint32_t> pending(resource);
        edges.reserve(static_cast<std::size_t>(edgeLimit));
        pending.resize(static_cast<std::size_t>(count));
        std::size_t queueHead = 0;
        std::size_t queueTail = 0;
        std::size_t queued = 0;
        const auto enqueue = [&](std::uint32_t id)
        {
            if (result.flags_[id] & kQueued)
            {
                return;
            }
            result.flags_[id] |= kQueued;
            pending[queueTail] = id;
            if (++queueTail == pending.size())
            {
                queueTail = 0;
            }
            ++queued;
        };
        const auto edge = [&](std::uint32_t owner, IrTypeMetadata type)
        {
            const auto child = result.index(type);
            if (child == std::numeric_limits<std::uint32_t>::max())
            {
                switch (type.type)
                {
                case ValueType::Struct:
                case ValueType::FixedArray:
                case ValueType::DynamicArray:
                case ValueType::Container:
                    return false;
                default:
                    return true;
                }
            }
            edges.push_back({owner, heads[child]});
            heads[child] = static_cast<std::uint32_t>(edges.size() - 1);
            return true;
        };
        for (std::uint32_t id = 0; id < structures; ++id)
        {
            const auto contract = types.contract(id);
            if (contract.kind != interop::HostObjectKind::None)
            {
                const auto executor = static_cast<std::uint8_t>(
                    std::uint32_t{1} << (kExecutorShift + static_cast<std::uint32_t>(contract.executor)));
                result.flags_[id] = static_cast<std::uint8_t>(
                    host | executor | (contract.kind == interop::HostObjectKind::Unique ? unique : 0));
                enqueue(id);
            }
            for (std::uint32_t field = 0; field < types.fieldCount(id); ++field)
            {
                if (!edge(id, types.field(id, field)))
                {
                    return std::unexpected(invalidType);
                }
            }
        }
        for (std::uint32_t id = 0; id < arrays; ++id)
        {
            if (!edge(result.structures_ + id, types.element(id)))
            {
                return std::unexpected(invalidType);
            }
        }
        for (std::uint32_t id = 0; id < containers; ++id)
        {
            if (!edge(result.structures_ + result.arrays_ + id, types.containerValue(id)))
            {
                return std::unexpected(invalidType);
            }
        }
        while (queued)
        {
            if (result.work_ == limits.maximumWork)
            {
                return std::unexpected(resourceLimit);
            }
            ++result.work_;
            const auto child = pending[queueHead];
            if (++queueHead == pending.size())
            {
                queueHead = 0;
            }
            --queued;
            result.flags_[child] &= static_cast<std::uint8_t>(~kQueued);
            for (auto id = heads[child]; id != std::numeric_limits<std::uint32_t>::max(); id = edges[id].next)
            {
                if (result.work_ == limits.maximumWork)
                {
                    return std::unexpected(resourceLimit);
                }
                ++result.work_;
                const auto parent = edges[id].owner;
                const bool required = parent < result.structures_ || (parent - result.structures_ < result.arrays_ &&
                                                                      types.hasElements(parent - result.structures_));
                const auto inherited =
                    required ? result.flags_[child] : static_cast<std::uint8_t>(result.flags_[child] & (unique | host));
                const auto combined = static_cast<std::uint8_t>(result.flags_[parent] | inherited);
                if (combined != result.flags_[parent])
                {
                    result.flags_[parent] = combined;
                    enqueue(parent);
                }
            }
        }
        return result;
    }
    catch (const OperationFailure& failure)
    {
        return std::unexpected(failure);
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(
            OperationFailure{OperationFailureKind::OutOfMemory, "host ownership type allocation failed"});
    }
    catch (const std::length_error&)
    {
        return std::unexpected(resourceLimit);
    }
    catch (...)
    {
        return std::unexpected(invalidType);
    }
}

std::expected<HostOwnershipTypes, OperationFailure> HostOwnershipTypes::build(const TypedProgram& types,
                                                                              std::pmr::memory_resource* resource,
                                                                              HostOwnershipLimits limits) noexcept
{
    return buildTypes(TypedTypes{types}, resource, limits);
}

std::expected<HostOwnershipTypes, OperationFailure> HostOwnershipTypes::build(TypeSchemaView types,
                                                                              std::pmr::memory_resource* resource,
                                                                              HostOwnershipLimits limits) noexcept
{
    return buildTypes(SchemaTypes{types}, resource, limits);
}
}
