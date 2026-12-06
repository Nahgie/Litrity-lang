# Shared by the product configure and each detached generated source bundle.
# Compile and link against the selected target library; do not execute a target
# program during configure or infer facilities from compiler/OS names.
include(CheckCXXSourceCompiles)
include(CMakePushCheckState)
cmake_push_check_state(RESET)
set(CMAKE_TRY_COMPILE_TARGET_TYPE EXECUTABLE)
if(MSVC OR CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC" OR CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
    set(CMAKE_REQUIRED_DEFINITIONS -D_ITERATOR_DEBUG_LEVEL=0 -D_MSVC_STL_HARDENING=1)
endif()
# Refresh on every configure: the selected SDK/library may have changed without
# changing its path. Detached source bundles must not inherit stale successes.
unset(LITRITY_HAS_CXX23_FLAT_CONTAINERS)
unset(LITRITY_HAS_CXX23_FLAT_CONTAINERS CACHE)
check_cxx_source_compiles([[
#include <cstdint>
#include <flat_map>
#include <flat_set>
#include <functional>
#include <memory_resource>
#include <utility>
#include <vector>

struct Value
{
    bool value = false;
};

int main()
{
    std::pmr::monotonic_buffer_resource resource;
    using Keys = std::pmr::vector<std::int32_t>;
    using Values = std::pmr::vector<Value>;
    std::flat_map<std::int32_t, Value, std::less<std::int32_t>, Keys, Values> unique(
        std::sorted_unique, Keys(&resource), Values(&resource));
    unique.try_emplace(1, Value{true});
    auto parts = std::move(unique).extract();
    parts.keys.reserve(4);
    parts.values.reserve(4);
    unique.replace(std::move(parts.keys), std::move(parts.values));
    const bool found = unique.find(1)->second.value;
    unique.erase(1);

    std::flat_multimap<std::int32_t, Value, std::less<std::int32_t>, Keys, Values> multiple(
        std::sorted_equivalent, Keys(&resource), Values(&resource));
    multiple.emplace(1, Value{true});
    multiple.emplace(1, Value{false});
    auto duplicateParts = std::move(multiple).extract();
    multiple.replace(std::move(duplicateParts.keys), std::move(duplicateParts.values));
    const auto duplicates = multiple.count(1);
    multiple.erase(1);

    std::flat_set<std::int32_t, std::less<std::int32_t>, Keys> set(std::sorted_unique, Keys(&resource));
    set.emplace(1);
    auto keys = std::move(set).extract();
    keys.reserve(4);
    set.replace(std::move(keys));
    const bool contains = set.contains(1);
    set.erase(1);

    std::flat_multiset<std::int32_t, std::less<std::int32_t>, Keys> multiset(std::sorted_equivalent, Keys(&resource));
    multiset.emplace(1);
    multiset.emplace(1);
    auto duplicateKeys = std::move(multiset).extract();
    multiset.replace(std::move(duplicateKeys));
    const auto duplicateCount = multiset.count(1);
    multiset.erase(1);
    return found && contains && duplicates == 2 && duplicateCount == 2 ? 0 : 1;
}
]] LITRITY_HAS_CXX23_FLAT_CONTAINERS)
if(NOT LITRITY_HAS_CXX23_FLAT_CONTAINERS)
    message(FATAL_ERROR "Litrity requires C++23 flat_map, flat_multimap, flat_set and flat_multiset with PMR sequences and extract/replace; see CMakeConfigureLog.yaml for the missing facility")
endif()
unset(LITRITY_HAS_CXX23_MDSPAN)
unset(LITRITY_HAS_CXX23_MDSPAN CACHE)
check_cxx_source_compiles([[
#include <array>
#include <cstddef>
#include <mdspan>

struct Slot
{
    bool value = false;
};

int main()
{
    std::array<Slot, 6> slots{};
    using Extents = std::dextents<std::size_t, 2>;
    std::mdspan<Slot, Extents, std::layout_right> view(slots.data(), 2, 3);
    view[1, 2].value = true;
    std::mdspan<const Slot, Extents, std::layout_right> readOnly(view);
    std::mdspan<Slot, Extents, std::layout_right> empty(nullptr, 0, 3);
    return readOnly[1, 2].value && readOnly.mapping()(1, 2) == 5 && empty.empty() ? 0 : 1;
}
]] LITRITY_HAS_CXX23_MDSPAN)
if(NOT LITRITY_HAS_CXX23_MDSPAN)
    message(FATAL_ERROR "Litrity requires C++23 mdspan with dynamic rank-two extents, layout_right and mutable/const slot access; see CMakeConfigureLog.yaml for the missing facility")
endif()
cmake_pop_check_state()
