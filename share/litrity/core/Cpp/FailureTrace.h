#pragma once

#include "Cpp/ScalarRuntime.h"
#include "Support/ProgramInvocation.h"

#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace litrity::cpp_runtime
{

template <typename Registers>
inline constexpr bool kCapturesFailureTrace = []
{
    if constexpr (requires { Registers::kCaptureTrace; })
    {
        return Registers::kCaptureTrace;
    }
    return false;
}();

// Executable diagnostics retain only owned indices/ranges and views into the
// static function table. Healthy ordinary calls never touch this collector.
class FailureTrace
{
    struct CapturedCaller
    {
        Location location;
        std::uint32_t function;
    };

public:
    struct Records
    {
        std::vector<support::ProgramInvocationFrame> callers;
        bool incomplete = false;
    };

    struct Ancestry
    {
        // Creating an operation directly in a task root needs only its nearest
        // caller. Retain additional physical callers only for nested frames.
        std::optional<CapturedCaller> nearest;
        std::vector<CapturedCaller> outer;
        const Ancestry* parent = nullptr;
        bool incomplete = false;
    };

    explicit FailureTrace(std::span<const std::string_view> functions, const Ancestry* ancestors = nullptr) noexcept
        : functions_(functions)
        , ancestors_(ancestors)
    {
    }

    class Scope
    {
    public:
        explicit Scope(FailureTrace* trace) noexcept
            : previous_(std::exchange(active_, trace))
        {
        }

        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

        ~Scope()
        {
            active_ = previous_;
        }

    private:
        FailureTrace* previous_;
    };

    [[nodiscard]] static FailureTrace* active() noexcept
    {
        return active_;
    }

    [[nodiscard]] std::span<const std::string_view> functions() const noexcept
    {
        return functions_;
    }

    [[nodiscard]] const Ancestry* ancestors() const noexcept
    {
        return ancestors_;
    }

    [[nodiscard]] std::span<const support::ProgramInvocationFrame> callers() const noexcept
    {
        return collected_.callers;
    }

    [[nodiscard]] bool incomplete() const noexcept
    {
        return collected_.incomplete;
    }

    void markIncomplete() noexcept
    {
        collected_.incomplete = true;
    }

    void addCaller(Location location, std::uint32_t function) noexcept
    {
        append(collected_, {location, function});
    }

    static void captureCaller(Ancestry& ancestry, Location location, std::uint32_t function) noexcept
    {
        if (ancestry.incomplete)
        {
            return;
        }
        if (!ancestry.nearest)
        {
            ancestry.nearest.emplace(location, function);
            return;
        }
        if (ancestry.outer.size() == support::kMaximumProgramCallerFrames - 1U)
        {
            ancestry.incomplete = true;
            return;
        }
        try
        {
            ancestry.outer.push_back({location, function});
        }
        catch (...)
        {
            ancestry.incomplete = true;
        }
    }

    // Freeze the winning task's trace while the structured ancestry is live.
    // The scheduler joins every descendant before its ancestor can retire.
    [[nodiscard]] Records release() noexcept
    {
        auto result = std::move(collected_);
        for (auto* ancestor = ancestors_; ancestor != nullptr && !result.incomplete; ancestor = ancestor->parent)
        {
            if (ancestor->nearest)
            {
                append(result, *ancestor->nearest);
            }
            for (const auto& caller : ancestor->outer)
            {
                if (result.incomplete)
                {
                    break;
                }
                append(result, caller);
            }
            result.incomplete |= ancestor->incomplete;
        }
        return result;
    }

    // The recipient is only mutated on the executable thread after task join.
    void adopt(Records&& records) noexcept
    {
        collected_ = std::move(records);
    }

    static void recordCall(Failure failure, Location location, std::uint32_t function) noexcept
    {
        auto* trace = active();
        // Call admission can fail at the caller itself before the callee ran.
        if (trace != nullptr && (failure.function != function || failure.location.source != location.source ||
                                 failure.location.begin != location.begin || failure.location.end != location.end))
        {
            trace->addCaller(location, function);
        }
    }

    static void recordRepeated(Location location, std::uint32_t function, std::uint32_t count) noexcept
    {
        if (auto* trace = active())
        {
            while (count != 0 && !trace->incomplete())
            {
                trace->addCaller(location, function);
                --count;
            }
        }
    }

private:
    void append(Records& records, CapturedCaller frame) const noexcept
    {
        if (records.incomplete)
        {
            return;
        }
        if (records.callers.size() == support::kMaximumProgramCallerFrames)
        {
            records.incomplete = true;
            return;
        }
        try
        {
            const auto function = frame.function < functions_.size() ? functions_[frame.function] : std::string_view{};
            const auto location = frame.location;
            records.callers.push_back({function, location.begin, location.end, location.source});
        }
        catch (...)
        {
            records.incomplete = true;
        }
    }

    static inline thread_local FailureTrace* active_ = nullptr;
    std::span<const std::string_view> functions_;
    const Ancestry* ancestors_;
    Records collected_;
};

// A recursion loop with distinct self-call sites must retain their order.
// Single-site loops instead recover every caller from the existing count.
class TailTrace
{
public:
    void entered(Location location) noexcept
    {
        if (FailureTrace::active() == nullptr || incomplete_)
        {
            return;
        }
        if (locations_.size() == support::kMaximumProgramCallerFrames)
        {
            incomplete_ = true;
            return;
        }
        try
        {
            locations_.push_back(location);
        }
        catch (...)
        {
            incomplete_ = true;
        }
    }

    void record(std::uint32_t function) noexcept
    {
        if (auto* trace = FailureTrace::active())
        {
            if (incomplete_)
            {
                // A missing later self-call precedes the saved history during
                // unwinding. Keep only the already recorded nearest prefix.
                trace->markIncomplete();
                return;
            }
            for (auto frame = locations_.rbegin(); frame != locations_.rend() && !trace->incomplete(); ++frame)
            {
                trace->addCaller(*frame, function);
            }
        }
    }

private:
    std::vector<Location> locations_;
    bool incomplete_ = false;
};

} // namespace litrity::cpp_runtime
