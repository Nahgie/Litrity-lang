#pragma once

#include <cstdint>
#include <limits>

namespace litrity::concurrency
{
inline constexpr std::uint32_t kDefaultConcurrentJobs = 4096;
inline constexpr std::uint32_t kMaximumConcurrentJobs = 65536;
class StructuredScheduler;
class JobContext;
enum class OperationOutcome : std::uint8_t;

struct JobHandle
{
    const StructuredScheduler* owner = nullptr;
    std::uint32_t slot = std::numeric_limits<std::uint32_t>::max();
    std::uint64_t generation = 0;
};

enum class JobStep : std::uint8_t
{
    Completed,
    Yield,
    Wait,
    Fatal
};
enum class JobExecutor : std::uint8_t
{
    Worker,
    Caller,
    Blocking
};
enum class SchedulerError : std::uint8_t
{
    InvalidHandle,
    InvalidState,
    ResourceLimit,
    OutOfMemory,
    Cancelled,
    InternalFailure,
};

struct JobBody
{
    // cleanup releases locals before completion publication. A result may
    // survive until join. cleanup/destroy must not reenter the scheduler.
    void* frame = nullptr;
    JobStep (*resume)(void*, JobContext&) noexcept = nullptr;
    void (*cleanup)(void*, OperationOutcome) noexcept = nullptr;
    void (*destroy)(void*) noexcept = nullptr;
};
}
