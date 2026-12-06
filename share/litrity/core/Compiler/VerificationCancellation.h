#pragma once

#include "Compiler/TypedIRVerifier.h"
#include "Runtime/VerificationAlgorithms.h"

#include <cstdint>

namespace litrity::detail
{
using runtime::UncancelledVerification;

// Call-local progress counter. The outer verification call owns the stop token;
// borrowing it avoids shared stop-state reference updates in nested checks.
class VerificationCancellation
{
public:
    explicit VerificationCancellation(const std::stop_token& stop) noexcept
        : stop_(stop)
        , possible_(stop.stop_possible())
    {
    }

    [[nodiscard]] bool requested() const noexcept
    {
        return stop_.stop_requested();
    }

    [[nodiscard]] bool possible() const noexcept
    {
        return possible_;
    }

    [[nodiscard]] bool poll() noexcept
    {
        if (!possible_)
        {
            return false;
        }
        if (--remaining_ != 0)
        {
            return false;
        }
        return checkpoint();
    }

    [[nodiscard]] bool pollBatch(std::uint32_t work) noexcept
    {
        if (!possible_)
        {
            return false;
        }
        if (work < remaining_)
        {
            remaining_ -= work;
            return false;
        }
        const bool stopped = checkpoint();
        remaining_ = work < kPollInterval ? kPollInterval - work : 1;
        return stopped;
    }

private:
    [[nodiscard]] bool checkpoint() noexcept;
    static constexpr std::uint32_t kPollInterval = 1024;
    const std::stop_token& stop_;
    // An impossible stop cannot become possible. Cache this once so each work
    // item does not read the standard library's shared source-count state.
    const bool possible_;
    std::uint32_t remaining_ = 1;
};

[[nodiscard]] inline std::unexpected<TypedIRVerificationError> verificationCancelled(SourceRange range = {})
{
    return std::unexpected(
        TypedIRVerificationError{.range = range, .message = {}, .kind = TypedIRVerificationErrorKind::Cancelled});
}
}
