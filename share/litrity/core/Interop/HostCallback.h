#pragma once

#include <cstdint>
#include <stdint.h>

// Include the same C declaration with its function types inside C linkage.
extern "C"
{
#include "Interop/HostCallbackC.h"

    using LitrityHostAllocate = litrity_host_status(void*, std::uint64_t, std::uint64_t, void**) noexcept;
    using LitrityHostReallocate =
        litrity_host_status(void*, void*, std::uint64_t, std::uint64_t, std::uint64_t, void**) noexcept;
    using LitrityHostDeallocate = litrity_host_status(void*, void*, std::uint64_t, std::uint64_t) noexcept;
    using LitrityHostReleaseObject = litrity_host_status(void*, void*) noexcept;
}
