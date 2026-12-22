# Optional paper comparisons. No downloads in the standard offline build.
include(FetchContent)
set(TER_PHASE2_ARCHIVES "" CACHE PATH "Directory of pinned abseil.tar.gz, tbb-v2021.12.0.tar.gz, ips2ra.tar.gz")
function(phase2_source name archive url hash)
    if(TER_PHASE2_ARCHIVES)
        get_filename_component(url "${TER_PHASE2_ARCHIVES}/${archive}.tar.gz" ABSOLUTE BASE_DIR "${PROJECT_SOURCE_DIR}")
    endif()
    # ARGN: an optional PATCH_COMMAND applying a documented donor patch (cmake/patches).
    FetchContent_Declare(${name} URL "${url}" URL_HASH "SHA256=${hash}"
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE TIMEOUT 60 SOURCE_SUBDIR ter_no_auto_build ${ARGN})
    FetchContent_MakeAvailable(${name})
    set(${name}_SOURCE_DIR "${${name}_SOURCE_DIR}" PARENT_SCOPE)
    set(${name}_BINARY_DIR "${${name}_BINARY_DIR}" PARENT_SCOPE)
endfunction()

set(TER_ABSL_REV 20250127.1)
# 2022.1's GNU configuration uses /dev/null for both input and output
# in an assembler probe. Native MinGW rejects that probe on Windows.
set(TER_TBB_REV v2021.12.0)
set(TER_IPS_REV ef3407632348f58a6ab75832a749cde99f3b9ad8)
phase2_source(abseil abseil "https://codeload.github.com/abseil/abseil-cpp/tar.gz/${TER_ABSL_REV}"
    b396401fd29e2e679cace77867481d388c807671dc2acc602a0259eeb79b7811)
phase2_source(onetbb tbb-${TER_TBB_REV} "https://codeload.github.com/uxlfoundation/oneTBB/tar.gz/${TER_TBB_REV}"
    c7bb7aa69c254d91b8f0041a71c5bcc3936acb64408a1719aec0b2b7639dd84f)
# The archive hash pins the unmodified donor. The patch (stripe-boundary check
# and std::vector<bool> race in parallelGetLevels) is documented in its script.
set(TER_IPS_PATCH ef34076-stripe-boundary)
phase2_source(ips2ra ips2ra "https://codeload.github.com/ips4o/ips2ra/tar.gz/${TER_IPS_REV}"
    a4129b17d2ed5ab0c51c3b59880ad3ed99f7c30c4bfe353e53ca1545eb34310d
    PATCH_COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_LIST_DIR}/patches/ips2ra_ef34076.cmake")

set(ABSL_BUILD_TESTING OFF)
set(ABSL_PROPAGATE_CXX_STD ON)
set(ABSL_ENABLE_INSTALL OFF)
set(ABSL_USE_SYSTEM_INCLUDES ON)
add_subdirectory("${abseil_SOURCE_DIR}" "${abseil_BINARY_DIR}" EXCLUDE_FROM_ALL)
# oneTBB requires only CMake 3.5, which leaves CMP0077 OLD: its option()
# calls would replace the settings below with their ON defaults.
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
set(TBB_TEST OFF)
set(TBB_EXAMPLES OFF)
set(TBB_STRICT OFF)
set(TBBMALLOC_BUILD OFF)
add_subdirectory("${onetbb_SOURCE_DIR}" "${onetbb_BINARY_DIR}" EXCLUDE_FROM_ALL)
# Upstream assumes GCC's libatomic and -march=native. Use its exact
# header-only implementation with the platform's thread and atomic runtime.
add_library(ter_ips2ra INTERFACE)
target_include_directories(ter_ips2ra SYSTEM INTERFACE "${ips2ra_SOURCE_DIR}/include"
    "${onetbb_SOURCE_DIR}/include")
target_link_libraries(ter_ips2ra INTERFACE Threads::Threads TBB::tbb)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_link_libraries(ter_ips2ra INTERFACE atomic)
endif()
