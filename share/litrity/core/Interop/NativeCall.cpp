#include "Interop/NativeCall.h"
#include "Interop/NativeCallFailure.h"
#include "Interop/NativeTextStorage.h"
#include "Interop/NativeReferenceStorage.h"
#include "Interop/NativePointer.h"
#include <algorithm>
#include <optional>
#include <utility>

namespace litrity::interop
{
using detail::contain;
using detail::error;

namespace
{
class CallerAdmission
{
public:
    explicit CallerAdmission(std::atomic<bool>& active, bool required) noexcept
        : active_(required ? &active : nullptr)
        , admitted_(!required || !active.exchange(true, std::memory_order_acquire))
    {
    }

    ~CallerAdmission()
    {
        if (active_ && admitted_)
        {
            active_->store(false, std::memory_order_release);
        }
    }

    [[nodiscard]] bool admitted() const noexcept
    {
        return admitted_;
    }

private:
    std::atomic<bool>* active_;
    bool admitted_;
};
}

NativeCall::~NativeCall()
{
    release();
}

NativeCall::NativeCall(NativeCall&& other) noexcept
    : function_(std::exchange(other.function_, nullptr))
    , hostEntry_(std::exchange(other.hostEntry_, nullptr))
    , hostRelease_(std::exchange(other.hostRelease_, nullptr))
    , result_(other.result_)
    , referenceKinds_(std::move(other.referenceKinds_))
    , poisoned_(other.poisoned_.load(std::memory_order_relaxed))
    , binding_(std::move(other.binding_))
{
}

NativeCall& NativeCall::operator=(NativeCall&& other) noexcept
{
    if (this != &other)
    {
        release();
        function_ = std::exchange(other.function_, nullptr);
        hostEntry_ = std::exchange(other.hostEntry_, nullptr);
        hostRelease_ = std::exchange(other.hostRelease_, nullptr);
        result_ = other.result_;
        referenceKinds_ = std::move(other.referenceKinds_);
        poisoned_.store(other.poisoned_.load(std::memory_order_relaxed), std::memory_order_relaxed);
        binding_ = std::move(other.binding_);
    }
    return *this;
}

void NativeCall::release() noexcept
{
    auto* state = std::exchange(function_, nullptr);
    auto releaseHost = std::exchange(hostRelease_, nullptr);
    hostEntry_ = nullptr;
    if (releaseHost)
    {
        runtime::ScopedFloatingEnvironment scope;
        runtime::ScopedHostFloatingEnvironment host(scope);
        releaseHost(state);
    }
    function_ = nullptr;
}

NativeScalarKind NativeCall::referenceKind(std::size_t sourceArgument) const noexcept
{
    return sourceArgument < referenceKinds_.size() ? referenceKinds_[sourceArgument] : NativeScalarKind::Invalid;
}

void NativeCall::prepareReferenceKinds()
{
    if (!std::ranges::any_of(binding_.parameters, nativeBorrowedType))
    {
        return;
    }
    referenceKinds_ = runtime::ResourceVector<NativeScalarKind>(
        runtime::ResourceAllocator<NativeScalarKind>(binding_.parameters.get_allocator().resource()));
    referenceKinds_.resize(binding_.parameters.size(), NativeScalarKind::Invalid);
    for (std::size_t index = 0; index < binding_.parameters.size(); ++index)
    {
        if (nativeBorrowedType(binding_.parameters[index]))
        {
            referenceKinds_[index] = nativeScalarKind(nativeReferenceElementSpelling(binding_.nativeParameters[index]));
        }
    }
}

std::expected<void, NativeCallError> NativeCall::invoke(std::span<const std::uint64_t> arguments,
                                                        std::uint64_t* result,
                                                        const runtime::ScopedFloatingEnvironment& execution,
                                                        const NativeTextResultSink* text) noexcept
{
    if (poisoned_.load(std::memory_order_relaxed))
    {
        return std::unexpected(error(NativeCallErrorKind::Poisoned));
    }
    if (!hostEntry_ || arguments.size() != binding_.parameters.size() + binding_.lengths.size() ||
        (result_ == NativeValueType::Void ? result != nullptr : result == nullptr) ||
        (nativeReturnedTextType(result_)) != (text != nullptr) || (text && !text->copy))
    {
        return std::unexpected(error(NativeCallErrorKind::InvalidArgument));
    }
    std::size_t source = 0;
    std::size_t length = 0;
    for (std::size_t i = 0; i < arguments.size(); ++i)
    {
        if (length < binding_.lengths.size() && binding_.lengths[length].position == i)
        {
            if (arguments[i] > nativeLengthMaximum(binding_.lengths[length++].type))
            {
                return std::unexpected(error(NativeCallErrorKind::InvalidArgument));
            }
            continue;
        }
        const auto type = binding_.parameters[source++];
        if (nativeBorrowedType(type) && arguments[i] == 0)
        {
            return std::unexpected(error(NativeCallErrorKind::InvalidArgument));
        }
        switch (type)
        {
        case NativeValueType::Bool:
            if (arguments[i] > 1)
            {
                return std::unexpected(error(NativeCallErrorKind::InvalidArgument));
            }
            break;
        case NativeValueType::Utf8CString:
        case NativeValueType::Utf8Text:
        case NativeValueType::Utf16CString:
        case NativeValueType::Utf16Text:
        case NativeValueType::WideCString:
        case NativeValueType::WideText:
            if (arguments[i] == 0)
            {
                return std::unexpected(error(NativeCallErrorKind::InvalidArgument));
            }
            break;
        default:
            break;
        }
    }
    const bool caller = binding_.threading == NativeThreading::Caller;
    CallerAdmission admission(active_, caller);
    if (!admission.admitted())
    {
        return std::unexpected(error(NativeCallErrorKind::InvalidArgument));
    }
    if (caller && poisoned_.load(std::memory_order_relaxed))
    {
        return std::unexpected(error(NativeCallErrorKind::Poisoned));
    }
    runtime::ScopedHostFloatingEnvironment host(execution);
    if (!host.valid())
    {
        return std::unexpected(error(NativeCallErrorKind::FloatingEnvironmentFailure));
    }
    std::uint64_t output = 0;
    if (text)
    {
        // The synchronous invocation borrows the immutable sink descriptor;
        // its state owns the staged string until success or failure cleanup.
        output = encodeNativePointer(text);
    }
    NativeHostFrame frame{arguments, result ? &output : nullptr};
    const auto status = hostEntry_(function_, frame);
    if (status != 0)
    {
        if (status == 8 && frame.failureKind != NativeCallErrorKind::HostFailure)
        {
            switch (frame.failureKind)
            {
            case NativeCallErrorKind::OutOfMemory:
            case NativeCallErrorKind::ResourceLimit:
                return std::unexpected(error(frame.failureKind));
            default:
                poisoned_ = true;
                return std::unexpected(error(NativeCallErrorKind::InternalFailure));
            }
        }
        if (status > 0 && status < 9)
        {
            return std::unexpected(NativeCallError{NativeCallErrorKind::HostFailure, {}, status});
        }
        poisoned_ = true;
        return std::unexpected(
            error(status == 9 ? NativeCallErrorKind::ForeignException : NativeCallErrorKind::InternalFailure));
    }
    if (result)
    {
        *result = output;
    }
    return {};
}

std::expected<NativeCall, NativeCallError>
NativeCall::connect(const NativeBinding& binding, HostEntry entry, void* state, HostRelease release) noexcept
{
    return contain<NativeCall>(
        [&]() -> std::expected<NativeCall, NativeCallError>
        {
            if (!entry)
            {
                return std::unexpected(error(NativeCallErrorKind::InvalidArgument));
            }
            const auto valid = validateNativeBinding(binding);
            if (!valid)
            {
                auto kind = NativeCallErrorKind::InvalidArgument;
                if (valid.error().kind == NativeBindingErrorKind::OutOfMemory)
                {
                    kind = NativeCallErrorKind::OutOfMemory;
                }
                else if (valid.error().kind == NativeBindingErrorKind::ResourceLimit)
                {
                    kind = NativeCallErrorKind::ResourceLimit;
                }
                else if (valid.error().kind == NativeBindingErrorKind::InternalFailure)
                {
                    kind = NativeCallErrorKind::InternalFailure;
                }
                return std::unexpected(error(kind));
            }
            if (nativeReturnedTextType(binding.result) && nativeTextConverted(binding.result) &&
                !nativeUtf16Available(false))
            {
                return std::unexpected(error(NativeCallErrorKind::PlatformUnavailable));
            }
            for (std::size_t index = 0; index < binding.parameters.size(); ++index)
            {
                const auto type = binding.parameters[index];
                if (nativeTextConverted(type) && !nativeUtf16Available(nativeTextWide(type)))
                {
                    return std::unexpected(error(NativeCallErrorKind::PlatformUnavailable));
                }
                if (nativeBorrowedType(type) && !nativeReferenceAvailable(type, binding.nativeParameters[index]))
                {
                    return std::unexpected(error(NativeCallErrorKind::PlatformUnavailable));
                }
            }
            NativeCall call;
            // Complete all potentially failing copies before taking state ownership.
            call.binding_ = binding;
            call.prepareReferenceKinds();
            call.result_ = binding.result;
            call.function_ = state;
            call.hostEntry_ = entry;
            call.hostRelease_ = release;
            return call;
        });
}

} // namespace litrity::interop
