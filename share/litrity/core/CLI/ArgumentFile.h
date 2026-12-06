#pragma once

#include <span>
#include <string_view>

namespace litrity::cli
{
using CommandOperation = int (*)(std::span<const std::string_view>);

// The synchronous operation borrows decoded arguments only for this call.
// Allocation exceptions are contained by the existing CLI entry boundary.
[[nodiscard]] int runArgumentFile(std::string_view path, std::string_view executable, CommandOperation operation);
}
