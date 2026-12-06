#pragma once

#include "VM/VirtualMachine.h"
#include "VM/Value.h"

namespace litrity
{
// Shared by host-boundary implementations only, never exported or serialized.
struct VmHostValue::Storage
{
    std::shared_ptr<const runtime::TypeSchema> types;
    detail::VmValue value;
    bool copyable = true;
    bool borrowed = false;
    const runtime::HostObjectTable* objectTable = nullptr;
};
}
