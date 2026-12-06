#pragma once

#include "VM/Quickening.h"

namespace litrity::detail
{
// One logical execution branch owns these mutable caches. A direct awaited
// child borrows them while the parent is suspended; a parallel branch gets an
// independent owner. Scheduler handoff, rather than a shared-cache lock, makes
// migration between physical workers safe.
struct VmLocalState
{
    VmLocalState(std::pmr::memory_resource* resource, QuickeningOptions options) noexcept
        : quickening(resource, options)
    {
    }

    runtime::ResourceObject<unicode::Components> unicodeComponents;
    QuickeningState quickening;
    bool poisoned = false;
};
}
