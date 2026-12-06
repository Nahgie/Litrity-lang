#include "VM/Value.h"
#include "VM/ContainerStorage.h"
#include "Runtime/MapIndexTypes.h"

#include <cstdint>
#include <array>

namespace litrity::detail
{
using namespace runtime::detail;

namespace
{
[[nodiscard]] VmValue copyValueHeader(const VmValue& source)
{
    return {.type = source.type,
            .initialized = source.initialized,
            .referenceGlobal = source.referenceGlobal,
            .enumType = source.enumType,
            .structType = source.structType,
            .arrayType = source.arrayType,
            .containerType = source.containerType,
            .referenceType = source.referenceType,
            .scalar = source.scalar,
            .referenceFrame = source.referenceFrame,
            .referenceStorage = source.referenceStorage,
            .managed = VmManagedPayload(source.managed.resource())};
}
}

void VmManagedPayload::moveOwnedFrom(VmManagedPayload& other) noexcept
{
    // The source can be a descendant of the destination. Adopt it before
    // destroying the parent that contains the source object. Keep this managed
    // fallback outside the scalar move path so ordinary returns stay inline.
    VmManagedPayload prepared(std::move(other));
    clear();
    swap(prepared);
}

void VmManagedPayload::copyFields(const Fields& source)
{
    struct Frame
    {
        const Fields* source;
        Fields* destination;
        std::size_t next;
    };

    // Ordinary shallow aggregates need no traversal allocation. Deeper copies
    // grow scratch by depth, independently of the number of sibling fields.
    constexpr std::size_t kInlineDepth = 16;
    std::array<Frame, kInlineDepth> local;
    runtime::ResourceVector<Frame> overflow{runtime::ResourceAllocator<Frame>(source.get_allocator().resource())};
    std::size_t depth = 0;
    const auto push = [&](const Fields& from, Fields& to)
    {
        // A private accessor can replace a Fields vector with a different
        // allocator. Preserve that allocator independently of payload metadata.
        to = Fields(from.get_allocator());
        to.reserve(from.size());
        if (depth < kInlineDepth)
        {
            local[depth] = {&from, &to, 0};
        }
        else
        {
            overflow.push_back({&from, &to, 0});
        }
        ++depth;
    };

    // Keep the partial tree in a complete owner. Constructor failure must use
    // the allocation-free iterative cleanup rather than variant member unwind.
    VmManagedPayload prepared(resource_);
    push(source, prepared.fields());
    while (depth != 0)
    {
        auto& frame = depth <= kInlineDepth ? local[depth - 1] : overflow.back();
        if (frame.next == frame.source->size())
        {
            if (depth > kInlineDepth)
            {
                overflow.pop_back();
            }
            --depth;
            continue;
        }
        const auto& from = (*frame.source)[frame.next++];
        frame.destination->push_back(copyValueHeader(from));
        auto& to = frame.destination->back();
        if (const auto* fields = from.managed.findFields())
        {
            push(*fields, to.fields());
        }
        else
        {
            to.managed = from.managed;
        }
    }
    swap(prepared);
}

VmValue* VmContainerStorage::nextOwnedValue() noexcept
{
    // Keep empty matrices out of the batch visitor. Inspect the cells because
    // retiring the last child leaves the matrix dimensions intact.
    using MatrixStorage = VmContainerAlternative<ContainerKind::Matrix, VmCells>;
    const auto* matrix = std::get_if<MatrixStorage>(&data_);
    if (matrix && matrix->cells.empty())
    {
        return nullptr;
    }
    return nextOwnedContainerValue();
}

void VmManagedPayload::clearOwned() noexcept
{
    // The pending parents remain in their original, stable storage. Dead values
    // temporarily use the scalar pointer alternative as an intrusive parent link;
    // no live scalar or shared alias is modified and teardown never allocates.
    VmValue root{.managed = std::move(*this)};
    storage_.emplace<std::monostate>();
    root.scalar.setReferenceOwner(nullptr);
    auto* current = &root;
    while (true)
    {
        auto& payload = current->managed;
        VmValue* child = nullptr;
        if (auto* fields = payload.findFields(); fields && !fields->empty())
        {
            child = &fields->back();
        }
        else if (auto* array = payload.findArray(); array && *array && array->use_count() == 1)
        {
            auto& values = (*array)->values;
            // Empty payloads own no descendants and invoke no callbacks. Retire
            // these dead leaves in reverse order without a parent-link round trip.
            while (!values.empty() && values.back().managed.empty())
            {
                values.pop_back();
            }
            if (!values.empty())
            {
                child = &values.back();
            }
        }
        else if (auto* container = payload.findContainer(); container && *container && container->use_count() == 1)
        {
            child = (*container)->nextOwnedValue();
        }
        else if (auto* path = std::get_if<MapOwnerPath>(&payload.storage_);
                 path && *path && path->use_count() == 1 && !(*path)->root.managed.empty())
        {
            child = &(*path)->root;
        }
        if (child)
        {
            child->scalar.setReferenceOwner(current);
            current = child;
            continue;
        }

        auto* parent = static_cast<VmValue*>(current->scalar.referenceOwner());
        payload.storage_.emplace<std::monostate>();
        if (!parent)
        {
            break;
        }
        auto& owner = parent->managed;
        if (auto* fields = owner.findFields())
        {
            fields->pop_back();
        }
        else if (auto* array = owner.findArray())
        {
            (*array)->values.pop_back();
        }
        // The container retires the now-empty endpoint on the next visit.
        // A locator keeps its now-empty root until the locator itself dies.
        current = parent;
    }
}

std::uint64_t stringMapKeyHash(std::string_view text) noexcept
{
    auto hash = appendMapHashByte(kMapHashOffset, static_cast<std::uint8_t>(ValueType::String));
    hash = appendMapHashLittleEndian<4>(hash, kInvalidIrEnumId);
    for (const std::uint8_t byte : text)
    {
        hash = appendMapHashByte(hash, byte);
    }
    return finalizeMapHash(hash);
}

std::optional<std::uint64_t> canonicalMapKeyHash(const VmValue& key) noexcept
{
    std::uint64_t hash = appendMapHashByte(kMapHashOffset, static_cast<std::uint8_t>(key.type));
    hash = appendMapHashLittleEndian<4>(hash, key.enumType);
    if (isIntegerType(key.type))
    {
        std::uint64_t bits = isSignedIntegerType(key.type) ? static_cast<std::uint64_t>(key.scalar.signedInteger())
                                                           : key.scalar.unsignedInteger();
        const std::uint32_t bitWidth = integerBitWidth(key.type);
        if (bitWidth == 0 || bitWidth > 64)
        {
            return std::nullopt;
        }
        if (bitWidth < 64)
        {
            bits &= (std::uint64_t{1} << bitWidth) - 1U;
        }
        hash = appendMapHashLittleEndian<8>(hash, bits);
    }
    else if (key.type == ValueType::Char)
    {
        hash = appendMapHashLittleEndian<4>(hash, key.scalar.character());
    }
    else if (key.type == ValueType::String && key.stringValue() != nullptr)
    {
        return stringMapKeyHash(*key.stringValue());
    }
    else
    {
        return std::nullopt;
    }
    return finalizeMapHash(hash);
}
}
