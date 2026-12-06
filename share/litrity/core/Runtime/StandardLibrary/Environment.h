#pragma once

#include "Runtime/UnicodeCore.h"

#include <array>
#include <cstdlib>
#include <memory_resource>
#include <mutex>
#include <string>
#include <string_view>

namespace litrity::runtime::stdlib
{
namespace environment_detail
{
inline std::mutex queryMutex;

// Query/publish are private seams. The borrowed C string never escapes the
// serialized lookup and publication. The embedding host must not mutate its
// process environment concurrently with a Litrity invocation using this API.
template <class Query, class Publish, class Checkpoint>
[[nodiscard]] bool queryEnvironment(
    std::string_view name, std::pmr::memory_resource* memory, Query query, Publish publish, Checkpoint checkpoint)
{
    checkpoint(static_cast<std::uint64_t>(name.size()));
    if (name.empty() || name.find('\0') != std::string_view::npos || name.find('=') != std::string_view::npos ||
        !unicode::isValidUtf8(name))
    {
        return false;
    }
    std::array<char, 256> local;
    std::pmr::string large(memory);
    const char* terminated = nullptr;
    if (name.size() < local.size())
    {
        name.copy(local.data(), name.size());
        local[name.size()] = '\0';
        terminated = local.data();
    }
    else
    {
        large.assign(name);
        terminated = large.c_str();
    }
    const char* value = query(terminated);
    if (value == nullptr)
    {
        return false;
    }
    std::size_t size = 0;
    while (value[size] != '\0')
    {
        if (size % 256 == 0)
        {
            checkpoint(256);
        }
        ++size;
    }
    const std::string_view text(value, size);
    if (!unicode::isValidUtf8(text))
    {
        return false;
    }
    publish(text);
    return true;
}
}

template <class Publish, class Checkpoint>
[[nodiscard]] bool
withEnvironment(std::string_view name, std::pmr::memory_resource* memory, Publish publish, Checkpoint checkpoint)
{
    const std::lock_guard lock(environment_detail::queryMutex);
    return environment_detail::queryEnvironment(
        name,
        memory,
        [](const char* key)
        {
            return std::getenv(key);
        },
        publish,
        checkpoint);
}
}
