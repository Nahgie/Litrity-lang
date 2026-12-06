# Development-build resources for `litrity build`. The compiler/runtime APIs do
# not launch tools. Both this build tree and a staged package reuse these archives.
include_guard(GLOBAL)
include("${CMAKE_CURRENT_LIST_DIR}/NativeSupport.cmake")

set(litrity_build_archives
    litrity_compiler litrity_json litrity_runtime_support litrity_unicode_components
    litrity_unicode_casing_component litrity_unicode_casing
    litrity_unicode_normalization_component litrity_unicode_normalization
    litrity_unicode_grapheme_component litrity_unicode_grapheme litrity_concurrency)
set(litrity_build_resources
    BuildApplication.cmake BuildHost.cmake BuildToolDiscovery.cmake BuildDependencies.cmake RunApplication.cmake
    NativeBuild.cmake NativeChild.cmake NativeIntegerLeaf.cmake NativeLibraries.cmake NativeSupport.cmake)
set(litrity_build_export "${CMAKE_CURRENT_BINARY_DIR}/litrity-build-exports/CoreTargets.cmake")
export(TARGETS ${litrity_build_archives} FILE "${litrity_build_export}" NAMESPACE Litrity::)

# Preserve the actual archive ABI and strict arithmetic environment, but do not
# embed the build machine's compiler path in the relocatable package profile.
get_target_property(litrity_build_options litrity_compiler COMPILE_OPTIONS)
if(NOT litrity_build_options)
    set(litrity_build_options)
endif()
get_directory_property(litrity_build_definitions COMPILE_DEFINITIONS)
get_directory_property(litrity_build_link_options LINK_OPTIONS)
foreach(variable IN ITEMS litrity_build_options litrity_build_definitions litrity_build_link_options)
    string(REPLACE "$<COMPILE_LANGUAGE:C,CXX>" "1" ${variable} "${${variable}}")
    string(REPLACE "$<COMPILE_LANGUAGE:CXX>" "1" ${variable} "${${variable}}")
endforeach()
get_filename_component(litrity_build_compiler_name "${CMAKE_CXX_COMPILER}" NAME)
set(litrity_build_facts "# Private archive/build facts. No public manifest settings.\n")
foreach(variable IN ITEMS CMAKE_CXX_COMPILER_ID CMAKE_CXX_COMPILER_VERSION
        CMAKE_CXX_COMPILER_FRONTEND_VARIANT CMAKE_SYSTEM_NAME CMAKE_SYSTEM_PROCESSOR
        CMAKE_SIZEOF_VOID_P CMAKE_CXX_STANDARD CMAKE_MSVC_RUNTIME_LIBRARY
        CMAKE_CXX_FLAGS CMAKE_EXE_LINKER_FLAGS CMAKE_STATIC_LINKER_FLAGS CMAKE_SHARED_LINKER_FLAGS)
    litrity_native_quote(quoted "${${variable}}")
    string(APPEND litrity_build_facts "set(LITRITY_BUILD_${variable} ${quoted})\n")
endforeach()
foreach(pair IN ITEMS options definitions link_options compiler_name)
    litrity_native_quote(quoted "${litrity_build_${pair}}")
    string(APPEND litrity_build_facts "set(LITRITY_BUILD_${pair} ${quoted})\n")
endforeach()

set(litrity_build_local "${litrity_build_facts}")
foreach(pair IN ITEMS CORE EXPORTED TOOL PREFERRED_COMPILER)
    if(pair STREQUAL "CORE")
        set(value "${LITRITY_CORE_SOURCE_DIR}")
    elseif(pair STREQUAL "EXPORTED")
        set(value "${litrity_build_export}")
    elseif(pair STREQUAL "TOOL")
        set(value "$<TARGET_FILE:litrity_native_build>")
    else()
        set(value "${CMAKE_CXX_COMPILER}")
    endif()
    litrity_native_quote(quoted "${value}")
    string(APPEND litrity_build_local "set(LITRITY_BUILD_${pair} ${quoted})\n")
endforeach()
set(litrity_build_local_directory "$<TARGET_FILE_DIR:litrity>/litrity-build")
file(GENERATE OUTPUT "${litrity_build_local_directory}/Support.cmake"
    CONTENT "${litrity_build_local}" TARGET litrity_compiler NEWLINE_STYLE LF)
foreach(resource IN LISTS litrity_build_resources)
    set(resource_path "${CMAKE_CURRENT_LIST_DIR}/${resource}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${resource_path}")
    file(READ "${resource_path}" resource_content)
    # These scripts contain generator expressions for their later child build.
    # Escape the dollar for this copy's generation pass, preserving literal bytes.
    string(REPLACE "$<" "$<1:$><" resource_content "${resource_content}")
    file(GENERATE OUTPUT "${litrity_build_local_directory}/${resource}"
        CONTENT "${resource_content}" NEWLINE_STYLE LF)
endforeach()

# A normal CLI build also prepares its small stage executable. Running the CLI
# or VM never loads these archives or starts a build unless explicitly requested.
add_dependencies(litrity litrity_native_build)
foreach(target IN LISTS litrity_build_archives)
    target_include_directories(${target} INTERFACE "$<INSTALL_INTERFACE:share/litrity/core>")
endforeach()
install(TARGETS ${litrity_build_archives} EXPORT LitrityBuildTargets
    ARCHIVE DESTINATION lib/litrity COMPONENT compiler)
install(TARGETS litrity_native_build RUNTIME DESTINATION bin COMPONENT compiler)
install(EXPORT LitrityBuildTargets FILE CoreTargets.cmake NAMESPACE Litrity::
    DESTINATION share/litrity/build COMPONENT compiler)
foreach(resource IN LISTS litrity_build_resources)
    install(FILES "${CMAKE_CURRENT_LIST_DIR}/${resource}"
        DESTINATION share/litrity/build COMPONENT compiler)
endforeach()
set(litrity_build_installed "${litrity_build_facts}")
string(APPEND litrity_build_installed [=[
get_filename_component(LITRITY_BUILD_CORE "${CMAKE_CURRENT_LIST_DIR}/../core" ABSOLUTE)
set(LITRITY_BUILD_EXPORTED "${CMAKE_CURRENT_LIST_DIR}/CoreTargets.cmake")
]=])
string(APPEND litrity_build_installed
    "get_filename_component(LITRITY_BUILD_TOOL \"\${CMAKE_CURRENT_LIST_DIR}/../../../bin/$<TARGET_FILE_NAME:litrity_native_build>\" ABSOLUTE)\n")
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/BuildSupport-$<CONFIG>.cmake"
    CONTENT "${litrity_build_installed}" TARGET litrity_compiler NEWLINE_STYLE LF)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/generated/BuildSupport-$<CONFIG>.cmake"
    DESTINATION share/litrity/build RENAME Support.cmake COMPONENT compiler)

# Include the complete owned source closure for generated VM bridge sources and
# a one-time rebuild when the user's installed compiler has another ABI. The
# explicit directory list never captures a local build/output directory.
foreach(directory IN ITEMS Build Bytecode CLI cmake Compiler Concurrency Cpp
        Diagnostics Interop licenses Runtime sources Support VM)
    install(DIRECTORY "${LITRITY_CORE_SOURCE_DIR}/${directory}"
        DESTINATION share/litrity/core COMPONENT compiler
        FILES_MATCHING PATTERN "*.h" PATTERN "*.cpp" PATTERN "*.cmake"
        PATTERN "*.txt" PATTERN "*.rsp")
endforeach()
install(FILES "${LITRITY_CORE_SOURCE_DIR}/CMakeLists.txt"
    "${LITRITY_CORE_SOURCE_DIR}/README.md" "${LITRITY_CORE_SOURCE_DIR}/README.ko.md"
    DESTINATION share/litrity/core COMPONENT compiler)
install(FILES "${LITRITY_CORE_SOURCE_DIR}/docs/BUILDING.md" "${LITRITY_CORE_SOURCE_DIR}/docs/PROJECTS.md"
    DESTINATION share/litrity/core/docs COMPONENT compiler)
install(FILES "${LITRITY_CORE_SOURCE_DIR}/cmake/LongPaths.manifest"
    DESTINATION share/litrity/core/cmake COMPONENT compiler)
