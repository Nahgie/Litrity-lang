#pragma once

#include "CLI/AutomaticBuild.h"
#include "Diagnostics/DiagnosticCatalog.h"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace litrity::cli
{

struct AutomaticRunRequest
{
    std::filesystem::path application;
    std::filesystem::path work;
    std::filesystem::path workingDirectory;
    std::filesystem::path executable;
    std::span<const std::string_view> arguments;
    bool quickened = false;
};

enum class AutomaticRunKind : std::uint8_t
{
    Returned,
    Trap,
    Internal
};

struct AutomaticRunFrame
{
    std::string function;
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
    std::uint32_t source = std::numeric_limits<std::uint32_t>::max();
};

struct AutomaticRunFailure : AutomaticRunFrame
{
    DiagnosticCode code = DiagnosticCode::InternalFailure;
    std::string message;
    std::string sourcePath;
    std::optional<std::int32_t> foreignStatus;
    std::vector<AutomaticRunFrame> callers;
    bool traceIncomplete = false;
};

struct AutomaticRunResult
{
    AutomaticRunKind kind = AutomaticRunKind::Internal;
    std::int32_t value = 0;
    AutomaticRunFailure failure;
    // The external broker's actual status, without decoding std::system's
    // implementation-defined return representation or losing the entry i32.
    std::string processStatus;
};

// Run only: never configures, inspects, compiles or links. Standard streams are
// inherited and no execution timeout is imposed. Call before starting workers.
[[nodiscard]] std::expected<AutomaticRunResult, AutomaticBuildError> automaticRun(const AutomaticRunRequest& request);

} // namespace litrity::cli
