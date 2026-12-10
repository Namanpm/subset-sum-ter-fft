# `ter2_root/tests/`

**What it is.** CTest suites for the TER² root line.

**Purpose in the repository.** Differential and exactness tests of the frozen backends, the campaign library, snapshot I/O, the whole-root run, the staged solve, the hash-join baseline and the parallel ARWLF driver, using the brute-force oracle in `ter_synthetic_root.hpp`. The first 61 registered tests come from here and the top-level `tests/`; `ter_arwlf_parallel_tests` (synthetic) and `ter_arwlf_parallel_anchor` (n=72 snapshot, SKIPPED without it) are registered in addition; both passed in Release (full suite 63/63, 2026-12-08) and under MSVC ASan in Debug (2026-12-09) before the 2026-12-09 audit follow-up (PHASE_PLANS.txt); on the current code both pass in Release (2026-12-09), ASan not yet rerun.

**Files directly in this folder:** 16 (besides this README).  
Repository-wide status of every file: [`LEGACY_MAP.md`](../../LEGACY_MAP.md).
