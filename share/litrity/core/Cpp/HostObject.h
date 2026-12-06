#pragma once

#include "Cpp/HostObjectValue.h"

namespace litrity::cpp_runtime
{

// Cold resolved context-local identity. The domain and registration owner outlive
// every slot; generated types fix the descriptor's ownership and executor.
struct HostObjectBinding
{
    HostObjectDomain& domain;
    std::uint32_t type = 0;
    runtime::HostObjectAccess access{};

    [[nodiscard]] bool valid() const noexcept
    {
        return type != 0;
    }
};

template <typename T, bool ReadOnly> class HostObjectArgument;
template <typename T> class HostObjectOutput;
template <typename T, typename Borrow, bool ReadOnly> class HostObjectReference;

// Each emitted declaration has its own private Nominal tag, even across modules
// with the same local type index. No host layout or source-level generics escape.
template <typename Nominal, interop::HostObjectKind Kind, interop::HostExecutor Executor> class HostObject
{
public:
    static_assert(Kind == interop::HostObjectKind::Unique || Kind == interop::HostObjectKind::Immutable);
    static constexpr bool kImmutable = Kind == interop::HostObjectKind::Immutable;
    static constexpr bool kContainsHostObjects = true;

    HostObject() noexcept = default;
    HostObject(const HostObject&) = delete;
    HostObject& operator=(const HostObject&) = delete;
    HostObject(HostObject&&) noexcept = default;
    HostObject& operator=(HostObject&&) noexcept = default;

    [[nodiscard]] bool belongsTo(const HostObjectDomain& domain) const noexcept
    {
        return value_.belongsTo(domain);
    }

    [[nodiscard]] const void* storageIdentity() const noexcept
    {
        return value_.storageIdentity();
    }

    [[nodiscard]] std::size_t referenceCount() const noexcept
    {
        return value_.referenceCount();
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> checkReplacement(bool finalStorage = false) const noexcept
    {
        return value_.checkReplacement(finalStorage);
    }

    // These are compiler-internal register/aggregate operations, not the public
    // carrier clone contract. Verified ownership analysis controls their use.
    [[nodiscard]] std::expected<void, DiagnosticCode> copyFrom(const HostObject& source) noexcept
    {
        if (this == &source)
        {
            return value_.valid() ? std::expected<void, DiagnosticCode>{}
                                  : std::unexpected(DiagnosticCode::InternalFailure);
        }
        auto shared = source.value_.shareStorage();
        if (!shared)
        {
            return std::unexpected(shared.error());
        }
        value_ = std::move(*shared);
        return value_.valid() ? std::expected<void, DiagnosticCode>{}
                              : std::unexpected(DiagnosticCode::InternalFailure);
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> moveFrom(HostObject& source) noexcept
    {
        if (!source.value_.valid())
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        value_ = std::move(source.value_);
        return value_.valid() ? std::expected<void, DiagnosticCode>{}
                              : std::unexpected(DiagnosticCode::InternalFailure);
    }

    [[nodiscard]] std::expected<void, DiagnosticCode> prepareWorker(HostObjectTransfers& transfers) noexcept
    {
        return transfers.prepare(value_);
    }

private:
    template <typename, bool> friend class HostObjectArgument;
    template <typename> friend class HostObjectOutput;
    template <typename, typename, bool> friend class HostObjectReference;
    template <typename, typename> friend class HostObjectConstruction;
    HostObjectValue value_;

    [[nodiscard]] static std::expected<HostObject, DiagnosticCode>
    adopt(HostObjectBinding binding, runtime::HostObjectDescriptor descriptor) noexcept
    {
        if (!binding.valid())
        {
            return std::unexpected(DiagnosticCode::InternalFailure);
        }
        auto adopted = HostObjectValue::adopt(binding.domain, binding.type, {Kind, Executor}, descriptor);
        if (!adopted)
        {
            return std::unexpected(adopted.error());
        }
        HostObject result;
        result.value_ = std::move(*adopted);
        return result;
    }
};

}
