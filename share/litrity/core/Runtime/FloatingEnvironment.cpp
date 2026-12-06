#include "Runtime/FloatingEnvironment.h"

#include <span>

namespace litrity::runtime
{

bool FloatingEnvironment::restoreIfChanged() const noexcept
{
    return isCurrent() || restore();
}

int FloatingEnvironment::restoreCaptured() const noexcept
{
    return std::fesetenv(&environment_);
}

bool FloatingEnvironment::installCanonical() noexcept
{
    return installCanonical(nullptr, nullptr);
}

FloatingEnvironment::EntryStatus FloatingEnvironment::captureAndInstallCanonical(bool* alreadyCanonical) noexcept
{
    if (!capture())
    {
        return EntryStatus::Failed;
    }
    if (installCanonical(this, alreadyCanonical))
    {
        return EntryStatus::Active;
    }
    return restore() ? EntryStatus::Failed : EntryStatus::RollbackFailed;
}

bool FloatingEnvironment::installCanonical(const FloatingEnvironment* justCaptured, bool* alreadyCanonical) noexcept
{
    struct CanonicalState
    {
        FloatingEnvironment environment;
        bool captured = false;
    };

    // The immutable snapshot belongs to this thread and contains only the
    // installed canonical state, never a caller's or callback's environment.
    // Reusing it removes a rounding-mode write at each subsequent boundary.
    // Caller capture/restoration remains independent on every invocation.
    thread_local CanonicalState canonical{};
    if (canonical.captured)
    {
        // Only the immediate capture can certify both controls and sticky flags.
        // A fresh capture remains available for the mandatory return to the host.
        const bool same = justCaptured != nullptr && justCaptured->matches(canonical.environment);
        if (alreadyCanonical != nullptr)
        {
            *alreadyCanonical = same;
        }
        return same || canonical.environment.restore();
    }
    // The default environment masks hardware exceptions and clears their
    // sticky flags. Litrity faults are checked language traps, not SIGFPE/SEH.
    if (alreadyCanonical != nullptr)
    {
        *alreadyCanonical = false;
    }
    if (std::fesetenv(FE_DFL_ENV) != 0 || std::fesetround(FE_TONEAREST) != 0)
    {
        return false;
    }
    canonical.captured = canonical.environment.capture();
    return canonical.captured;
}

ScopedFloatingEnvironment::ScopedFloatingEnvironment() noexcept
{
    switch (host_.captureAndInstallCanonical())
    {
    case FloatingEnvironment::EntryStatus::Active:
        state_ = State::Active;
        return;
    case FloatingEnvironment::EntryStatus::RollbackFailed:
        state_ = State::EntryRollbackFailed;
        return;
    case FloatingEnvironment::EntryStatus::Failed:
        return;
    }
}

ScopedFloatingEnvironment::~ScopedFloatingEnvironment()
{
    if (state_ == State::Active)
    {
        static_cast<void>(host_.restore());
    }
}

bool ScopedFloatingEnvironment::finish() noexcept
{
    if (state_ == State::Active)
    {
        state_ = host_.restore() ? State::Finished : State::FinishFailed;
    }
    return state_ == State::Finished;
}

bool ScopedFloatingEnvironment::installHost(const FloatingEnvironment& suspended) const noexcept
{
    // The active execution owns a captured host, and the caller has just captured suspended.
    if constexpr (std::has_unique_object_representations_v<std::fenv_t>)
    {
        // A byte that differed in the last pair may differ again. Only the full comparison
        // can prove equality. Each saved offset is bounded by this same object size.
        constinit thread_local std::size_t differentByte = 0;
        const auto hostBytes = std::as_bytes(std::span(&host_.environment_, 1));
        const auto suspendedBytes = std::as_bytes(std::span(&suspended.environment_, 1));
        if (hostBytes.data()[differentByte] == suspendedBytes.data()[differentByte])
        {
            if (std::memcmp(hostBytes.data(), suspendedBytes.data(), hostBytes.size()) == 0)
            {
                return true;
            }
            for (std::size_t index = 0; index < hostBytes.size(); ++index)
            {
                if (hostBytes.data()[index] != suspendedBytes.data()[index])
                {
                    differentByte = index;
                    break;
                }
            }
        }
    }
    return host_.restoreCaptured() == 0;
}

ScopedHostFloatingEnvironment::ScopedHostFloatingEnvironment(const ScopedFloatingEnvironment& execution) noexcept
{
    if (!execution.valid() || !suspended_.capture())
    {
        return;
    }
    // The just-captured controls and sticky flags can already be the host's.
    // The callback can change either, so its return still restores suspended_.
    if (!execution.installHost(suspended_))
    {
        state_ = suspended_.restoreCaptured() == 0 ? State::EntryFailed : State::EntryRollbackFailed;
        return;
    }
    state_ = State::Active;
}

} // namespace litrity::runtime
