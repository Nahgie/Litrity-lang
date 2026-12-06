# Shared production target recipe; the core checkout has no test-tree dependency.
get_filename_component(LITRITY_CORE_SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT DEFINED CMAKE_CXX_STANDARD)
    set(CMAKE_CXX_STANDARD 23)
elseif(CMAKE_CXX_STANDARD LESS 23 OR CMAKE_CXX_STANDARD EQUAL 98)
    message(FATAL_ERROR "Litrity requires C++23 or a newer standard mode")
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
find_package(Threads REQUIRED)

# Test the selected compiler target, not the machine running CMake (cross
# compilation may target ARM on an x64 build host).
include(CheckCXXSourceCompiles)

# Release and development executables use one statically linked MSVC runtime.
# The distributable compiler is therefore a single executable rather than an
# executable that silently depends on a separately installed VC redistributable.
# Keep this directory-wide so static libraries and every consuming executable
# agree on allocator and CRT ownership.
if(MSVC OR
   CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC" OR
   CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()
if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC" OR CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    # Raw source fixtures and embedded text must keep the same UTF-8 bytes,
    # independently of the Windows console/system code page. Include tests.
    add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:/utf-8>")
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:-finput-charset=UTF-8>"
                        "$<$<COMPILE_LANGUAGE:C,CXX>:-fexec-charset=UTF-8>")
endif()

# CMake can mis-detect a localized MSVC /showIncludes prefix when its configure
# process and the active console use different encodings. Ninja then prints the
# include lines instead of recording them, which can leave objects stale after
# a header-only ABI change. Litrity does not use C++ modules, so disable the
# separate module scan and override the corrupted auto-detected prefix with the
# exact UTF-8 spelling emitted by the installed MSVC toolchain.
if(MSVC AND CMAKE_GENERATOR MATCHES "Ninja")
    if(CMAKE_CXX_CL_SHOWINCLUDES_PREFIX MATCHES "\\?")
        set(CMAKE_CXX_CL_SHOWINCLUDES_PREFIX "참고: 포함 파일: ")
        set(CMAKE_CL_SHOWINCLUDES_PREFIX "참고: 포함 파일: ")
    endif()
endif()

# Keep one MSVC STL layout in every Litrity target. Checked-iterator Debug
# containers allocate bookkeeping proxies from constructors and moves that are
# specified noexcept; an exhausted allocator would therefore call terminate
# before Litrity's OOM containment can run. IDL 0 removes that hidden allocation
# and the separate STL hardening mode retains bounds/contracts without changing
# container layout. These definitions must be directory-wide because MSVC emits
# an iterator-debug-level link mismatch for mixed translation units.
if(MSVC OR
   CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC" OR
   CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
    add_compile_definitions(
        _ITERATOR_DEBUG_LEVEL=0
        _MSVC_STL_HARDENING=1)
    # getenv is an ISO facility; suppress the SDK's vendor-replacement warning.
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
endif()

include("${LITRITY_CORE_SOURCE_DIR}/cmake/CompilerCapabilities.cmake")
# Header-only numeric kernels are instantiated by the compiler, VM, developer
# tests and generated consumers. They share the strict arithmetic and floating-
# environment contract documented for direct builds; optional CMake builds must
# not silently compile any of those instantiations with different FP rules.
add_compile_options(${litrity_fp_contract_options})
include("${LITRITY_CORE_SOURCE_DIR}/cmake/FilesystemAllocation.cmake")
litrity_configure_filesystem_allocation()

option(LITRITY_ENABLE_ASAN "Build Litrity with AddressSanitizer" OFF)
option(LITRITY_ENABLE_TSAN "Build a separate ThreadSanitizer validation profile" OFF)
include("${LITRITY_CORE_SOURCE_DIR}/cmake/ThreadSanitizer.cmake")
litrity_configure_thread_sanitizer()

if(LITRITY_ENABLE_ASAN)
    if(MSVC)
        add_compile_options(/fsanitize=address)
        add_link_options(/INCREMENTAL:NO)
    else()
        add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
        add_link_options(-fsanitize=address)
    endif()
endif()

add_library(litrity_unicode_grapheme STATIC
    "${LITRITY_CORE_SOURCE_DIR}/Runtime/UnicodeGrapheme.cpp"
)
target_include_directories(litrity_unicode_grapheme PUBLIC
    "$<BUILD_INTERFACE:${LITRITY_CORE_SOURCE_DIR}>"
)
target_compile_features(litrity_unicode_grapheme PUBLIC cxx_std_23)
set_target_properties(litrity_unicode_grapheme PROPERTIES CXX_EXTENSIONS OFF)
if(MSVC)
    target_compile_options(litrity_unicode_grapheme PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(litrity_unicode_grapheme PRIVATE ${litrity_warning_options})
endif()

# Optional Unicode 17 canonical-normalization component. Like grapheme support,
# it is kept out of the compiler and base runtime so normalization tables and
# code are paid for only by consumers that explicitly request this feature.
add_library(litrity_unicode_normalization STATIC
    "${LITRITY_CORE_SOURCE_DIR}/Runtime/UnicodeNormalization.cpp"
)
target_include_directories(litrity_unicode_normalization PUBLIC
    "$<BUILD_INTERFACE:${LITRITY_CORE_SOURCE_DIR}>"
)
target_compile_features(litrity_unicode_normalization PUBLIC cxx_std_23)
set_target_properties(
    litrity_unicode_normalization PROPERTIES CXX_EXTENSIONS OFF)
if(MSVC)
    target_compile_options(
        litrity_unicode_normalization PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(
        litrity_unicode_normalization PRIVATE ${litrity_warning_options})
endif()

# Optional Unicode 17 default full-casing component. Locale tailoring is not
# part of this component and no casing data enters the basic string runtime.
add_library(litrity_unicode_casing STATIC
    "${LITRITY_CORE_SOURCE_DIR}/Runtime/UnicodeCasing.cpp"
)
target_include_directories(litrity_unicode_casing PUBLIC
    "$<BUILD_INTERFACE:${LITRITY_CORE_SOURCE_DIR}>"
)
target_compile_features(litrity_unicode_casing PUBLIC cxx_std_23)
set_target_properties(litrity_unicode_casing PROPERTIES CXX_EXTENSIONS OFF)
if(MSVC)
    target_compile_options(litrity_unicode_casing PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(litrity_unicode_casing PRIVATE ${litrity_warning_options})
endif()

# Static Unicode engines remain distinct archive components. The client selects
# an engine lazily; there is no image loader or filesystem discovery.
foreach(feature IN ITEMS casing normalization grapheme)
    if(feature STREQUAL "casing")
        set(component_source UnicodeCasingComponent.cpp)
    elseif(feature STREQUAL "normalization")
        set(component_source UnicodeNormalizationComponent.cpp)
    else()
        set(component_source UnicodeGraphemeComponent.cpp)
    endif()
    set_target_properties(litrity_unicode_${feature} PROPERTIES POSITION_INDEPENDENT_CODE ON)
    add_library(litrity_unicode_${feature}_component STATIC "${LITRITY_CORE_SOURCE_DIR}/sources/${component_source}")
    target_link_libraries(litrity_unicode_${feature}_component PRIVATE litrity_unicode_${feature})
    target_compile_features(litrity_unicode_${feature}_component PRIVATE cxx_std_23)
    set_target_properties(litrity_unicode_${feature}_component PROPERTIES
        CXX_EXTENSIONS OFF CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN YES
        OUTPUT_NAME litrity_unicode_${feature}_component)
    if(MSVC)
        target_compile_options(litrity_unicode_${feature}_component PRIVATE /W4 /permissive- /utf-8)
    endif()
endforeach()
# Shared standard runtime support is compiled once for compiler and Unicode consumers.
add_library(litrity_runtime_support STATIC
    "${LITRITY_CORE_SOURCE_DIR}/Cpp/MemoryDomain.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Cpp/StringValue.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Runtime/FloatingEnvironment.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Runtime/ForeignCall.cpp")
target_include_directories(litrity_runtime_support PUBLIC "$<BUILD_INTERFACE:${LITRITY_CORE_SOURCE_DIR}>")
target_compile_features(litrity_runtime_support PUBLIC cxx_std_23)
set_target_properties(litrity_runtime_support PROPERTIES CXX_EXTENSIONS OFF)
if(MSVC)
    target_compile_options(litrity_runtime_support PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(litrity_runtime_support PRIVATE ${litrity_warning_options})
endif()

add_library(litrity_unicode_components STATIC "${LITRITY_CORE_SOURCE_DIR}/Runtime/UnicodeComponents.cpp")
target_include_directories(litrity_unicode_components PUBLIC "$<BUILD_INTERFACE:${LITRITY_CORE_SOURCE_DIR}>")
target_compile_features(litrity_unicode_components PUBLIC cxx_std_23)
set_target_properties(litrity_unicode_components PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(litrity_unicode_components PRIVATE
    litrity_runtime_support litrity_unicode_casing_component litrity_unicode_normalization_component litrity_unicode_grapheme_component)
if(MSVC)
    target_compile_options(litrity_unicode_components PRIVATE /W4 /permissive- /utf-8)
endif()

# Optional connection helpers. Neither the compiler nor basic Native runtime
# links these; the CP949 mapping is a second, separately selected component.
add_library(litrity_text_codec STATIC "${LITRITY_CORE_SOURCE_DIR}/Interop/TextCodec.cpp")
add_library(litrity_text_cp949 STATIC "${LITRITY_CORE_SOURCE_DIR}/Interop/Cp949Codec.cpp")
foreach(text_target IN ITEMS litrity_text_codec litrity_text_cp949)
    target_include_directories(${text_target} PUBLIC "${LITRITY_CORE_SOURCE_DIR}")
    target_compile_features(${text_target} PUBLIC cxx_std_23)
    set_target_properties(${text_target} PROPERTIES CXX_EXTENSIONS OFF)
    if(MSVC)
        target_compile_options(${text_target} PRIVATE /W4 /permissive- /utf-8)
    else()
        target_compile_options(${text_target} PRIVATE ${litrity_warning_options})
    endif()
endforeach()

# Bounded JSON supports CLI, connection metadata and editor tooling without editor state.
add_library(litrity_json STATIC "${LITRITY_CORE_SOURCE_DIR}/Support/Json.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Support/ProgramInvocation.cpp")
target_include_directories(litrity_json PUBLIC "$<BUILD_INTERFACE:${LITRITY_CORE_SOURCE_DIR}>")
target_compile_features(litrity_json PUBLIC cxx_std_23)
if(MSVC)
    target_compile_options(litrity_json PRIVATE /W4 /WX /permissive-)
else()
    target_compile_options(litrity_json PRIVATE ${litrity_warning_options} ${litrity_warnings_as_errors})
endif()

include("${LITRITY_CORE_SOURCE_DIR}/cmake/CppSourceAssets.cmake")

add_library(litrity_compiler STATIC
    "${litrity_cpp_asset_source}"
    "${LITRITY_CORE_SOURCE_DIR}/Cpp/SourceBundle.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Support/Sha256.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Cpp/CppEmitter.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Cpp/CppExports.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Cpp/LibraryEmitter.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Cpp/LibraryCAbi.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Cpp/LibraryCAbiShapes.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Cpp/LibraryCApiTable.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Cpp/LibraryTypes.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Cpp/LibraryNominals.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Cpp/LibraryAggregates.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Bytecode/BytecodeFile.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Bytecode/BytecodeGenerator.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Bytecode/ConcurrencyLowering.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Bytecode/ConcurrencyEncoding.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Bytecode/ConcurrencyVerification.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Bytecode/SuspensionVerification.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Bytecode/BytecodeLinkInterface.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Bytecode/BytecodeLinker.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Bytecode/BytecodeProjectPartitioner.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Bytecode/BytecodePublicMetadata.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Bytecode/BytecodeVerifier.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/Compiler.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/PublicInterface.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Runtime/TypeSchema.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Runtime/StandardLibrary/CollationData.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Runtime/StandardLibrary/TimeZoneData.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Runtime/HostOwnership.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Interop/HostSignature.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/Diagnostics.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/Lexer.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/Parser.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/Project.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/SemanticAnalyzer.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/BorrowAnalysis.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/ConcurrencyAnalysis.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/SuspensionAnalysis.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/ConcurrencyLowering.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/GlobalBorrowAnalysis.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/ReferenceArgumentVerification.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/HostDestinationVerification.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/GlobalBorrowVerification.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/StringLowering.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/NumericLowering.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/TryMathLowering.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/LibraryTypes.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/ClosedNumericLowering.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/ComplexLowering.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/C99NumericLowering.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/NumericTextLowering.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/IntegerConversionLowering.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/FileStreamLowering.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/ClosedTextLowering.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/SystemLibraryLowering.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/ArrayAlgorithmLowering.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/ArrayTransferLowering.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/StringLiteral.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/SourceManager.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/Token.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/TypedIR.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/TypedIRVerifier.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/LocalBorrowVerification.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Diagnostics/DiagnosticRegistry.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Runtime/HostObjects.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Runtime/RuntimeAllocator.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Runtime/RuntimeMemoryResource.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Interop/NativeHeaderCheck.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Interop/NativeDeclarations.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Interop/PreparedNativeHeader.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Interop/NativeConnection.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Interop/NativeBindings.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Interop/NativeCall.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Interop/StaticNativeProviders.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Interop/NativeTextStorage.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Interop/NativeReferenceStorage.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Interop/NativeBufferStorage.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/NativeImports.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/NativeLowering.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/VM/VirtualMachine.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/VM/ExecutionState.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/VM/ExecutionRequirements.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/VM/WorkerSnapshot.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/VM/HostValueTypes.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/VM/HostCall.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/VM/Value.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/VM/ContainerStorage.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/VM/Quickening.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Interop/HostBindingDescriptor.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/HostProjectBindings.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/HostLowering.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Compiler/HostExecution.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Bytecode/HostImportEncoding.cpp"
)

# Separate VM concurrency components. Native task support carries its
# own archive members compiled with the generated product's runtime policy;
# synchronous Native products do not pull those members into their image.
add_library(litrity_concurrency STATIC
    "${LITRITY_CORE_SOURCE_DIR}/Concurrency/OperationControl.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Concurrency/WorkQueue.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Concurrency/StructuredScheduler.cpp")
target_link_libraries(litrity_concurrency PUBLIC Threads::Threads)
target_include_directories(litrity_concurrency PUBLIC "$<BUILD_INTERFACE:${LITRITY_CORE_SOURCE_DIR}>")
target_compile_features(litrity_concurrency PUBLIC cxx_std_23)
set_target_properties(litrity_concurrency PROPERTIES CXX_EXTENSIONS OFF)
if(MSVC)
    target_compile_options(litrity_concurrency PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(litrity_concurrency PRIVATE ${litrity_warning_options})
endif()

target_include_directories(litrity_compiler
    PUBLIC
        "$<BUILD_INTERFACE:${LITRITY_CORE_SOURCE_DIR}>"
)

target_compile_features(litrity_compiler PUBLIC cxx_std_23)
target_link_libraries(litrity_compiler PRIVATE litrity_runtime_support litrity_unicode_components litrity_unicode_grapheme litrity_unicode_normalization litrity_concurrency Threads::Threads)
add_dependencies(litrity_compiler litrity_unicode_casing_component litrity_unicode_normalization_component
    litrity_unicode_grapheme_component)
set_target_properties(litrity_compiler PROPERTIES CXX_EXTENSIONS OFF)

if(MSVC)
    target_compile_options(litrity_compiler PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(litrity_compiler PRIVATE ${litrity_warning_options})
endif()


add_executable(litrity
    "${LITRITY_CORE_SOURCE_DIR}/CLI/Main.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/CLI/DiagnosticOutput.cpp"
)
target_sources(litrity PRIVATE "${LITRITY_CORE_SOURCE_DIR}/CLI/EntryPoint.cpp")
set(LITRITY_NATIVE_PROVIDER_SOURCE "" CACHE FILEPATH "Private statically linked native provider table source")
if(LITRITY_NATIVE_PROVIDER_SOURCE)
    target_sources(litrity PRIVATE "${LITRITY_NATIVE_PROVIDER_SOURCE}")
else()
    target_sources(litrity PRIVATE "${LITRITY_CORE_SOURCE_DIR}/CLI/NativeProviders.cpp")
endif()
target_link_libraries(litrity PRIVATE litrity_compiler)
target_sources(litrity PRIVATE "${LITRITY_CORE_SOURCE_DIR}/CLI/ArgumentFile.cpp")
target_sources(litrity PRIVATE "${LITRITY_CORE_SOURCE_DIR}/CLI/AutomaticBuild.cpp")
target_sources(litrity PRIVATE "${LITRITY_CORE_SOURCE_DIR}/CLI/BuildCache.cpp")
target_link_libraries(litrity PRIVATE litrity_json)
target_compile_features(litrity PRIVATE cxx_std_23)
set_target_properties(litrity PROPERTIES CXX_EXTENSIONS OFF)


install(TARGETS litrity
    RUNTIME DESTINATION bin
    COMPONENT compiler)
install(FILES "${LITRITY_CORE_SOURCE_DIR}/licenses/unicode.txt"
    DESTINATION share/litrity/notices
    RENAME unicode-license.txt
    COMPONENT compiler)
install(FILES "${LITRITY_CORE_SOURCE_DIR}/licenses/tzdata.txt"
    DESTINATION share/litrity/notices
    COMPONENT compiler)
include("${LITRITY_CORE_SOURCE_DIR}/cmake/BundleProvenance.cmake")

if(MSVC)
    target_compile_options(litrity PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(litrity PRIVATE ${litrity_warning_options})
endif()

target_link_libraries(litrity_compiler PRIVATE litrity_json)

# Process-free preparation stages. Optional CMake orchestration, rather than
# this C++23 executable, invokes the selected external compiler and linker.
add_library(litrity_native_preparation STATIC EXCLUDE_FROM_ALL
    "${LITRITY_CORE_SOURCE_DIR}/Interop/NativePreparation.cpp")
target_link_libraries(litrity_native_preparation PRIVATE litrity_compiler litrity_json)
target_include_directories(litrity_native_preparation PUBLIC "${LITRITY_CORE_SOURCE_DIR}")
target_compile_features(litrity_native_preparation PUBLIC cxx_std_23)
if(MSVC)
    target_compile_options(litrity_native_preparation PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(litrity_native_preparation PRIVATE ${litrity_warning_options})
endif()
add_executable(litrity_native_build EXCLUDE_FROM_ALL
    "${LITRITY_CORE_SOURCE_DIR}/Build/NativeBuildMain.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/Build/NativeBuildPlan.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/CLI/DiagnosticOutput.cpp"
    "${LITRITY_CORE_SOURCE_DIR}/CLI/ArgumentFile.cpp")
target_link_libraries(litrity_native_build PRIVATE litrity_native_preparation litrity_compiler litrity_json)
target_compile_features(litrity_native_build PRIVATE cxx_std_23)
if(MSVC)
    target_compile_options(litrity_native_build PRIVATE /W4 /WX /permissive- /utf-8)
else()
    target_compile_options(litrity_native_build PRIVATE ${litrity_warning_options} ${litrity_warnings_as_errors})
endif()

if(MSVC)
    # Allow long project and dependency paths in the CLI and its preparation tool.
    foreach(tool IN ITEMS litrity litrity_native_build)
        target_sources(${tool} PRIVATE "${LITRITY_CORE_SOURCE_DIR}/cmake/LongPaths.manifest")
    endforeach()
endif()

include("${LITRITY_CORE_SOURCE_DIR}/cmake/PortableClosure.cmake")
include("${LITRITY_CORE_SOURCE_DIR}/cmake/NativeProject.cmake")
set(LITRITY_PROJECT "" CACHE FILEPATH "Optional Litrity project to prepare, compile and link automatically")
if(LITRITY_PROJECT)
    litrity_add_project(NAME litrity_project PROJECT "${LITRITY_PROJECT}")
endif()
include("${LITRITY_CORE_SOURCE_DIR}/cmake/BuildSupport.cmake")
