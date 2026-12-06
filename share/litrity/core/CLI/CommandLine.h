#pragma once

#include <span>
#include <string_view>

namespace litrity::cli
{

// All command-line text crossing this boundary is UTF-8. Platform entry
// points convert native encodings when that optional service is available.
// --arguments-file carries UTF-8 independently of native argv encoding.
[[nodiscard]] int runCommandLine(std::span<const std::string_view> arguments);

} // namespace litrity::cli
