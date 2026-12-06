#include "Compiler/HostProjectBindings.h"
#include "Runtime/OperationFailure.h"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace litrity
{
std::expected<HostProjectBindings, interop::HostDescriptorError>
readHostProjectBindings(std::span<const std::span<const std::byte>> files,
                        interop::HostDescriptorLimits limits) noexcept
{
    using Error = interop::HostDescriptorError;
    if (limits.signature.memoryResource == nullptr)
    {
        return std::unexpected(Error::Malformed);
    }
    // Every valid descriptor has a 32-byte header. Bound the index and the
    // complete input before reserving even the descriptor-owner vector.
    if (files.size() > limits.maximumBytes / 32 || files.size() > std::numeric_limits<std::uint32_t>::max())
    {
        return std::unexpected(Error::ResourceLimit);
    }
    auto remainingBytes = limits.maximumBytes;
    for (const auto bytes : files)
    {
        if (bytes.size() < 32)
        {
            return std::unexpected(Error::Malformed);
        }
        if (bytes.size() > remainingBytes)
        {
            return std::unexpected(Error::ResourceLimit);
        }
        remainingBytes -= bytes.size();
    }
    try
    {
        HostProjectBindings bindings(limits.signature.memoryResource);
        const auto maxFunctions = limits.maximumFunctions;
        const auto maxObjects = limits.maximumObjectTypes;
        bindings.descriptors.reserve(files.size());
        for (const auto bytes : files)
        {
            auto descriptor = interop::readHostDescriptor(bytes, limits);
            if (!descriptor)
            {
                return std::unexpected(descriptor.error());
            }
            limits.maximumFunctions -= static_cast<std::uint32_t>(descriptor->functions.size());
            const auto objects = static_cast<std::uint32_t>(descriptor->objectTypes.size());
            limits.maximumObjectTypes -= objects;
            limits.maximumTotalTypes -= objects;
            for (const auto& function : descriptor->functions)
            {
                limits.maximumTotalTypes -= static_cast<std::uint32_t>(function.signature.types.size());
            }
            bindings.descriptors.push_back(std::move(*descriptor));
        }
        bindings.functions.reserve(maxFunctions - limits.maximumFunctions);
        bindings.objectTypes.reserve(maxObjects - limits.maximumObjectTypes);
        for (std::size_t i = 0; i < bindings.descriptors.size(); ++i)
        {
            const auto& descriptor = bindings.descriptors[i];
            const auto id = static_cast<std::uint32_t>(i);
            for (std::size_t j = 0; j < descriptor.functions.size(); ++j)
            {
                bindings.functions.push_back({id, static_cast<std::uint32_t>(j)});
            }
            for (std::size_t j = 0; j < descriptor.objectTypes.size(); ++j)
            {
                bindings.objectTypes.push_back({id, static_cast<std::uint32_t>(j)});
            }
        }
        if (files.size() > 1)
        {
            const auto signature = [&](HostFunctionLocation item) -> std::string_view
            {
                return bindings.function(item).signature.text;
            };
            const auto identity = [&](HostObjectTypeLocation item)
            {
                const auto& object = bindings.objectType(item);
                return std::pair{std::string_view(object.module), std::string_view(object.name)};
            };
            std::ranges::sort(bindings.functions, {}, signature);
            std::ranges::sort(bindings.objectTypes, {}, identity);
            const auto call = [&](HostFunctionLocation item)
            {
                return interop::hostCallKey(signature(item));
            };
            if (std::ranges::adjacent_find(bindings.functions, {}, call) != bindings.functions.end() ||
                std::ranges::adjacent_find(bindings.objectTypes, {}, identity) != bindings.objectTypes.end())
            {
                return std::unexpected(Error::DuplicateBinding);
            }
        }
        return bindings;
    }
    catch (const runtime::OperationFailure& failure)
    {
        using Kind = runtime::OperationFailureKind;
        if (failure.kind == Kind::ResourceLimit)
        {
            return std::unexpected(Error::ResourceLimit);
        }
        return std::unexpected(failure.kind == Kind::OutOfMemory ? Error::OutOfMemory : Error::InternalFailure);
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(Error::OutOfMemory);
    }
    catch (const std::length_error&)
    {
        return std::unexpected(Error::ResourceLimit);
    }
    catch (...)
    {
        return std::unexpected(Error::InternalFailure);
    }
}
}
