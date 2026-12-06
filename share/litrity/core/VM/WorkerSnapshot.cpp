#include "VM/WorkerSnapshot.h"
#include "VM/ContainerStorage.h"
#include "VM/ClosedLibraryValue.h"
#include "Runtime/WorkerSnapshotLimits.h"

#include <stdexcept>
#include <cstdint>
#include <limits>

namespace litrity::detail
{
namespace
{
constexpr auto maximumValues = runtime::kMaximumWorkerSnapshotValues;
constexpr auto maximumDepth = runtime::kMaximumWorkerSnapshotDepth;
static_assert(maximumValues <= std::numeric_limits<std::uint32_t>::max() &&
              maximumDepth < std::numeric_limits<std::uint32_t>::max());

struct Pending
{
    const VmValue* source;
    VmValue* target;
    std::size_t depth;
};

struct SnapshotCursor
{
    const VmValue* source;
    VmValue* target;
    std::uint32_t remaining;
    std::uint32_t depth;
    VmContainerWalker<true> sourceWalker;
    VmContainerWalker<false> targetWalker;
};

VmValue prepareCell(const VmValue& input, std::pmr::memory_resource* target) noexcept;
VmValue adoptKey(const VmValue& input, std::pmr::memory_resource* target);

Pending nextChild(SnapshotCursor& cursor)
{
    const auto index = --cursor.remaining;
    switch (cursor.source->type)
    {
    case ValueType::Container:
    {
        const auto cell = cursor.sourceWalker.next();
        auto& destination = *cursor.target->containerStorage();
        const auto kind = destination.kind();
        if (!cell.value || (isMapContainerKind(kind) && !cell.key))
        {
            throw std::logic_error("incomplete worker snapshot source traversal");
        }

        VmValue* targetCell = nullptr;
        if (isMapContainerKind(kind) && kind != ContainerKind::FlatMap && kind != ContainerKind::FlatMultimap)
        {
            const auto key = adoptKey(*cell.key, destination.resource());
            targetCell = destination.appendSnapshot(key, prepareCell(*cell.value, destination.resource()));
        }
        else
        {
            // Only deterministic source-order copies use paired traversal.
            // Node/hash insertion always returns the exact mapped destination.
            targetCell = cursor.targetWalker.next().writable;
        }

        if (!targetCell)
        {
            throw std::logic_error("incomplete worker snapshot container traversal");
        }

        return {cell.value, targetCell, cursor.depth + 1};
    }
    case ValueType::DynamicArray:
        return {&cursor.source->dynamicArray()->values[index],
                &cursor.target->dynamicArray()->values[index],
                cursor.depth + 1};
    default:
        return {&(*cursor.source->managed.findFields())[index],
                &(*cursor.target->managed.findFields())[index],
                cursor.depth + 1};
    }
}

std::optional<Pending> nextUnpreparedChild(SnapshotCursor& cursor)
{
    while (cursor.remaining != 0)
    {
        const auto child = nextChild(cursor);
        if (!child.target->initialized)
        {
            return child;
        }
    }

    return std::nullopt;
}

VmValue snapshotHeader(const VmValue& input, std::pmr::memory_resource* target) noexcept
{
    return VmValue{.type = input.type,
                   .initialized = true,
                   .enumType = input.enumType,
                   .structType = input.structType,
                   .arrayType = input.arrayType,
                   .containerType = input.containerType,
                   .referenceType = input.referenceType,
                   .scalar = input.scalar,
                   .managed = VmManagedPayload(target)};
}

VmValue prepareCell(const VmValue& input, std::pmr::memory_resource* target) noexcept
{
    if (input.initialized && input.managed.empty())
    {
        switch (input.type)
        {
        case ValueType::Void:
        case ValueType::Bool:
        case ValueType::I8:
        case ValueType::I16:
        case ValueType::I32:
        case ValueType::I64:
        case ValueType::U8:
        case ValueType::U16:
        case ValueType::U32:
        case ValueType::U64:
        case ValueType::F32:
        case ValueType::F64:
        case ValueType::Char:
            return snapshotHeader(input, target);
        default:
            break;
        }
    }

    return VmValue{.managed = VmManagedPayload(target)};
}

VmValue adoptKey(const VmValue& input, std::pmr::memory_resource* target)
{
    if (!input.initialized ||
        (!isIntegerType(input.type) && input.type != ValueType::Char && input.type != ValueType::String))
    {
        throw std::invalid_argument("worker snapshot has an invalid associative key");
    }

    auto output = snapshotHeader(input, target);
    if (input.type == ValueType::String && input.stringValue())
    {
        if (input.managed.resource() == target && input.stringValue()->get_allocator().resource() == target)
        {
            output.stringValue() = input.stringValue();
        }
        else
        {
            output.stringValue() = std::allocate_shared<const std::pmr::string>(
                std::pmr::polymorphic_allocator<std::pmr::string>(target), std::string_view(*input.stringValue()));
        }
    }

    return output;
}

void prepareContainer(const VmContainerStorage& input, VmContainerStorage& output)
{
    auto* target = output.resource();
    input.visit(
        [&](const auto& source)
        {
            using Alternative = std::remove_cvref_t<decltype(source)>;
            constexpr auto kind = Alternative::kind;
            auto& destination = output.as<Alternative>().iterable();
            if constexpr (kind == ContainerKind::FlatMap || kind == ContainerKind::FlatMultimap)
            {
                VmCells keys{runtime::ResourceAllocator<VmValue>(target)};
                VmCells values{runtime::ResourceAllocator<VmValue>(target)};
                keys.reserve(source.cells.size());
                values.reserve(source.cells.size());
                for (const auto entry : source.cells)
                {
                    keys.push_back(adoptKey(entry.first, target));
                    values.push_back(prepareCell(entry.second, target));
                }
                destination.replace(std::move(keys), std::move(values));
            }
            else if constexpr (kind == ContainerKind::FlatSet || kind == ContainerKind::FlatMultiset)
            {
                VmCells keys{runtime::ResourceAllocator<VmValue>(target)};
                keys.reserve(source.cells.size());
                for (const auto& key : source.cells)
                {
                    keys.push_back(adoptKey(key, target));
                }
                destination.replace(std::move(keys));
            }
            else if constexpr (isMapContainerKind(kind))
            {
                if constexpr (kind == ContainerKind::HashMap || kind == ContainerKind::HashMultimap)
                {
                    destination.reserve(source.cells.size());
                }
                // The iterative cursor publishes one exact node before preparing
                // its mapped subtree. It never matches unordered iteration order.
            }
            else if constexpr (isSetContainerKind(kind))
            {
                if constexpr (kind == ContainerKind::HashSet || kind == ContainerKind::HashMultiset)
                {
                    destination.reserve(source.cells.size());
                }
                for (const auto& key : source.cells)
                {
                    if constexpr (kind == ContainerKind::TreeSet || kind == ContainerKind::TreeMultiset)
                    {
                        destination.emplace_hint(destination.end(), adoptKey(key, target));
                    }
                    else
                    {
                        destination.emplace(adoptKey(key, target));
                    }
                }
            }
            else if constexpr (kind == ContainerKind::Matrix)
            {
                VmCells values{runtime::ResourceAllocator<VmValue>(target)};
                if (!source.integers.empty())
                {
                    VmValue fill{.type = ValueType::I32, .initialized = true, .managed = VmManagedPayload(target)};
                    fill.scalar.setSignedInteger(0);
                    output.resize(input.rows(), input.columns(), fill);
                    std::ranges::copy(source.integers, output.as<VmMatrixStorage>().integers.begin());
                    return;
                }
                values.reserve(source.cells.size());
                for (const auto& cell : source.cells)
                {
                    values.push_back(prepareCell(cell, target));
                }
                output.replaceMatrix(std::move(values), input.rows(), input.columns());
            }
            else
            {
                for (const auto& cell : source.iterable())
                {
                    destination.push_back(prepareCell(cell, target));
                }
            }
        });
}

VmExecutionError failure(VmInvocationErrorKind kind) noexcept
{
    return VmInvocationError{.kind = kind};
}

VmExecutionError objectFailure(runtime::HostObjectError error) noexcept
{
    switch (error)
    {
    case runtime::HostObjectError::OutOfMemory:
        return failure(VmInvocationErrorKind::OutOfMemory);
    case runtime::HostObjectError::ResourceLimit:
        return failure(VmInvocationErrorKind::ResourceLimitExceeded);
    case runtime::HostObjectError::InternalFailure:
        return failure(VmInvocationErrorKind::InternalFailure);
    case runtime::HostObjectError::WrongContext:
    case runtime::HostObjectError::WrongType:
        return failure(VmInvocationErrorKind::TypeMismatch);
    default:
        return failure(VmInvocationErrorKind::HostCallFailure);
    }
}

}

std::expected<VmManagedPayload::HostObject, VmExecutionError>
WorkerHostTransfers::prepare(const VmManagedPayload::HostObject& source) noexcept
{
    if (!resource_ || !execution_ || committed_ || !source || !*source)
    {
        return std::unexpected(failure(VmInvocationErrorKind::HostCallFailure));
    }
    try
    {
        auto target = std::allocate_shared<runtime::HostObjectValue>(
            std::pmr::polymorphic_allocator<runtime::HostObjectValue>(resource_));
        switch (source->hostObjectType().kind)
        {
        case interop::HostObjectKind::Immutable:
        {
            auto copied = source->cloneForExecutor(destination_, *execution_);
            if (!copied)
            {
                return std::unexpected(objectFailure(copied.error()));
            }
            *target = std::move(*copied);
            break;
        }
        case interop::HostObjectKind::Unique:
        {
            auto transfer = source->prepareTransfer(destination_, *execution_);
            if (!transfer)
            {
                return std::unexpected(objectFailure(transfer.error()));
            }
            pending_.emplace_back(source, target, std::move(*transfer));
            break;
        }
        default:
            return std::unexpected(failure(VmInvocationErrorKind::TypeMismatch));
        }
        return target;
    }
    catch (const runtime::OperationFailure& cause)
    {
        return std::unexpected(failure(vmOperationFailureKind(cause.kind)));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(failure(VmInvocationErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(failure(VmInvocationErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(failure(VmInvocationErrorKind::InternalFailure));
    }
}

std::expected<void, VmExecutionError> WorkerHostTransfers::commit() noexcept
{
    if (committed_)
    {
        return std::unexpected(failure(VmInvocationErrorKind::InternalFailure));
    }
    for (auto& pending : pending_)
    {
        auto transferred = std::move(pending.transfer).commit();
        if (!transferred)
        {
            return std::unexpected(objectFailure(transferred.error()));
        }
        *pending.target = std::move(*transferred);
    }
    pending_.clear();
    committed_ = true;
    return {};
}

std::expected<VmValue, VmExecutionError>
snapshotForWorker(const VmValue& source, std::pmr::memory_resource* target, WorkerHostTransfers* hostTransfers) noexcept
{
    if (!target)
    {
        return std::unexpected(failure(VmInvocationErrorKind::InvalidArgument));
    }
    try
    {
        VmValue result{.managed = VmManagedPayload(target)};
        runtime::ResourceVector<SnapshotCursor> pending{runtime::ResourceAllocator<SnapshotCursor>(target)};
        Pending current{&source, &result, 0};
        std::size_t remaining = maximumValues - 1;
        const auto charge = [&](std::size_t count, std::size_t depth) noexcept
        {
            if (count > remaining || (count != 0 && depth >= maximumDepth))
            {
                return false;
            }
            remaining -= count;
            return true;
        };
        for (;;)
        {
            const auto& input = *current.source;
            auto& output = *current.target;
            std::size_t childCount = 0;
            if (!input.initialized || input.type == ValueType::Invalid || input.type == ValueType::Reference ||
                input.type == ValueType::ContainerCursor)
            {
                return std::unexpected(failure(VmInvocationErrorKind::InvalidArgument));
            }
            output = snapshotHeader(input, target);
            if (input.hostObject())
            {
                if (!hostTransfers)
                {
                    return std::unexpected(failure(VmInvocationErrorKind::UnsupportedType));
                }
                auto prepared = hostTransfers->prepare(input.hostObject());
                if (!prepared)
                {
                    return std::unexpected(std::move(prepared.error()));
                }
                output.hostObject() = std::move(*prepared);
            }
            else if (input.managed.closedLibrary())
            {
                if (!charge(closedSnapshotSize(input.managed.closedLibrary()), current.depth))
                {
                    return std::unexpected(failure(VmInvocationErrorKind::ResourceLimitExceeded));
                }
                output.managed.closedLibrary() = cloneClosedLibrary(input.managed.closedLibrary(), target);
            }
            else
            {
                switch (input.type)
                {
                case ValueType::String:
                case ValueType::StringBytesView:
                case ValueType::StringCodepointsView:
                case ValueType::StringGraphemesView:
                    if (input.stringValue())
                    {
                        if (input.managed.resource() == target &&
                            input.stringValue()->get_allocator().resource() == target)
                        {
                            output.stringValue() = input.stringValue();
                        }
                        else
                        {
                            output.stringValue() = std::allocate_shared<const std::pmr::string>(
                                std::pmr::polymorphic_allocator<std::pmr::string>(target),
                                std::string_view(*input.stringValue()));
                        }
                    }
                    break;
                case ValueType::DynamicArray:
                case ValueType::FixedArray:
                case ValueType::Struct:
                {
                    const auto* values = input.type == ValueType::DynamicArray
                                             ? (input.dynamicArray() ? &input.dynamicArray()->values : nullptr)
                                             : input.managed.findFields();
                    if (!values)
                    {
                        break;
                    }
                    if (!charge(values->size(), current.depth))
                    {
                        return std::unexpected(failure(VmInvocationErrorKind::ResourceLimitExceeded));
                    }
                    VmManagedPayload::Fields* copied;
                    if (input.type == ValueType::DynamicArray)
                    {
                        output.dynamicArray() = std::allocate_shared<VmArrayStorage>(
                            std::pmr::polymorphic_allocator<VmArrayStorage>(target), target);
                        copied = &output.dynamicArray()->values;
                    }
                    else
                    {
                        copied = &output.fields();
                    }
                    copied->reserve(values->size());
                    for (const auto& inputCell : *values)
                    {
                        copied->push_back(prepareCell(inputCell, target));
                    }
                    childCount = values->size();
                    break;
                }
                case ValueType::Container:
                {
                    if (!input.containerStorage())
                    {
                        break;
                    }
                    const auto& storage = *input.containerStorage();
                    const bool map = isMapContainerKind(storage.kind());
                    const std::size_t multiplier = map ? 2U : 1U;
                    if (storage.size() > remaining / multiplier || !charge(storage.size() * multiplier, current.depth))
                    {
                        return std::unexpected(failure(VmInvocationErrorKind::ResourceLimitExceeded));
                    }
                    output.containerStorage() = std::allocate_shared<VmContainerStorage>(
                        std::pmr::polymorphic_allocator<VmContainerStorage>(target), storage.kind(), target);
                    prepareContainer(storage, *output.containerStorage());
                    childCount = isSetContainerKind(storage.kind()) || storage.packedMatrix() ? 0 : storage.size();
                    break;
                }
                case ValueType::Void:
                case ValueType::Bool:
                case ValueType::I8:
                case ValueType::I16:
                case ValueType::I32:
                case ValueType::I64:
                case ValueType::U8:
                case ValueType::U16:
                case ValueType::U32:
                case ValueType::U64:
                case ValueType::F32:
                case ValueType::F64:
                case ValueType::Char:
                    break;
                default:
                    return std::unexpected(failure(VmInvocationErrorKind::UnsupportedType));
                }
            }
            if (childCount != 0)
            {
                SnapshotCursor cursor{&input,
                                      &output,
                                      static_cast<std::uint32_t>(childCount),
                                      static_cast<std::uint32_t>(current.depth),
                                      {},
                                      {}};
                if (input.type == ValueType::Container)
                {
                    cursor.sourceWalker = VmContainerWalker<true>(*input.containerStorage());
                    const auto kind = input.containerStorage()->kind();
                    if (!isMapContainerKind(kind) || kind == ContainerKind::FlatMap ||
                        kind == ContainerKind::FlatMultimap)
                    {
                        cursor.targetWalker = VmContainerWalker<false>(*output.containerStorage());
                    }
                }
                if (const auto child = nextUnpreparedChild(cursor))
                {
                    current = *child;
                    if (cursor.remaining != 0)
                    {
                        pending.push_back(cursor);
                    }
                    continue;
                }
            }
            for (;;)
            {
                if (pending.empty())
                {
                    return result;
                }
                auto& cursor = pending.back();
                const auto child = nextUnpreparedChild(cursor);
                if (cursor.remaining == 0)
                {
                    pending.pop_back();
                }
                if (child)
                {
                    current = *child;
                    break;
                }
            }
        }
    }
    catch (const runtime::OperationFailure& cause)
    {
        return std::unexpected(failure(vmOperationFailureKind(cause.kind)));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(failure(VmInvocationErrorKind::OutOfMemory));
    }
    catch (const std::invalid_argument&)
    {
        return std::unexpected(failure(VmInvocationErrorKind::InvalidArgument));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(failure(VmInvocationErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(failure(VmInvocationErrorKind::InternalFailure));
    }
}
}
