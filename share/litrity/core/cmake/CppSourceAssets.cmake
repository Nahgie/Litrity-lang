include("${LITRITY_CORE_SOURCE_DIR}/cmake/CppRuntimeSources.cmake")

# The source bundle is ordinary checked-in C++23. Building the product does not
# run a generator or need Python, the test checkout or data-generation inputs.
set(litrity_cpp_asset_source "${LITRITY_CORE_SOURCE_DIR}/Cpp/SourceAssets.generated.cpp")
