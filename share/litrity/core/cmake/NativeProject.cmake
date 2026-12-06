# Optional build integration. The ordinary Core targets do not inspect or run
# external tools unless the caller explicitly adds a Litrity project target.
include_guard(GLOBAL)
include("${CMAKE_CURRENT_LIST_DIR}/NativeSupport.cmake")

function(litrity_add_project)
    cmake_parse_arguments(PARSE_ARGV 0 project "" "NAME;PROJECT" "")
    if(project_UNPARSED_ARGUMENTS OR project_KEYWORDS_MISSING_VALUES OR
       NOT project_NAME MATCHES "^[A-Za-z_][A-Za-z0-9_.+-]*$" OR NOT project_PROJECT)
        message(FATAL_ERROR "Use litrity_add_project(NAME <target> PROJECT <manifest.litsproj>)")
    endif()
    if(TARGET "${project_NAME}" OR TARGET "${project_NAME}-run")
        message(FATAL_ERROR "Litrity project target already exists: ${project_NAME}")
    endif()
    if(NOT TARGET litrity_native_build)
        message(FATAL_ERROR "litrity_add_project requires the Core litrity_native_build target")
    endif()
    get_filename_component(manifest "${project_PROJECT}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
    if(NOT EXISTS "${manifest}" OR IS_DIRECTORY "${manifest}")
        message(FATAL_ERROR "Litrity project manifest does not exist: ${manifest}")
    endif()
    if(CMAKE_CROSSCOMPILING AND NOT CMAKE_CROSSCOMPILING_EMULATOR)
        message(FATAL_ERROR "Native preparation executes typed probes; cross builds require CMAKE_CROSSCOMPILING_EMULATOR")
    endif()

    if(LITRITY_NATIVE_INSPECTOR)
        set(inspector "${LITRITY_NATIVE_INSPECTOR}")
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        set(inspector "${CMAKE_CXX_COMPILER}")
    else()
        # A plain Litrity project needs no inspector. Discovery at build time
        # decides whether finding an external Clang capability is necessary.
        set(inspector "")
    endif()
    set(timeout 600)
    if(DEFINED LITRITY_NATIVE_COMMAND_TIMEOUT)
        set(timeout "${LITRITY_NATIVE_COMMAND_TIMEOUT}")
    endif()
    if(NOT timeout MATCHES "^[1-9][0-9]*$")
        message(FATAL_ERROR "LITRITY_NATIVE_COMMAND_TIMEOUT must be a positive number of seconds")
    endif()
    set(parallel 2)
    if(DEFINED LITRITY_NATIVE_BUILD_PARALLEL)
        set(parallel "${LITRITY_NATIVE_BUILD_PARALLEL}")
    endif()
    if(NOT parallel MATCHES "^[1-9][0-9]*$")
        message(FATAL_ERROR "LITRITY_NATIVE_BUILD_PARALLEL must be a positive integer")
    endif()

    set(export_directory "${CMAKE_CURRENT_BINARY_DIR}/litrity-projects")
    file(MAKE_DIRECTORY "${export_directory}")
    get_property(exported GLOBAL PROPERTY LITRITY_NATIVE_CORE_EXPORT)
    if(NOT exported)
        set(exported "${export_directory}/CoreTargets.cmake")
        export(TARGETS litrity_compiler litrity_json litrity_runtime_support
            litrity_unicode_components litrity_unicode_casing_component litrity_unicode_casing
            litrity_unicode_normalization_component litrity_unicode_normalization
            litrity_unicode_grapheme_component litrity_unicode_grapheme litrity_concurrency
            FILE "${exported}" NAMESPACE Litrity::)
        set_property(GLOBAL PROPERTY LITRITY_NATIVE_CORE_EXPORT "${exported}")
    endif()

    # Capture the actual Core compile environment, including directory-wide STL
    # layout and strict floating-point settings, in the selected configuration.
    get_target_property(core_directory litrity_compiler SOURCE_DIR)
    get_target_property(CMAKE_CXX_STANDARD litrity_compiler CXX_STANDARD)
    get_target_property(runtime_library litrity_compiler MSVC_RUNTIME_LIBRARY)
    if(runtime_library AND NOT runtime_library STREQUAL "runtime_library-NOTFOUND")
        set(CMAKE_MSVC_RUNTIME_LIBRARY "${runtime_library}")
    endif()
    get_filename_component(core "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/.." ABSOLUTE)
    get_directory_property(definitions DIRECTORY "${core_directory}" COMPILE_DEFINITIONS)
    get_target_property(options litrity_compiler COMPILE_OPTIONS)
    if(NOT options)
        set(options)
    endif()
    get_directory_property(link_options DIRECTORY "${core_directory}" LINK_OPTIONS)
    # This profile is used exclusively for C++ translation units.
    foreach(variable IN ITEMS definitions options link_options)
        string(REPLACE "$<COMPILE_LANGUAGE:C,CXX>" "1" ${variable} "${${variable}}")
        string(REPLACE "$<COMPILE_LANGUAGE:CXX>" "1" ${variable} "${${variable}}")
    endforeach()
    set(profile "# Generated native project build profile.\n")
    foreach(variable IN ITEMS CMAKE_CXX_COMPILER CMAKE_CXX_COMPILER_ARG1 CMAKE_CXX_COMPILER_TARGET
            CMAKE_CXX_COMPILER_EXTERNAL_TOOLCHAIN CMAKE_CXX_STANDARD CMAKE_CXX_FLAGS
            CMAKE_CXX_FLAGS_DEBUG CMAKE_CXX_FLAGS_RELEASE CMAKE_CXX_FLAGS_RELWITHDEBINFO
            CMAKE_CXX_FLAGS_MINSIZEREL CMAKE_EXE_LINKER_FLAGS CMAKE_STATIC_LINKER_FLAGS
            CMAKE_SHARED_LINKER_FLAGS CMAKE_EXE_LINKER_FLAGS_DEBUG CMAKE_EXE_LINKER_FLAGS_RELEASE
            CMAKE_STATIC_LINKER_FLAGS_DEBUG CMAKE_STATIC_LINKER_FLAGS_RELEASE
            CMAKE_SHARED_LINKER_FLAGS_DEBUG CMAKE_SHARED_LINKER_FLAGS_RELEASE
            CMAKE_MSVC_RUNTIME_LIBRARY CMAKE_MSVC_DEBUG_INFORMATION_FORMAT CMAKE_TOOLCHAIN_FILE
            CMAKE_SYSROOT CMAKE_MAKE_PROGRAM CMAKE_CXX_COMPILER_LAUNCHER CMAKE_CROSSCOMPILING_EMULATOR)
        if(DEFINED ${variable} AND NOT "${${variable}}" STREQUAL "")
            litrity_native_quote(quoted "${${variable}}")
            string(APPEND profile "set(${variable} ${quoted} CACHE STRING \"Parent Core build setting\" FORCE)\n")
        endif()
    endforeach()
    foreach(variable IN ITEMS CMAKE_GENERATOR CMAKE_GENERATOR_PLATFORM CMAKE_GENERATOR_TOOLSET
            CMAKE_CXX_COMPILER_ID CMAKE_CXX_COMPILER_FRONTEND_VARIANT CMAKE_CXX_SIMULATE_ID
            CMAKE_CXX_COMPILE_OPTIONS_PIC CMAKE_CXX_STANDARD_COMPUTED_DEFAULT)
        litrity_native_quote(quoted "${${variable}}")
        string(APPEND profile "set(LITRITY_NATIVE_${variable} ${quoted})\n")
    endforeach()
    set(standard_option "${CMAKE_CXX${CMAKE_CXX_STANDARD}_STANDARD_COMPILE_OPTION}")
    foreach(pair IN ITEMS definitions options link_options standard_option inspector timeout parallel exported)
        litrity_native_quote(quoted "${${pair}}")
        string(APPEND profile "set(LITRITY_NATIVE_${pair} ${quoted})\n")
    endforeach()
    if(LITRITY_NATIVE_INSPECTOR_OPTIONS)
        message(FATAL_ERROR "Inspector-only options can change the imported ABI; configure the same whole-build compiler settings instead")
    endif()
    litrity_native_quote(quoted "${core}")
    string(APPEND profile "set(LITRITY_NATIVE_CORE ${quoted})\n")
    set(profile_file "${export_directory}/${project_NAME}/Profile-$<CONFIG>.cmake")
    file(GENERATE OUTPUT "${profile_file}" CONTENT "${profile}" TARGET litrity_native_build)
    if(LITRITY_NATIVE_WORK_ROOT)
        get_filename_component(work_root "${LITRITY_NATIVE_WORK_ROOT}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_BINARY_DIR}")
    else()
        set(work_root "${export_directory}")
    endif()
    set(work "${work_root}/${project_NAME}/$<CONFIG>")
    add_custom_target("${project_NAME}" ALL
        COMMAND "${CMAKE_COMMAND}" "-DLITRITY_NATIVE_TOOL=$<TARGET_FILE:litrity_native_build>"
            "-DLITRITY_NATIVE_MANIFEST=${manifest}" "-DLITRITY_NATIVE_WORK=${work}"
            "-DLITRITY_NATIVE_PROFILE=${profile_file}" "-DLITRITY_NATIVE_CONFIGURATION=$<CONFIG>"
            -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/NativeBuild.cmake"
        DEPENDS litrity_native_build litrity_compiler litrity_json
        USES_TERMINAL VERBATIM)
    add_custom_target("${project_NAME}-run"
        COMMAND "${CMAKE_COMMAND}" "-DLITRITY_NATIVE_WORK=${work}"
            "-DLITRITY_NATIVE_PROFILE=${profile_file}" "-DLITRITY_NATIVE_CONFIGURATION=$<CONFIG>"
            -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/NativeRun.cmake"
        DEPENDS "${project_NAME}" USES_TERMINAL VERBATIM)
    set_property(TARGET "${project_NAME}" PROPERTY LITRITY_OUTPUT_MANIFEST "${work}/output.json")
endfunction()
