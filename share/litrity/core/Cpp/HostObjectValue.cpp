#include "Cpp/HostObjectValue.h"

#include <memory>
#include <utility>

namespace litrity::cpp_runtime
{
namespace
{

[[nodiscard]] DiagnosticCode objectDiagnostic(runtime::HostObjectError error) noexcept
{
    switch (error)
    {
    case runtime::HostObjectError::OutOfMemory:
        return DiagnosticCode::OutOfMemory;
    case runtime::HostObjectError::ResourceLimit:
        return DiagnosticCode::ResourceLimitExceeded;
    case runtime::HostObjectError::InternalFailure:
        return DiagnosticCode::InternalFailure;
    default:
        return DiagnosticCode::ApiInvalidArgument;
    }
}

}

HostObjectDomain::~HostObjectDomain()
{
    static_cast<void>(finish());
}

std::expected<void, DiagnosticCode> HostObjectDomain::begin() noexcept
{
    if (view_ != &active_ || active_.table() || execution.poisoned() || !memory.valid())
    {
        return std::unexpected(DiagnosticCode::InternalFailure);
    }
    auto started = table.beginExecution();
    if (!started)
    {
        return std::unexpected(table.poisoned() ? DiagnosticCode::InternalFailure
                                                : DiagnosticCode::ApiInvalidLifecycle);
    }
    active_ = std::move(*started);
    return {};
}

bool HostObjectDomain::finish() noexcept
{
    if (view_ != &active_ || !active_.table())
    {
        return true;
    }
    runtime::FloatingEnvironment suspended;
    const auto* host = memory.activeHost();
    bool environment = !host || (suspended.capture() && host->restore());
    const bool finished = active_.finish().has_value();
    if (host && !suspended.restore())
    {
        environment = false;
    }
    if (!finished || !environment)
    {
        execution.poison();
        return false;
    }
    return true;
}

struct HostObjectValue::Storage
{
    Storage(HostObjectDomain& domain, runtime::HostObjectValue&& object) noexcept
        : domain(domain)
        , value(std::move(object))
    {
    }

    HostObjectDomain& domain;
    runtime::HostObjectValue value;
    std::size_t references = 1;
};

HostObjectValue::HostObjectValue(HostObjectValue&& other) noexcept
    : storage_(std::exchange(other.storage_, nullptr))
{
}

HostObjectValue& HostObjectValue::operator=(HostObjectValue&& other) noexcept
{
    if (this != &other)
    {
        static_cast<void>(reset());
        storage_ = std::exchange(other.storage_, nullptr);
    }
    return *this;
}

HostObjectValue::~HostObjectValue()
{
    static_cast<void>(reset());
}

std::expected<HostObjectValue, DiagnosticCode> HostObjectValue::adopt(HostObjectDomain& domain,
                                                                      std::uint32_t exactType,
                                                                      interop::HostObjectType contract,
                                                                      runtime::HostObjectDescriptor descriptor) noexcept
{
    auto& memory = domain.memory;
    auto& execution = domain.execution;
    auto& table = domain.table;
    if (!memory.valid() || execution.poisoned() || table.poisoned() ||
        (domain.view_ != &domain.active_ && !domain.view_->table()))
    {
        execution.poison();
        return std::unexpected(DiagnosticCode::InternalFailure);
    }
    if (exactType == 0 || descriptor.type != exactType || descriptor.release == nullptr ||
        !interop::validHostObjectType(contract) || contract.kind == interop::HostObjectKind::None ||
        descriptor.immutable != (contract.kind == interop::HostObjectKind::Immutable) ||
        descriptor.executor != contract.executor)
    {
        return std::unexpected(DiagnosticCode::ApiInvalidArgument);
    }
    if (descriptor.threadAffine)
    {
        if (!domain.onCreationThread())
        {
            return std::unexpected(DiagnosticCode::ApiInvalidLifecycle);
        }
        if (domain.affineOwners_ == std::numeric_limits<std::size_t>::max())
        {
            return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
        }
    }
    auto result = containAllocation(
        [&]() -> std::expected<HostObjectValue, DiagnosticCode>
        {
            auto* allocation = memory.allocate(sizeof(Storage), alignof(Storage));
            if (execution.poisoned())
            {
                memory.deallocate(allocation, sizeof(Storage), alignof(Storage));
                return std::unexpected(DiagnosticCode::InternalFailure);
            }
            runtime::FloatingEnvironment suspended;
            const auto* host = memory.activeHost();
            if (host && (!suspended.capture() || !host->restore()))
            {
                static_cast<void>(suspended.restore());
                memory.deallocate(allocation, sizeof(Storage), alignof(Storage));
                return std::unexpected(DiagnosticCode::InternalFailure);
            }
            auto value = domain.view_->table()
                             ? runtime::HostObjectValue::create(*domain.view_, descriptor, execution.poisonFlag())
                             : runtime::HostObjectValue::create(table, descriptor, execution.poisonFlag());
            if (host && !suspended.restore())
            {
                execution.poison();
            }
            if (!value)
            {
                memory.deallocate(allocation, sizeof(Storage), alignof(Storage));
                return std::unexpected(objectDiagnostic(value.error()));
            }
            HostObjectValue owner;
            owner.storage_ = std::construct_at(static_cast<Storage*>(allocation), domain, std::move(*value));
            if (descriptor.threadAffine)
            {
                ++domain.affineOwners_;
            }
            return owner;
        });
    if (table.poisoned() || !memory.valid() || (!result && result.error() == DiagnosticCode::InternalFailure))
    {
        execution.poison();
    }
    return result;
}

bool HostObjectValue::valid() const noexcept
{
    return storage_ && storage_->value && !storage_->domain.execution.poisoned() && storage_->domain.memory.valid() &&
           !storage_->value.table()->poisoned();
}

const void* HostObjectValue::storageIdentity() const noexcept
{
    return storage_;
}

std::size_t HostObjectValue::referenceCount() const noexcept
{
    return storage_ ? storage_->references : 0;
}

std::expected<void, DiagnosticCode> HostObjectValue::checkReplacement(bool finalStorage) const noexcept
{
    if (!valid())
    {
        return std::unexpected(DiagnosticCode::InternalFailure);
    }
    if (!finalStorage && storage_->references > 1)
    {
        return {};
    }
    const auto checked =
        storage_->value.checkRelease(storage_->domain.view_->table() ? storage_->domain.view_ : nullptr);
    if (!checked)
    {
        return std::unexpected(checked.error() == runtime::HostObjectError::WrongThread
                                   ? DiagnosticCode::ApiInvalidLifecycle
                                   : DiagnosticCode::InternalFailure);
    }
    return {};
}

bool HostObjectValue::belongsTo(const HostObjectDomain& domain) const noexcept
{
    return storage_ && &storage_->domain == &domain;
}

std::expected<HostObjectValue, DiagnosticCode> HostObjectValue::shareStorage() const noexcept
{
    if (!valid())
    {
        if (storage_)
        {
            storage_->domain.execution.poison();
        }
        return std::unexpected(DiagnosticCode::InternalFailure);
    }
    if (storage_->references == std::numeric_limits<std::size_t>::max())
    {
        return std::unexpected(DiagnosticCode::ResourceLimitExceeded);
    }
    ++storage_->references;
    HostObjectValue result;
    result.storage_ = storage_;
    return result;
}

std::expected<HostObjectBorrow, runtime::HostObjectError>
HostObjectValue::borrow(const runtime::HostObjectTable& table,
                        std::uint32_t exactType,
                        std::uint32_t permissions,
                        runtime::HostObjectAccess access) const noexcept
{
    using Error = runtime::HostObjectError;
    if (!storage_ || !storage_->value)
    {
        return std::unexpected(Error::InvalidState);
    }
    if (storage_->value.table() != &table)
    {
        return std::unexpected(Error::WrongContext);
    }
    auto pinned = shareStorage();
    if (!pinned)
    {
        return std::unexpected(pinned.error() == DiagnosticCode::ResourceLimitExceeded ? Error::ResourceLimit
                                                                                       : Error::InternalFailure);
    }
    const auto& active = *storage_->domain.view_;
    auto lease = storage_->value.borrow(exactType, permissions, active.table() ? &active : nullptr, access);
    if (!lease)
    {
        if (lease.error() == Error::InternalFailure)
        {
            storage_->domain.execution.poison();
        }
        return std::unexpected(lease.error());
    }
    return HostObjectBorrow(std::move(*pinned), std::move(*lease));
}

bool HostObjectValue::reset() noexcept
{
    auto* storage = std::exchange(storage_, nullptr);
    if (!storage)
    {
        return true;
    }
    if (--storage->references != 0)
    {
        return true;
    }
    auto& domain = storage->domain;
    auto& memory = domain.memory;
    auto& execution = domain.execution;
    const bool affine = storage->value.threadAffine();
    // The table preserves the environment at its entry. Generated cleanup may
    // instead be in canonical state, so install the active root's actual host
    // snapshot before the final provider release and restore our current state.
    runtime::FloatingEnvironment suspended;
    const auto* host = domain.view_->table() ? nullptr : memory.activeHost();
    bool environment = !host || (suspended.capture() && host->restore());
    const bool released = static_cast<bool>(storage->value.reset());
    if (affine)
    {
        --domain.affineOwners_;
    }
    if (host && !suspended.restore())
    {
        environment = false;
    }
    std::destroy_at(storage);
    memory.deallocate(storage, sizeof(Storage), alignof(Storage));
    if (!released || !environment || !memory.valid())
    {
        execution.poison();
        return false;
    }
    return true;
}

HostObjectBorrow::HostObjectBorrow(HostObjectValue&& value, runtime::HostObjectLease&& lease) noexcept
    : value_(std::move(value))
    , lease_(std::move(lease))
{
}

HostObjectBorrow::HostObjectBorrow(HostObjectBorrow&& other) noexcept
    : value_(std::move(other.value_))
    , lease_(std::move(other.lease_))
{
}

HostObjectBorrow& HostObjectBorrow::operator=(HostObjectBorrow&& other) noexcept
{
    if (this != &other)
    {
        // Replacing the pin first would defer release into lease assignment,
        // outside the generated cleanup's host-environment scope.
        lease_ = {};
        value_ = std::move(other.value_);
        lease_ = std::move(other.lease_);
    }
    return *this;
}

namespace
{
[[nodiscard]] DiagnosticCode transferDiagnostic(runtime::HostObjectError error) noexcept
{
    switch (error)
    {
    case runtime::HostObjectError::OutOfMemory:
        return DiagnosticCode::OutOfMemory;
    case runtime::HostObjectError::ResourceLimit:
        return DiagnosticCode::ResourceLimitExceeded;
    case runtime::HostObjectError::InternalFailure:
        return DiagnosticCode::InternalFailure;
    case runtime::HostObjectError::WrongContext:
    case runtime::HostObjectError::WrongType:
        return DiagnosticCode::RuntimeInvocationTypeMismatch;
    default:
        return DiagnosticCode::RuntimeHostCallFailure;
    }
}
}

std::expected<void, DiagnosticCode> HostObjectTransfers::reserve(std::size_t uniqueOwners) noexcept
{
    return containAllocation(
        [&]() -> std::expected<void, DiagnosticCode>
        {
            pending_.reserve(uniqueOwners == 0 ? 0 : uniqueOwners - 1);
            return {};
        });
}

std::expected<void, DiagnosticCode> HostObjectTransfers::prepare(HostObjectValue& captured) noexcept
{
    if (committed_ || !source_.view_->table() || !target_.view_->table() || !captured.valid())
    {
        return std::unexpected(DiagnosticCode::RuntimeHostCallFailure);
    }
    if (!captured.belongsTo(source_) || &source_.table != &target_.table)
    {
        return std::unexpected(DiagnosticCode::RuntimeInvocationTypeMismatch);
    }
    if (target_.execution.poisoned() || !target_.memory.valid())
    {
        return std::unexpected(DiagnosticCode::InternalFailure);
    }
    if (purpose_ == Purpose::CompletedResult && &source_ == &target_)
    {
        // Joined Blocking references already own leaves in the consumer's
        // object domain. Containers can still require independent rehoming.
        // Captures must retain their snapshot/reservation even in this domain.
        return {};
    }
    // A cold child's domain has not captured a physical worker environment.
    // Its allocator must still see this preparation caller's host snapshot.
    // Same-domain transfers retain their existing allocation-only FP boundary.
    const auto* host = &source_.memory != &target_.memory && target_.memory.activeHost() == nullptr
                           ? source_.memory.activeHost()
                           : nullptr;
    if (host == nullptr)
    {
        return prepareStorage(captured);
    }
    runtime::FloatingEnvironment suspended;
    if (!suspended.capture() || !host->restore())
    {
        static_cast<void>(suspended.restore());
        source_.execution.poison();
        target_.execution.poison();
        return std::unexpected(DiagnosticCode::InternalFailure);
    }
    const auto result = prepareStorage(captured);
    if (!suspended.restore())
    {
        source_.execution.poison();
        target_.execution.poison();
        return std::unexpected(DiagnosticCode::InternalFailure);
    }
    return result;
}

std::expected<void, DiagnosticCode> HostObjectTransfers::prepareStorage(HostObjectValue& captured) noexcept
{
    return containAllocation(
        [&]() -> std::expected<void, DiagnosticCode>
        {
            auto* allocation =
                target_.memory.allocate(sizeof(HostObjectValue::Storage), alignof(HostObjectValue::Storage));
            HostObjectValue target;
            target.storage_ = std::construct_at(
                static_cast<HostObjectValue::Storage*>(allocation), target_, runtime::HostObjectValue{});
            if (source_.execution.poisoned() || target_.execution.poisoned())
            {
                return std::unexpected(DiagnosticCode::InternalFailure);
            }
            auto& source = captured.storage_->value;
            // Moving a completed result changes its storage owner, not the
            // object's declared executor authority. Caller storage does not
            // grant Caller access to a Worker/Blocking object.
            const auto executor = purpose_ == Purpose::CompletedResult   ? source.hostObjectType().executor
                                  : purpose_ == Purpose::BlockingCapture ? interop::HostExecutor::Blocking
                                                                         : interop::HostExecutor::Worker;
            const runtime::HostObjectAccess destination{
                executor == interop::HostExecutor::Main ? interop::HostExecutor::Caller : executor, true};
            switch (source.hostObjectType().kind)
            {
            case interop::HostObjectKind::Immutable:
            {
                auto cloned = source.cloneForExecutor(destination, *target_.view_);
                if (!cloned)
                {
                    return std::unexpected(transferDiagnostic(cloned.error()));
                }
                target.storage_->value = std::move(*cloned);
                break;
            }
            case interop::HostObjectKind::Unique:
            {
                auto pinned = captured.shareStorage();
                if (!pinned)
                {
                    return std::unexpected(pinned.error());
                }
                auto reserved = source.prepareTransfer(destination, *target_.view_);
                if (!reserved)
                {
                    return std::unexpected(transferDiagnostic(reserved.error()));
                }
                if (first_.target == nullptr)
                {
                    first_ = {std::move(*pinned), target.storage_, std::move(*reserved)};
                }
                else
                {
                    pending_.emplace_back(std::move(*pinned), target.storage_, std::move(*reserved));
                }
                break;
            }
            default:
                return std::unexpected(DiagnosticCode::RuntimeInvocationTypeMismatch);
            }
            captured = std::move(target);
            return {};
        });
}

std::expected<void, DiagnosticCode> HostObjectTransfers::commit() noexcept
{
    if (committed_)
    {
        return std::unexpected(DiagnosticCode::InternalFailure);
    }
    const auto publish = [](Pending& pending) noexcept -> std::expected<void, DiagnosticCode>
    {
        auto owner = std::move(pending.transfer).commit();
        if (!owner)
        {
            return std::unexpected(transferDiagnostic(owner.error()));
        }
        pending.target->value = std::move(*owner);
        return {};
    };
    if (first_.target != nullptr)
    {
        const auto ready = publish(first_);
        if (!ready)
        {
            return ready;
        }
    }
    for (auto& pending : pending_)
    {
        const auto ready = publish(pending);
        if (!ready)
        {
            return ready;
        }
    }
    pending_.clear();
    first_ = {};
    committed_ = true;
    return {};
}

}
