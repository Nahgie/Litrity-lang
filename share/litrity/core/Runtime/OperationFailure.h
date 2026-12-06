#pragma once

#include <cstdint>

namespace litrity::runtime
{
// Private stack-unwind token caught at the owning synchronous library boundary.
// It carries no allocation, diagnostic or user-language exception state.
struct CooperativeCancellation
{
};

// Private same-image failure across allocating value/container engines. This is
// neither a public status nor a serialized representation. Messages are static
// so classifying an exhausted allocator never requires another allocation.
enum class OperationFailureKind : std::uint8_t
{
    OutOfMemory,
    ResourceLimit,
    InternalFailure
};

struct OperationFailure
{
    OperationFailureKind kind;
    const char* message;
};
}
