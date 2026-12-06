#include "Runtime/UnicodeComponents.h"
#include "Runtime/UnicodeCore.h"
#include "Runtime/FloatingEnvironment.h"

#include "Runtime/OperationFailure.h"

#include <new>
#include <stdexcept>

namespace litrity::unicode
{
namespace
{
struct Transfer
{
    std::pmr::memory_resource* resource;
    ComponentResult* result;
    bool failed = false;
    bool internalFailure = false;
    bool wrote = false;
    bool resourceLimited = false;

    void fail(runtime::OperationFailureKind kind) noexcept
    {
        failed = true;
        switch (kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            break;
        case runtime::OperationFailureKind::ResourceLimit:
            resourceLimited = true;
            break;
        default:
            internalFailure = true;
            break;
        }
    }

    static void* allocate(void* raw, std::size_t bytes, std::size_t alignment) noexcept
    {
        auto& state = *static_cast<Transfer*>(raw);
        if (state.failed)
        {
            return nullptr;
        }
        try
        {
            return state.resource->allocate(bytes, alignment);
        }
        catch (const runtime::OperationFailure& cause)
        {
            state.fail(cause.kind);
        }
        catch (const std::length_error&)
        {
            state.fail(runtime::OperationFailureKind::ResourceLimit);
        }
        catch (const std::bad_alloc&)
        {
            state.failed = true;
        }
        catch (...)
        {
            state.failed = true;
            state.internalFailure = true;
        }
        return nullptr;
    }

    static void deallocate(void* raw, void* pointer, std::size_t bytes, std::size_t alignment) noexcept
    {
        auto& state = *static_cast<Transfer*>(raw);
        try
        {
            state.resource->deallocate(pointer, bytes, alignment);
        }
        catch (...)
        {
            state.failed = true;
            state.internalFailure = true;
        }
    }

    static bool write(void* raw, const char* bytes, std::size_t size) noexcept
    {
        auto& state = *static_cast<Transfer*>(raw);
        if (state.failed)
        {
            return false;
        }
        if (state.wrote || (!bytes && size != 0))
        {
            state.failed = true;
            state.internalFailure = true;
            return false;
        }
        state.wrote = true;
        try
        {
            state.result->text.assign(bytes ? bytes : "", size);
            return true;
        }
        catch (const runtime::OperationFailure& cause)
        {
            state.fail(cause.kind);
        }
        catch (const std::length_error&)
        {
            state.fail(runtime::OperationFailureKind::ResourceLimit);
        }
        catch (const std::bad_alloc&)
        {
            state.failed = true;
        }
        catch (...)
        {
            state.failed = true;
            state.internalFailure = true;
        }
        return false;
    }
};
}

Components::Components(std::pmr::memory_resource* resource) noexcept
    : resource_(resource ? resource : std::pmr::null_memory_resource())
{
}

bool Components::isLoaded(component::Kind kind) const noexcept
{
    const auto index = static_cast<std::size_t>(kind);
    return index < loaded_.size() && loaded_[index] != nullptr;
}

std::expected<const component::Api*, ComponentError> Components::load(component::Kind kind)
{
    const auto index = static_cast<std::size_t>(kind);
    if (index >= loaded_.size())
    {
        return std::unexpected(ComponentError::InvalidInput);
    }
    auto& item = loaded_[index];
    if (item)
    {
        return item;
    }
    const component::Api* api = nullptr;
    switch (kind)
    {
    case component::Kind::Casing:
        api = component::casingApi();
        break;
    case component::Kind::Normalization:
        api = component::normalizationApi();
        break;
    case component::Kind::Grapheme:
        api = component::graphemeApi();
        break;
    default:
        return std::unexpected(ComponentError::InvalidInput);
    }
    // These descriptors belong to linked static engines. Reading their immutable
    // metadata crosses no foreign callback or floating-environment boundary.
    if (!api || api->size != sizeof(component::Api) || api->abiVersion != component::kAbiVersion ||
        api->unicodeVersion != component::kUnicodeVersion || api->kind != kind || !api->invoke)
    {
        poisoned_ = true;
        return std::unexpected(ComponentError::VersionMismatch);
    }
    item = api;
    return api;
}

std::expected<ComponentResult, ComponentError> Components::invoke(component::Operation operation,
                                                                  std::string_view input,
                                                                  std::uint64_t argument,
                                                                  std::uint64_t count,
                                                                  std::string_view pattern) noexcept
{
    if (active_ || poisoned_)
    {
        poisoned_ = true;
        return std::unexpected(ComponentError::InternalFailure);
    }
    const auto kind = component::kindFor(operation);
    if (kind == component::Kind::Count)
    {
        return std::unexpected(ComponentError::InvalidInput);
    }
    const runtime::ScopedFloatingEnvironment floating;
    if (!floating.valid())
    {
        return std::unexpected(ComponentError::InternalFailure);
    }
    active_ = true;

    struct Reset
    {
        bool& active;

        ~Reset()
        {
            active = false;
        }
    } reset{active_};

    try
    {
        const auto api = load(kind);
        if (!api)
        {
            return std::unexpected(api.error());
        }
        ComponentResult result(resource_);
        Transfer state{resource_, &result};
        const component::Host host{&state, Transfer::allocate, Transfer::deallocate, Transfer::write};
        const component::Request request{
            operation, input.data(), input.size(), argument, count, pattern.data(), pattern.size()};
        component::Scalars scalars;
        const auto status = (*api)->invoke(&request, &host, &scalars);
        result.scalar = scalars.first;
        result.secondary = scalars.second;
        if (state.internalFailure || poisoned_ || status == component::Status::InternalFailure)
        {
            poisoned_ = true;
            return std::unexpected(ComponentError::InternalFailure);
        }
        if (state.failed)
        {
            return std::unexpected(state.resourceLimited ? ComponentError::InputTooLarge : ComponentError::OutOfMemory);
        }
        switch (status)
        {
        case component::Status::OutOfMemory:
            return std::unexpected(ComponentError::OutOfMemory);
        case component::Status::InputTooLarge:
            return std::unexpected(ComponentError::InputTooLarge);
        case component::Status::InvalidInput:
            return std::unexpected(ComponentError::InvalidInput);
        case component::Status::Bounds:
            return std::unexpected(ComponentError::Bounds);
        case component::Status::Overflow:
            return std::unexpected(ComponentError::Overflow);
        case component::Status::Ok:
            break;
        default:
            poisoned_ = true;
            return std::unexpected(ComponentError::InternalFailure);
        }
        const bool producesText =
            operation == component::Operation::Upper || operation == component::Operation::Lower ||
            operation == component::Operation::NormalizeNfc || operation == component::Operation::NormalizeNfd;
        if (state.wrote != producesText || !unicode::isValidUtf8(result.text) ||
            (kind == component::Kind::Normalization && !producesText && result.scalar > 1) ||
            (operation == component::Operation::NextGraphemeBoundary &&
             (result.scalar > input.size() || result.scalar < argument ||
              (result.scalar == argument && argument != input.size()))))
        {
            poisoned_ = true;
            return std::unexpected(ComponentError::InternalFailure);
        }
        const bool range = operation == component::Operation::GraphemeRange;
        const bool find =
            operation == component::Operation::GraphemeFindFirst || operation == component::Operation::GraphemeFindLast;
        if ((kind == component::Kind::Grapheme && result.scalar > input.size()) ||
            (range && result.secondary > input.size() - result.scalar) || (find && result.secondary > 1) ||
            (!range && !find && result.secondary != 0))
        {
            poisoned_ = true;
            return std::unexpected(ComponentError::InternalFailure);
        }
        return result;
    }
    catch (const runtime::OperationFailure& cause)
    {
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            return std::unexpected(ComponentError::OutOfMemory);
        case runtime::OperationFailureKind::ResourceLimit:
            return std::unexpected(ComponentError::InputTooLarge);
        default:
            poisoned_ = true;
            return std::unexpected(ComponentError::InternalFailure);
        }
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(ComponentError::OutOfMemory);
    }
    catch (const std::length_error&)
    {
        return std::unexpected(ComponentError::InputTooLarge);
    }
    catch (...)
    {
        poisoned_ = true;
        return std::unexpected(ComponentError::InternalFailure);
    }
}
}
