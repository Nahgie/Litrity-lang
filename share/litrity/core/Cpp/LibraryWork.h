#pragma once

#include "Runtime/OperationFailure.h"

#include <cstdint>

namespace litrity::cpp_runtime
{
template <bool Metered, typename State> void libraryCheckpoint(State& state, std::uint64_t amount)
{
    if constexpr (requires { state.job; })
    {
        if (state.job != nullptr && state.job->cancellationPoint())
        {
            throw runtime::CooperativeCancellation{};
        }
    }
    if constexpr (Metered)
    {
        if (!state.invocation.consumeWork(amount))
        {
            throw runtime::OperationFailure{runtime::OperationFailureKind::ResourceLimit,
                                            "library operation work budget exhausted"};
        }
    }
    else
    {
        static_cast<void>(state);
        static_cast<void>(amount);
    }
}
}
