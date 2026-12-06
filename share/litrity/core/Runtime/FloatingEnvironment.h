#pragma once

#include <cfenv>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace litrity::runtime
{

// Private execution-boundary state, never an on-disk or C ABI representation.
// No allocation, process-global mode or per-arithmetic-operation bookkeeping.
class FloatingEnvironment
{
public:
    FloatingEnvironment() noexcept = default;

    FloatingEnvironment(const FloatingEnvironment&) = delete;
    FloatingEnvironment& operator=(const FloatingEnvironment&) = delete;

    [[nodiscard]] bool capture() noexcept
    {
        captured_ = std::fegetenv(&environment_) == 0;
        return captured_;
    }

    [[nodiscard]] bool restore() const noexcept
    {
        return captured_ && std::fesetenv(&environment_) == 0;
    }

    [[nodiscard]] bool restoreIfChanged() const noexcept;

    [[nodiscard]] bool isCurrent() const noexcept
    {
        if constexpr (std::has_unique_object_representations_v<std::fenv_t>)
        {
            std::fenv_t current{};
            return std::fegetenv(&current) == 0 && matchesSnapshot(current);
        }
        return false;
    }

    [[nodiscard]] static bool installCanonical() noexcept;

    enum class EntryStatus : std::uint8_t
    {
        Active,
        Failed,
        RollbackFailed
    };

    [[nodiscard]] EntryStatus captureAndInstallCanonical(bool* alreadyCanonical = nullptr) noexcept;

    [[nodiscard]] bool matches(const FloatingEnvironment& other) const noexcept
    {
        return other.captured_ && matchesSnapshot(other.environment_);
    }

private:
    friend class ScopedFloatingEnvironment;
    friend class ScopedHostFloatingEnvironment;
    // A successful capture is required. Zero is the native cfenv success status.
    [[nodiscard]] int restoreCaptured() const noexcept;
    [[nodiscard]] static bool installCanonical(const FloatingEnvironment* justCaptured, bool* alreadyCanonical) noexcept;

    // Include all supported control and status. A padded representation takes
    // the ordinary restore path without reading or interpreting padding.
    [[nodiscard]] bool matchesSnapshot(const std::fenv_t& other) const noexcept
    {
        if constexpr (std::has_unique_object_representations_v<std::fenv_t>)
        {
            return captured_ && std::memcmp(&environment_, &other, sizeof(environment_)) == 0;
        }
        return false;
    }

    std::fenv_t environment_{};
    bool captured_ = false;
};

class ScopedFloatingEnvironment
{
public:
    ScopedFloatingEnvironment() noexcept;
    ~ScopedFloatingEnvironment();
    ScopedFloatingEnvironment(const ScopedFloatingEnvironment&) = delete;
    ScopedFloatingEnvironment& operator=(const ScopedFloatingEnvironment&) = delete;

    // Completion is explicit and idempotent; a failed entry never becomes valid.
    [[nodiscard]] bool finish() noexcept;

    [[nodiscard]] bool valid() const noexcept
    {
        return state_ == State::Active;
    }

    // Canonical installation failed and its attempted caller-state rollback
    // also failed. A capture failure alone changes no calling-thread state.
    [[nodiscard]] bool entryRollbackFailed() const noexcept
    {
        return state_ == State::EntryRollbackFailed;
    }

    [[nodiscard]] const FloatingEnvironment& host() const noexcept
    {
        return host_;
    }

private:
    enum class State : std::uint8_t
    {
        EntryFailed,
        EntryRollbackFailed,
        Active,
        Finished,
        FinishFailed
    };

    friend class ScopedHostFloatingEnvironment;
    [[nodiscard]] bool installHost(const FloatingEnvironment& suspended) const noexcept;

    FloatingEnvironment host_;
    State state_ = State::EntryFailed;
};

// The adapter owns this scope around a foreign callback. Callback changes are
// isolated: restore the suspended Litrity state even on a contained exception.
// A nested call into a different context gets an independent execution scope.
class ScopedHostFloatingEnvironment
{
public:
    explicit ScopedHostFloatingEnvironment(const ScopedFloatingEnvironment& execution) noexcept;

    ~ScopedHostFloatingEnvironment()
    {
        if (state_ == State::Active)
        {
            static_cast<void>(suspended_.restoreCaptured());
        }
    }

    ScopedHostFloatingEnvironment(const ScopedHostFloatingEnvironment&) = delete;
    ScopedHostFloatingEnvironment& operator=(const ScopedHostFloatingEnvironment&) = delete;

    // Completion is explicit and idempotent; a failed entry never becomes valid.
    [[nodiscard]] bool finish() noexcept
    {
        if (state_ == State::Active)
        {
            state_ = suspended_.restoreCaptured() == 0 ? State::Finished : State::FinishFailed;
        }
        return state_ == State::Finished;
    }

    [[nodiscard]] bool valid() const noexcept
    {
        return state_ == State::Active;
    }

private:
    enum class State : std::uint8_t
    {
        EntryFailed,
        EntryRollbackFailed,
        Active,
        Finished,
        FinishFailed
    };

    FloatingEnvironment suspended_;
    State state_ = State::EntryFailed;
};

} // namespace litrity::runtime
