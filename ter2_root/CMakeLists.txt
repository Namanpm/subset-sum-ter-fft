# TER^2 L1 -> L0 root backends: K2, K2_WIDE, QUEUE_DENSE, ARWLF (+ dispatcher),
# the ARWLF regime campaign, and their tests.  See README.md.
#
#   frozen/     the 29 SHA-256-pinned backend sources (frozen_root_backends.sha256);
#               never edited, only rebuilt.
#   campaign/   benchmark harnesses, snapshot capture, host helpers.
#   tests/      differential tests of the backends and of the campaign library.
#   scripts/    campaign driver, plan, summarizer, freeze checker.
#   retired/    closed experiments, not built (see retired/README.md).
#
# Executables land next to the top-level ones (<build>/<config>/), so paths such
# as build-full/Release/ter_arwlf_campaign.exe do not depend on this layout.

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

# Confines AVX2 instruction selection to one translation unit (directory-scoped,
# so it is applied here, where every user of these sources is defined).
function(ter_enable_avx2_translation_unit source)
    if(MSVC)
        set_source_files_properties(
            ${source}
            PROPERTIES COMPILE_OPTIONS "/arch:AVX2"
        )
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        set_source_files_properties(
            ${source}
            PROPERTIES COMPILE_OPTIONS "-mavx2"
        )
    endif()
endfunction()

ter_enable_avx2_translation_unit(frozen/ter_microreport8_kernels_avx2.cpp)
ter_enable_avx2_translation_unit(frozen/ter_translated_tag_locator_avx2.cpp)
ter_enable_avx2_translation_unit(frozen/ter_radix13_locator_avx2.cpp)
ter_enable_avx2_translation_unit(frozen/ter_arwlf_avx2.cpp)
# The packed consumer's hardware route needs BMI2 (PEXT/PDEP) as well.  MSVC's
# /arch:AVX2 already targets BMI2; GCC/Clang need it named.
if(MSVC)
    ter_enable_avx2_translation_unit(frozen/ter_radix13_packed_bmi2.cpp)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(
        frozen/ter_radix13_packed_bmi2.cpp
        PROPERTIES COMPILE_OPTIONS "-mavx2;-mbmi2"
    )
endif()

# The frozen backend sources, compiled once.  Interprocedural optimization stays
# off for everything here: link-time code generation could inline a function
# compiled for AVX2 into a portably compiled caller.
add_library(
    ter2_frozen
    STATIC
    frozen/ter_root_generalization_workload.cpp
    frozen/ter_root_snapshot.cpp
    frozen/ter_root_queue_kernels.cpp
    frozen/ter_root_capture_adapter.cpp
    frozen/ter_radix13_locator.cpp
    frozen/ter_radix13_locator_avx2.cpp
    frozen/ter_radix13_packed.cpp
    frozen/ter_radix13_packed_bmi2.cpp
    frozen/ter_translated_tag_dataset.cpp
    frozen/ter_translated_tag_locator.cpp
    frozen/ter_translated_tag_locator_avx2.cpp
    frozen/ter_microreport8_dataset.cpp
    frozen/ter_microreport8_kernels_avx2.cpp
    frozen/ter_a64_chqr.cpp
    frozen/ter_arwlf.cpp
    frozen/ter_arwlf_avx2.cpp
)
target_link_libraries(ter2_frozen PUBLIC ter_t0)
target_include_directories(ter2_frozen PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/frozen")
ter_enable_strict_warnings(ter2_frozen)

# One executable per entry; every target links the frozen library.
function(ter2_executable target)
    add_executable(${target} ${ARGN})
    target_link_libraries(${target} PRIVATE ter2_frozen)
    target_include_directories(
        ${target}
        PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/campaign"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests"
    )
    target_compile_definitions(
        ${target}
        PRIVATE
        TER_CONFIGURE_TIME_COMMIT="${TER_CONFIGURE_TIME_COMMIT}"
        TER_CONFIGURE_TIME_DIRTY=${TER_CONFIGURE_TIME_DIRTY}
    )
    ter_enable_strict_warnings(${target})
    if(WIN32)
        target_link_libraries(${target} PRIVATE psapi)
    endif()
endfunction()

# --- campaign and harnesses ---------------------------------------------------
ter2_executable(ter_arwlf_campaign campaign/ter_arwlf_campaign_main.cpp campaign/ter_arwlf_campaign.cpp)
ter2_executable(ter_arwlf_bench campaign/ter_arwlf_bench.cpp)
ter2_executable(ter_root_snapshot_capture campaign/ter_root_snapshot_capture.cpp)

# --- tests ------------------------------------------------------------------------
function(ter2_test target)
    ter2_executable(${target} ${ARGN})
    add_test(NAME ${target} COMMAND ${target})
endfunction()

ter2_test(ter_arwlf_tests tests/ter_arwlf_tests.cpp)
ter2_test(ter_arwlf_campaign_tests tests/ter_arwlf_campaign_tests.cpp campaign/ter_arwlf_campaign.cpp)
ter2_test(ter_a64_chqr_tests tests/ter_a64_chqr_tests.cpp)
ter2_test(ter_root_queue_generalization_tests tests/ter_root_queue_generalization_tests.cpp)
ter2_test(ter_root_snapshot_tests tests/ter_root_snapshot_tests.cpp)
ter2_test(ter_microreport8_tests tests/microreport8_tests.cpp)
ter2_test(ter_translated_tag_tests tests/translated_tag_locator_tests.cpp)
ter2_test(ter_radix13_tests tests/radix13_locator_tests.cpp)
ter2_test(ter_radix13_packed_tests tests/radix13_packed_tests.cpp)

# Planted-target (positive-output) tests on the authentic n=108 0x1001 root.
# The snapshot is ~0.8 GB and not versioned; without it the test reports
# SKIPPED (exit 77), never a silent pass.  Runs for minutes and peaks near 4 GiB.
ter2_executable(ter_arwlf_planted_tests tests/ter_arwlf_planted_tests.cpp campaign/ter_arwlf_campaign.cpp)
add_test(NAME ter_arwlf_planted_tests
         COMMAND ter_arwlf_planted_tests
                 "${PROJECT_SOURCE_DIR}/results/root-queue-generalization/snapshots/n108_s0x1001_a0.snap")
set_tests_properties(ter_arwlf_planted_tests PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 3600)
# The same checks on the small n=72 anchor (no high key bits; fast enough for ASan).
add_test(NAME ter_arwlf_planted_tests_n72
         COMMAND ter_arwlf_planted_tests
                 "${PROJECT_SOURCE_DIR}/results/root-queue-generalization/snapshots/n72_anchor.snap")
set_tests_properties(ter_arwlf_planted_tests_n72 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 3600)

# Whole-root runner (ARWLF_WHOLE_ROOT.md) and its tests on the n=72 anchor root.
ter2_executable(ter_arwlf_whole_root campaign/ter_arwlf_whole_root_main.cpp campaign/ter_arwlf_whole_root.cpp
                campaign/ter_arwlf_campaign.cpp)
ter2_executable(ter_arwlf_whole_root_tests tests/ter_arwlf_whole_root_tests.cpp campaign/ter_arwlf_whole_root.cpp
                campaign/ter_arwlf_campaign.cpp)
add_test(NAME ter_arwlf_whole_root_tests
         COMMAND ter_arwlf_whole_root_tests
                 "${PROJECT_SOURCE_DIR}/results/root-queue-generalization/snapshots/n72_anchor.snap")
set_tests_properties(ter_arwlf_whole_root_tests PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 3600)

# Parallel ARWLF driver (PHASE_PLANS.txt, Phase 1): new files only; every
# microproblem runs through the frozen run_arwlf unchanged.  Warnings are
# errors in the two new translation units (/WX, -Werror) on top of the strict
# set; the older campaign sources linked into the test keep their settings.
set_source_files_properties(
    campaign/ter_arwlf_parallel.cpp
    campaign/ter_arwlf_parallel_bench_main.cpp
    tests/ter_arwlf_parallel_tests.cpp
    PROPERTIES COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/WX,-Werror>"
)
add_library(ter_arwlf_parallel STATIC campaign/ter_arwlf_parallel.cpp)
target_link_libraries(ter_arwlf_parallel PUBLIC ter2_frozen Threads::Threads)
target_include_directories(ter_arwlf_parallel PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/campaign")
ter_enable_strict_warnings(ter_arwlf_parallel)
if(WIN32)
    target_link_libraries(ter_arwlf_parallel PUBLIC psapi)
endif()
ter2_executable(ter_arwlf_parallel_tests tests/ter_arwlf_parallel_tests.cpp campaign/ter_arwlf_whole_root.cpp
                campaign/ter_arwlf_campaign.cpp)
target_link_libraries(ter_arwlf_parallel_tests PRIVATE ter_arwlf_parallel)
# Two entries: the synthetic suite passes or fails on its own on a clean
# checkout; only the authentic anchor is SKIPPED (77) without the snapshot.
add_test(NAME ter_arwlf_parallel_tests COMMAND ter_arwlf_parallel_tests)
set_tests_properties(ter_arwlf_parallel_tests PROPERTIES TIMEOUT 3600)
add_test(NAME ter_arwlf_parallel_anchor
         COMMAND ter_arwlf_parallel_tests
                 "${PROJECT_SOURCE_DIR}/results/root-queue-generalization/snapshots/n72_anchor.snap")
set_tests_properties(ter_arwlf_parallel_anchor PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 3600)
# Phase 1b benchmark: frozen serial vs the parallel driver on one snapshot.
ter2_executable(ter_arwlf_parallel_bench campaign/ter_arwlf_parallel_bench_main.cpp campaign/ter_arwlf_campaign.cpp)
target_link_libraries(ter_arwlf_parallel_bench PRIVATE ter_arwlf_parallel)

# Full TER attempts with the frozen root backends (ARWLF_FULL_SOLVE.md): the per-attempt root stage plus
# the solver's own witness verification, and its differential tests against the classic solver.
add_library(ter_arwlf_solve STATIC campaign/ter_arwlf_solve.cpp campaign/ter_arwlf_whole_root.cpp)
target_link_libraries(ter_arwlf_solve PUBLIC ter_arwlf_parallel)
ter_enable_strict_warnings(ter_arwlf_solve)
ter2_executable(ter_arwlf_solve_attempt campaign/ter_arwlf_solve_attempt_main.cpp)
ter2_executable(ter_arwlf_solve_tests tests/ter_arwlf_solve_tests.cpp)
target_link_libraries(ter_arwlf_solve_attempt PRIVATE ter_arwlf_solve)
target_link_libraries(ter_arwlf_solve_tests PRIVATE ter_arwlf_solve)
add_test(NAME ter_arwlf_solve_tests
         COMMAND ter_arwlf_solve_tests "${CMAKE_CURRENT_BINARY_DIR}/solve_tests_scratch")
set_tests_properties(ter_arwlf_solve_tests PROPERTIES TIMEOUT 3600)
# Phase 4a (PHASE_PLANS.txt): the parallel ARWLF driver as the attempt's root
# pass. Warnings are errors in the wrapper and its shared serial runner.
set_source_files_properties(
    campaign/ter_arwlf_solve.cpp
    campaign/ter_arwlf_whole_root.cpp
    campaign/ter_arwlf_solve_attempt_main.cpp
    tests/ter_arwlf_solve_tests.cpp
    PROPERTIES COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/WX,-Werror>"
)
add_test(NAME ter_arwlf_solve_cli_tests
         COMMAND ${CMAKE_COMMAND}
                 "-DTEST_CAPTURE=$<TARGET_FILE:ter_root_snapshot_capture>"
                 "-DTEST_SOLVE=$<TARGET_FILE:ter_arwlf_solve_attempt>"
                 "-DTEST_SCRATCH=${CMAKE_CURRENT_BINARY_DIR}/solve_cli_scratch"
                 "-DTEST_ROOT=${PROJECT_SOURCE_DIR}"
                 -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/ter_arwlf_solve_cli_tests.cmake"
         CONFIGURATIONS Release)
set_tests_properties(ter_arwlf_solve_cli_tests PROPERTIES SKIP_REGULAR_EXPRESSION "SKIPPED:" TIMEOUT 600)

# Independent scalar hash-join baseline; frozen sources remain unchanged.
add_library(ter_hash_join_root STATIC campaign/ter_hash_join_root.cpp)
target_link_libraries(ter_hash_join_root PUBLIC ter2_frozen)
target_include_directories(ter_hash_join_root PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/campaign")
ter_enable_strict_warnings(ter_hash_join_root)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(ter_hash_join_root PRIVATE -fno-tree-vectorize)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(ter_hash_join_root PRIVATE -fno-vectorize -fno-slp-vectorize)
endif()
ter2_test(ter_hash_join_tests tests/ter_hash_join_tests.cpp)
target_link_libraries(ter_hash_join_tests PRIVATE ter_hash_join_root)
set_tests_properties(ter_hash_join_tests PROPERTIES TIMEOUT 120)
ter2_executable(ter_hash_join_bench campaign/ter_hash_join_bench.cpp campaign/ter_arwlf_campaign.cpp)
target_link_libraries(ter_hash_join_bench PRIVATE ter_hash_join_root)
add_test(NAME ter_hash_join_cli_tests
         COMMAND ${CMAKE_COMMAND}
                 "-DTEST_EXE=$<TARGET_FILE:ter_hash_join_bench>"
                 "-DTEST_SCRATCH=${CMAKE_CURRENT_BINARY_DIR}/hash_join_cli_scratch"
                 -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/ter_hash_join_cli_tests.cmake")
set_tests_properties(ter_hash_join_cli_tests PROPERTIES TIMEOUT 30)

# Fails if any frozen source differs from its recorded SHA-256 (FROZEN_ROOT_BACKENDS.md).
add_test(NAME ter_frozen_root_backends
         COMMAND ${CMAKE_COMMAND} -DROOT=${PROJECT_SOURCE_DIR}
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_frozen_root_backends.cmake)

option(TER_PHASE2 "Build the pinned JPDC Phase 2 comparisons" OFF)
if(TER_PHASE2)
    include(cmake/Phase2Dependencies.cmake)
    if(MINGW)
        # Expose the Windows 10 CPU-set API used by ter_bench_host.hpp.
        target_compile_definitions(ter_arwlf_parallel PUBLIC _WIN32_WINNT=0x0A00)
    endif()
    function(phase2_strict target)
        target_compile_options(${target} PRIVATE "$<IF:$<CXX_COMPILER_ID:MSVC>,/WX,-Werror>")
    endfunction()
    ter2_test(ter_arwlf_phase2_sample_tests tests/ter_phase2_sample_tests.cpp campaign/ter_phase2_sample.cpp)
    phase2_strict(ter_arwlf_phase2_sample_tests)
    add_library(ter_parallel_baselines STATIC campaign/ter_parallel_baselines.cpp
        campaign/ter_phase2_sample.cpp campaign/ter_abseil_join.cpp campaign/ter_ips2ra_join.cpp)
    target_link_libraries(ter_parallel_baselines PUBLIC ter_hash_join_root ter_arwlf_parallel
        PRIVATE absl::flat_hash_map ter_ips2ra)
    ter_enable_strict_warnings(ter_parallel_baselines)
    phase2_strict(ter_parallel_baselines)
    if(WIN32)
        set_target_properties(tbb PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
    endif()
    ter2_test(ter_ips2ra_sort_tests tests/ter_ips2ra_sort_tests.cpp)
    target_link_libraries(ter_ips2ra_sort_tests PRIVATE ter_parallel_baselines)
    phase2_strict(ter_ips2ra_sort_tests)
    ter2_test(ter_arwlf_parallel_baselines_tests tests/ter_parallel_baselines_tests.cpp
        campaign/ter_arwlf_campaign.cpp)
    target_link_libraries(ter_arwlf_parallel_baselines_tests PRIVATE ter_parallel_baselines)
    set_source_files_properties(tests/ter_parallel_baselines_tests.cpp PROPERTIES
        COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/WX,-Werror>")
    set(phase2_anchor "${PROJECT_SOURCE_DIR}/results/root-queue-generalization/snapshots/n72_anchor.snap")
    add_test(NAME ter_arwlf_parallel_baselines_anchor COMMAND ter_arwlf_parallel_baselines_tests "${phase2_anchor}")
    set_tests_properties(ter_arwlf_parallel_baselines_anchor PROPERTIES SKIP_RETURN_CODE 77)
    set_tests_properties(ter_ips2ra_sort_tests ter_arwlf_parallel_baselines_tests
        ter_arwlf_parallel_baselines_anchor PROPERTIES TIMEOUT 60)
    ter2_executable(ter_arwlf_parallel_baselines_bench campaign/ter_arwlf_parallel_baselines_bench_main.cpp)
    phase2_strict(ter_arwlf_parallel_baselines_bench)
    target_link_libraries(ter_arwlf_parallel_baselines_bench PRIVATE ter_parallel_baselines)
    target_compile_definitions(ter_arwlf_parallel_baselines_bench PRIVATE
        TER_PHASE2_BUILD="$<CONFIG>"
        TER_ABSL_REV="${TER_ABSL_REV}" TER_TBB_REV="${TER_TBB_REV}" TER_IPS_REV="${TER_IPS_REV}"
        TER_IPS_PATCH="${TER_IPS_PATCH}")
    if(WIN32)
        target_link_libraries(ter_arwlf_parallel_baselines_bench PRIVATE bcrypt)
        find_package(Python3 REQUIRED COMPONENTS Interpreter)
        add_test(NAME ter_arwlf_parallel_baselines_cli_tests
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/ter_parallel_baselines_cli_tests.py"
                "$<TARGET_FILE:ter_arwlf_parallel_baselines_bench>" "${phase2_anchor}"
            CONFIGURATIONS Release)
        set_tests_properties(ter_arwlf_parallel_baselines_cli_tests PROPERTIES
            SKIP_RETURN_CODE 77 TIMEOUT 180)
    endif()

    # JPDC Phase 5 (PHASE_PLANS.txt): synthetic non-TER three-list joins through
    # the same Phase 2 adapters.  New targets only; warnings are errors.
    ter2_test(ter_arwlf_generality_tests tests/ter_arwlf_generality_tests.cpp campaign/ter_phase5_workload.cpp)
    target_link_libraries(ter_arwlf_generality_tests PRIVATE ter_parallel_baselines)
    phase2_strict(ter_arwlf_generality_tests)
    set_tests_properties(ter_arwlf_generality_tests PROPERTIES TIMEOUT 120)
    ter2_executable(ter_arwlf_generality_bench campaign/ter_arwlf_generality_bench_main.cpp
        campaign/ter_phase5_workload.cpp)
    phase2_strict(ter_arwlf_generality_bench)
    target_link_libraries(ter_arwlf_generality_bench PRIVATE ter_parallel_baselines)
    target_compile_definitions(ter_arwlf_generality_bench PRIVATE
        TER_PHASE5_BUILD="$<CONFIG>"
        TER_ABSL_REV="${TER_ABSL_REV}" TER_TBB_REV="${TER_TBB_REV}" TER_IPS_REV="${TER_IPS_REV}"
        TER_IPS_PATCH="${TER_IPS_PATCH}")
    if(WIN32)
        target_link_libraries(ter_arwlf_generality_bench PRIVATE bcrypt)
        add_test(NAME ter_arwlf_generality_cli_tests
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/ter_arwlf_generality_cli_tests.py"
                "$<TARGET_FILE:ter_arwlf_generality_bench>"
            CONFIGURATIONS Release)
        set_tests_properties(ter_arwlf_generality_cli_tests PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
    endif()
endif()

# JPDC Phase 2b (PHASE_PLANS.txt): DuckDB on the Phase 2 sample.  New targets
# only; no build-time dependency (the runner launches an installed duckdb.exe).
# Independent of TER_PHASE2, so it needs none of the pinned Phase 2 archives.
option(TER_PHASE2B "Build the JPDC Phase 2b DuckDB comparison (Windows)" OFF)
if(TER_PHASE2B)
    if(NOT WIN32)
        message(FATAL_ERROR "TER_PHASE2B requires Windows (CPU sets, BCrypt SHA-256, process affinity)")
    endif()
    add_library(ter_duckdb_root STATIC campaign/ter_duckdb_root.cpp campaign/ter_phase2_sample.cpp
        campaign/ter_arwlf_campaign.cpp)
    target_link_libraries(ter_duckdb_root PUBLIC ter_arwlf_parallel bcrypt)
    target_include_directories(ter_duckdb_root PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/campaign")
    ter_enable_strict_warnings(ter_duckdb_root)
    target_compile_options(ter_duckdb_root PRIVATE "$<IF:$<CXX_COMPILER_ID:MSVC>,/WX,-Werror>")
    foreach(phase2b_target ter_duckdb_export ter_duckdb_root_bench ter_duckdb_root_check)
        string(REPLACE "ter_duckdb_" "" phase2b_stem "${phase2b_target}")
        ter2_executable(${phase2b_target} campaign/ter_duckdb_${phase2b_stem}_main.cpp)
        target_link_libraries(${phase2b_target} PRIVATE ter_duckdb_root)
        target_compile_options(${phase2b_target} PRIVATE "$<IF:$<CXX_COMPILER_ID:MSVC>,/WX,-Werror>")
        target_compile_definitions(${phase2b_target} PRIVATE TER_PHASE2B_BUILD="$<CONFIG>")
    endforeach()
    # Hardware bound: peak memory bandwidth and AVX2 integer throughput.
    ter2_executable(ter_hw_roofline campaign/ter_hw_roofline_main.cpp)
    target_link_libraries(ter_hw_roofline PRIVATE ter_duckdb_root)
    target_compile_options(ter_hw_roofline PRIVATE "$<IF:$<CXX_COMPILER_ID:MSVC>,/WX,-Werror>")
    target_compile_definitions(ter_hw_roofline PRIVATE TER_PHASE2B_BUILD="$<CONFIG>")
    # Library tests (no snapshot): completeness rule, export hashes, and the
    # join SQL run by the installed DuckDB against a brute-force oracle.
    ter2_test(ter_duckdb_root_tests tests/ter_duckdb_root_tests.cpp)
    target_link_libraries(ter_duckdb_root_tests PRIVATE ter_duckdb_root)
    target_compile_options(ter_duckdb_root_tests PRIVATE "$<IF:$<CXX_COMPILER_ID:MSVC>,/WX,-Werror>")
    # Export, run and check on the n=72 smoke, plus refusals and --resume.
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME ter_duckdb_root_cli_tests
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/ter_duckdb_root_cli_tests.py"
            "$<TARGET_FILE:ter_duckdb_export>" "$<TARGET_FILE:ter_duckdb_root_bench>"
            "$<TARGET_FILE:ter_duckdb_root_check>"
            "${PROJECT_SOURCE_DIR}/results/root-queue-generalization/snapshots/n72_anchor.snap"
        CONFIGURATIONS Release)
    set_tests_properties(ter_duckdb_root_tests ter_duckdb_root_cli_tests PROPERTIES SKIP_RETURN_CODE 77)
    set_tests_properties(ter_duckdb_root_tests PROPERTIES TIMEOUT 120)
    set_tests_properties(ter_duckdb_root_cli_tests PROPERTIES TIMEOUT 300)
endif()
