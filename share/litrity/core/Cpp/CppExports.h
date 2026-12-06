#pragma once

#include "Compiler/Project.h"
#include "Compiler/PublicInterface.h"

#include <span>
#include <string_view>

namespace litrity::cpp_detail
{

[[nodiscard]] bool isCppExportName(std::string_view name) noexcept;

struct SelectedCppExport
{
    // Both views borrow the verified interface and project for emission only.
    const PublicFunction* function;
    std::string_view name;
    // Automatic exports borrow the canonical module/owner path. Dots and ::
    // become C++ namespace separators; explicit private selections stay flat.
    std::string_view scope;
    std::string_view path;
};

// Explicit selection only: an omitted global function never enters the plan.
[[nodiscard]] std::expected<std::pmr::vector<SelectedCppExport>, PublicInterfaceError>
selectCppExports(const PublicInterface& interface,
                 std::span<const ProjectCppExport> selection,
                 std::pmr::memory_resource* resource) noexcept;

// DEC-037: the root library's existing global declarations own its public API.
[[nodiscard]] std::expected<std::pmr::vector<SelectedCppExport>, PublicInterfaceError>
selectGlobalCppExports(const PublicInterface& interface, std::pmr::memory_resource* resource) noexcept;

[[nodiscard]] std::int32_t compareCppExportPaths(std::string_view left, std::string_view right) noexcept;

}
