#include "Cpp/MemoryDomain.h"

#include <utility>

namespace litrity::cpp_runtime
{

void* MemoryDomain::allocateFormatMiss(std::size_t& bytes, std::size_t alignment)
{
    if (!permitsBoundedLocalReserve() || !retainStorage_)
    {
        return allocate(bytes, alignment);
    }
    if (bytes > kMaximumRetained / 2)
    {
        // Keep one-off large results out of the slot. A second request of the
        // same size may replace an idle block, never a result with live owners.
        const auto key = bytes <= kMaximumRepeatedBlock ? static_cast<std::uint32_t>(bytes) : 0U;
        if (std::exchange(previousLargeFormatBytes_, key) != bytes)
        {
            return allocate(bytes, alignment);
        }
    }
    if (formatIdle_)
    {
        releaseIdleFormat();
    }
    bytes = reusableStringBytes(bytes, alignment);
    auto* storage = allocate(bytes, alignment);
    // An upstream callback can reenter and claim the slot.
    if (permitsBoundedLocalReserve() && retainStorage_ && formatBlock_.storage == nullptr)
    {
        formatBlock_ = {storage, bytes, alignment};
        formatSlack_ = bytes <= kMaximumRetained / 2 ? static_cast<std::uint16_t>(bytes) : 0;
        formatReturnAllowance_ = static_cast<std::uint16_t>(kMaximumRetained - formatSlack_);
    }
    return storage;
}

bool MemoryDomain::validShared() const noexcept
{
    const Access access(*this);
    return access.valid() && validLocked();
}

bool MemoryDomain::retainsStorageShared() const noexcept
{
    const Access access(*this);
    return access.valid() && retainStorage_;
}

bool MemoryDomain::resumeShared() noexcept
{
    const Access access(*this);
    return access.valid() && resumeLocked();
}

bool MemoryDomain::suspendShared() noexcept
{
    const Access access(*this);
    return access.valid() && suspendLocked();
}

}
