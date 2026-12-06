# Included by the bootstrap's private CMakeLists, after project(... LANGUAGES CXX).
include("${LITRITY_BUILD_SUPPORT}")
include("${CMAKE_CURRENT_LIST_DIR}/NativeSupport.cmake")
find_package(Threads REQUIRED)
set(compatible TRUE)
set(reason "")
set(family_json true)
if(NOT CMAKE_CXX_COMPILER_ID STREQUAL LITRITY_BUILD_CMAKE_CXX_COMPILER_ID OR
   NOT CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL LITRITY_BUILD_CMAKE_CXX_COMPILER_FRONTEND_VARIANT)
    set(family_json false)
endif()
foreach(variable IN ITEMS CMAKE_CXX_COMPILER_ID CMAKE_CXX_COMPILER_VERSION
        CMAKE_CXX_COMPILER_FRONTEND_VARIANT CMAKE_SYSTEM_NAME CMAKE_SYSTEM_PROCESSOR CMAKE_SIZEOF_VOID_P)
    if(NOT "${${variable}}" STREQUAL "${LITRITY_BUILD_${variable}}")
        set(compatible FALSE)
        string(APPEND reason "${variable}: ${${variable}} differs from archive ${LITRITY_BUILD_${variable}}. ")
    endif()
endforeach()
litrity_native_json_string(reason_json "${reason}")
if(NOT compatible)
    file(WRITE "${CMAKE_BINARY_DIR}/compatibility.json"
        "{\"compatible\":false,\"sameCompilerFamily\":${family_json},\"reason\":${reason_json}}\n")
    return()
endif()
foreach(variable IN ITEMS CMAKE_CXX_FLAGS CMAKE_MSVC_RUNTIME_LIBRARY
        CMAKE_EXE_LINKER_FLAGS CMAKE_STATIC_LINKER_FLAGS CMAKE_SHARED_LINKER_FLAGS)
    set(${variable} "${LITRITY_BUILD_${variable}}")
endforeach()
include("${LITRITY_BUILD_EXPORTED}")
if(NOT EXISTS "${LITRITY_BUILD_TOOL}")
    message(FATAL_ERROR "The automatic build support tool is missing: ${LITRITY_BUILD_TOOL}")
endif()
set(profile "# Private automatic project compile profile.\n")
foreach(variable IN ITEMS CMAKE_CXX_COMPILER CMAKE_CXX_COMPILER_ARG1 CMAKE_CXX_COMPILER_TARGET
        CMAKE_CXX_COMPILER_EXTERNAL_TOOLCHAIN CMAKE_CXX_STANDARD CMAKE_CXX_FLAGS
        CMAKE_CXX_FLAGS_DEBUG CMAKE_CXX_FLAGS_RELEASE CMAKE_EXE_LINKER_FLAGS
        CMAKE_STATIC_LINKER_FLAGS CMAKE_SHARED_LINKER_FLAGS CMAKE_EXE_LINKER_FLAGS_DEBUG
        CMAKE_EXE_LINKER_FLAGS_RELEASE CMAKE_STATIC_LINKER_FLAGS_DEBUG CMAKE_STATIC_LINKER_FLAGS_RELEASE
        CMAKE_SHARED_LINKER_FLAGS_DEBUG CMAKE_SHARED_LINKER_FLAGS_RELEASE CMAKE_MSVC_RUNTIME_LIBRARY
        CMAKE_MSVC_DEBUG_INFORMATION_FORMAT CMAKE_MAKE_PROGRAM CMAKE_CROSSCOMPILING_EMULATOR)
    if(DEFINED ${variable} AND NOT "${${variable}}" STREQUAL "")
        litrity_native_quote(quoted "${${variable}}")
        string(APPEND profile "set(${variable} ${quoted} CACHE STRING \"Automatic whole-build setting\" FORCE)\n")
    endif()
endforeach()
foreach(variable IN ITEMS CMAKE_GENERATOR CMAKE_GENERATOR_PLATFORM CMAKE_GENERATOR_TOOLSET
        CMAKE_CXX_COMPILER_ID CMAKE_CXX_COMPILER_FRONTEND_VARIANT CMAKE_CXX_SIMULATE_ID
        CMAKE_CXX_COMPILE_OPTIONS_PIC CMAKE_CXX_STANDARD_COMPUTED_DEFAULT)
    litrity_native_quote(quoted "${${variable}}")
    string(APPEND profile "set(LITRITY_NATIVE_${variable} ${quoted})\n")
endforeach()
set(standard_option "${CMAKE_CXX${CMAKE_CXX_STANDARD}_STANDARD_COMPILE_OPTION}")
set(inspector "")
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set(inspector "${CMAKE_CXX_COMPILER}")
endif()
set(timeout 1200)
set(parallel 2)
set(exported "${LITRITY_BUILD_EXPORTED}")
foreach(pair IN ITEMS definitions options link_options)
    set(${pair} "${LITRITY_BUILD_${pair}}")
endforeach()
foreach(pair IN ITEMS definitions options link_options standard_option inspector timeout parallel exported)
    litrity_native_quote(quoted "${${pair}}")
    string(APPEND profile "set(LITRITY_NATIVE_${pair} ${quoted})\n")
endforeach()
litrity_native_quote(quoted "${LITRITY_BUILD_CORE}")
string(APPEND profile "set(LITRITY_NATIVE_CORE ${quoted})\n")
file(WRITE "${CMAKE_BINARY_DIR}/Profile.cmake" "${profile}")
file(WRITE "${CMAKE_BINARY_DIR}/compatibility.json"
    "{\"compatible\":true,\"sameCompilerFamily\":true,\"reason\":\"\"}\n")
