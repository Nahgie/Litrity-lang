include(CMakePushCheckState)
include(CheckCXXCompilerFlag)
cmake_push_check_state(RESET)
set(CMAKE_TRY_COMPILE_TARGET_TYPE EXECUTABLE)
set(CMAKE_REQUIRED_LIBRARIES Threads::Threads)
# An SDK or standard library can change behind the same compiler path. Do not
# reuse either a cached result or a caller-supplied answer for target facilities.
unset(LITRITY_HAS_STANDARD_BASELINE)
unset(LITRITY_HAS_STANDARD_BASELINE CACHE)
check_cxx_source_compiles([[
    #include <array>
    #include <atomic>
    #include <bit>
    #include <cfenv>
    #include <cstdint>
    #include <expected>
    #include <iostream>
    #include <limits>
    #include <memory>
    #include <memory_resource>
    #include <new>
    #include <span>
    #include <thread>
    #include <type_traits>
    #include <vector>
    static_assert(std::numeric_limits<unsigned char>::digits == 8 && sizeof(std::uint64_t) == 8);
    static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
    static_assert(sizeof(double) == 8 && std::numeric_limits<double>::is_iec559);
    // Probe the trait used by the runtime's scalar bulk-copy eligibility.
    static_assert(std::is_trivially_copyable_v<std::int32_t>);
    static_assert(std::hardware_destructive_interference_size > 0);
    int main()
    {
        alignas(std::int32_t) std::array<std::byte, sizeof(std::int32_t)> storage;
        std::pmr::monotonic_buffer_resource memory(storage.data(), storage.size());
        auto allocator = std::pmr::polymorphic_allocator<std::int32_t>(&memory);
        const auto* object = allocator.allocate(1);
        std::fenv_t environment{};
        if (std::fegetenv(&environment) || std::fesetround(FE_TONEAREST) ||
            std::fesetenv(&environment))
        {
            return 1;
        }
        std::atomic<std::uint32_t> count{0};
        std::jthread worker(
            [&]
            {
                count.fetch_add(1);
                count.notify_all();
            });
        std::pmr::vector<std::int32_t> values{1};
        std::span<const std::int32_t> view(values);
        std::expected<std::uint32_t, std::int32_t> value(std::bit_width(std::uint32_t{42}));
        std::print(std::cout, "{}", *value);
        std::println(std::cout, "{}", view.size());
        return view.empty() || !value || !object;
    }
]] LITRITY_HAS_STANDARD_BASELINE)
cmake_pop_check_state()
if(NOT LITRITY_HAS_STANDARD_BASELINE)
    message(FATAL_ERROR "Litrity requires hosted C++23 with expected, ostream print/println, trivial-copy traits, PMR array allocation, standard threads/atomics, hardware interference sizes, exact-width integers, IEEE binary32/binary64 and standard floating-environment control; see CMakeConfigureLog.yaml for the missing facility")
endif()

include("${CMAKE_CURRENT_LIST_DIR}/ContainerCapabilities.cmake")

# A flag spelling is not a requirement on otherwise eligible hosted compilers.
# Recheck at every configure, including after the tool behind a path changes.
set(litrity_fp_contract_options)
if(MSVC OR CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    set(litrity_fp_contract_options /fp:strict)
else()
    foreach(flag IN ITEMS -ffp-contract=off -frounding-math)
        string(MAKE_C_IDENTIFIER "LITRITY_SUPPORTS_${flag}" result)
        cmake_push_check_state(RESET)
        unset(${result})
        unset(${result} CACHE)
        check_cxx_compiler_flag("${flag}" "${result}")
        cmake_pop_check_state()
        if(${result})
            list(APPEND litrity_fp_contract_options "${flag}")
        else()
            message(WARNING "Apply equivalent strict floating-point settings for unsupported option: ${flag}; "
                "floating-point control remains unverified")
        endif()
    endforeach()
    if(CMAKE_SIZEOF_VOID_P EQUAL 4 AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        # GCC i386 can emit aligned SIMD copies in frames reached from a
        # four-byte-aligned caller. Realign the frame before using such locals.
        unset(LITRITY_HAS_STACK_REALIGN)
        unset(LITRITY_HAS_STACK_REALIGN CACHE)
        check_cxx_compiler_flag("-mstackrealign" LITRITY_HAS_STACK_REALIGN)
        if(LITRITY_HAS_STACK_REALIGN)
            list(APPEND litrity_fp_contract_options -mstackrealign)
        endif()
    endif()
endif()

# Diagnostics must not make an otherwise compatible compiler ineligible.
set(litrity_warning_options)
set(litrity_warnings_as_errors)
if(NOT MSVC)
    foreach(flag IN ITEMS -Wall -Wextra -Wpedantic -Werror)
        string(MAKE_C_IDENTIFIER "LITRITY_SUPPORTS_${flag}" result)
        check_cxx_compiler_flag("${flag}" "${result}")
        if(${result})
            if(flag STREQUAL "-Werror")
                set(litrity_warnings_as_errors "${flag}")
            else()
                list(APPEND litrity_warning_options "${flag}")
            endif()
        endif()
    endforeach()
endif()
