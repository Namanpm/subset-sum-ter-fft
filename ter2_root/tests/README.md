# `ter2_root/tests/`

**What it is.** CTest suites for the TER² root line.

**Purpose in the repository.** Differential and exactness tests of the frozen backends, the campaign library, snapshot I/O, the whole-root run, the staged solve, the hash-join baseline and the parallel ARWLF driver, using the brute-force oracle in `ter_synthetic_root.hpp`. The first 61 registered tests come from here and the top-level `tests/`; `ter_arwlf_parallel_tests` (synthetic) and `ter_arwlf_parallel_anchor` (n=72 snapshot, SKIPPED without it) are registered in addition; both passed in Release (full suite 63/63, 2026-12-08) and under MSVC ASan in Debug (2026-12-09) before the 2026-12-09 audit follow-up (PHASE_PLANS.txt); on the current code both pass in Release (2026-12-09), ASan not yet rerun.

## JPDC Phase 2

The default build has no external Phase 2 dependencies. On the Windows
reference host with AC power, AVX2 and Python 3, use these commands after
checking that the repository-root `bench.lock` is absent. Run from the
repository root. Keep the paper sweep separate from these Release tests.

```powershell
cmake -S . -B build-phase2 -DTER_NATIVE_OPT=ON -DTER_PHASE2=ON
cmake --build build-phase2 --config Release --parallel --target ter_arwlf_phase2_sample_tests ter_ips2ra_sort_tests ter_arwlf_parallel_baselines_tests ter_arwlf_parallel_baselines_bench ter_hash_join_tests
ctest --test-dir build-phase2 -C Release --output-on-failure -R '^(ter_frozen_root_backends|ter_hash_join_tests|ter_arwlf_phase2_sample_tests|ter_ips2ra_sort_tests|ter_arwlf_parallel_baselines_.*)$'
```

For a single-configuration generator add `-DCMAKE_BUILD_TYPE=Release`.
The optional `TER_PHASE2_ARCHIVES` directory holds `abseil.tar.gz`,
`tbb-v2021.12.0.tar.gz` and `ips2ra.tar.gz`. Local archives and downloads
use the same SHA-256 checks. No system installation is required.

| Entry | What it verifies |
|---|---|
| `ter_arwlf_phase2_sample_tests` | Fixed SplitMix64 sequence, all strata, refusal of altered cells and CPU group policy. No root computation. |
| `ter_ips2ra_sort_tests` | Genuine sorter, 1, 4, 8 and 24 workers, duplicate keys, posting identities, pin and budget failures, and stripe-sorted but globally unsorted input (the donor bug fixed by `cmake/patches/ips2ra_ef34076.cmake`). |
| `ter_arwlf_parallel_baselines_tests` | Independent two-word cubic arithmetic, low-25-bit K2 candidate and full-key native digests, final witness multiplicity, carry, empty cases and refusal paths. |
| `ter_arwlf_parallel_baselines_anchor` | Five n=72 cells including one planted positive. Serial K2, scalar oracle and full-key reference must agree on final witnesses. |
| `ter_arwlf_parallel_baselines_cli_tests` | Windows Release. Uses only the n=72 anchor and 24 cells. Checks all five methods at 1, 8 and 24 threads, mode separation, fixed shuffle, CPU placement, JSONL, refusals, and `--resume` of a cut campaign (same order and digests; partial rows and complete campaigns refused). |

The two snapshot tests report skip 77 if the anchor is missing. The CLI
test also skips when the benchmark exits 5 (not the reference host: no AC
power, no usable AVX2, or CPU 13 not the favored P-core). The CLI
uses `--smoke` to require the SHA-256 of the n=72 anchor. It writes to a
temporary directory. Smoke timings are excluded from paper evidence.

**Measurement limits.** Worker build time for the original hash join is
unavailable and reported as null. Its validation (once per run) and build cost stay
inside wall time. IPS2Ra worker time sums the separate sort and merge
phases by assigned CPU. The 10 ms working-set sampler can miss short peaks;
the OS process peak working set (which includes setup and earlier calls) is
checked after every measurement too. The memory setting checks planned
storage, rejects excessive observed working sets, and is a hard ceiling on
committed memory (a process job object): an allocation past it fails
instead of paging. An allocation failure inside an IPS2Ra collective ends
the process (the donor cannot cancel a collective); only complete verified
repeats are ever written, and `--resume` continues after the last one. AC is
sampled every 10 ms during each measurement.

## JPDC Phase 5 (generality)

Synthetic non-TER joins `Q + X == Y (mod 2^w)`, built with the Phase 2
configuration above (`-DTER_PHASE2=ON`). With the repository-root
`bench.lock` absent, from the repository root:

```powershell
cmake --build build-phase2 --config Release --parallel --target ter_arwlf_generality_tests ter_arwlf_generality_bench
ctest --test-dir build-phase2 -C Release --output-on-failure -R '^(ter_frozen_root_backends|ter_arwlf_generality_.*)$'
```

| Entry | What it verifies |
|---|---|
| `ter_arwlf_generality_tests` | No snapshot. On all four regimes at smoke scale, serial frozen ARWLF (AVX2 and scalar sweeps, sweep kind checked) and ARWLF, IPS2Ra and Abseil through `phase2::run` at 1, 3 and 8 threads, in digest and witness mode, against an independent whole-value oracle: all 14 digest fields and the sorted witness multiset, with planted multiplicities, 2^w wraps and near misses. The oracle is checked against a cubic brute force; generator determinism and laws, the join authority, the pinned paper specs and spec refusals are tested too. |
| `ter_arwlf_generality_cli_tests` | Windows Release, smoke scale only. All four regimes at 1, 8 and 24 threads: CPU placement, P order, schema (keys unique ignoring case), exactness, equal digests, both passes written, fixed shuffle, refusals, and `--resume` of a cut campaign. Skip 77 off the reference host. |

For a host restricted to CPU 13, run the CLI test directly with
`python ter2_root/tests/ter_arwlf_generality_cli_tests.py build-phase2-msvc/ter_arwlf_generality_bench.exe --single-core`
(adjust the executable path for your build). This selects the one-worker
matrix. The default CTest still exercises all three thread counts.

The CLI pins smoke instance hashes, outputs and whole-value multiplicities.
Resume checks the file tail before setup. For a partial campaign it checks
the writer's field order, session boundaries, instance and build metadata,
schedule, pins, worker totals and digest. It rejects incomplete, duplicated,
reordered or mismatched rows without modifying the file. Timing and memory
checks establish internal consistency but cannot verify historical readings.

The harness releases the group directories and copies of the Y values after
recording multiplicities. It retains the fixed bitmaps and frees the original
whole-value lists after validation. Before each pass it subtracts
current private commit, including the live reference, from the job ceiling.
The unchanged Phase 2 layout still requires digit padding.

## JPDC Phase 2b (DuckDB)

Windows only; uses the installed DuckDB CLI (never installs it). With the
repository-root `bench.lock` absent, from the repository root:

```powershell
cmake -S . -B build-phase2b-msvc -G Ninja -DCMAKE_BUILD_TYPE=Release -DTER_NATIVE_OPT=ON -DTER_PHASE2B=ON
cmake --build build-phase2b-msvc --parallel --target ter_duckdb_export ter_duckdb_root_bench ter_duckdb_root_check ter_duckdb_root_tests
ctest --test-dir build-phase2b-msvc -C Release --output-on-failure -R '^(ter_frozen_root_backends|ter_duckdb_root_.*)$'
```

| Entry | What it verifies |
|---|---|
| `ter_duckdb_root_tests` | No snapshot. The checker's complete-campaign rule, export table hashes and the dataset id, and the join SQL run by DuckDB against a brute-force oracle in the unpacked (k, h) form: W=58, H=5 (n=108 geometry) and W=41, H=0, with both carries, the packed 2^(W+H) wrap, kappa, duplicates and near misses. Skip 77 only without DuckDB. |
| `ter_duckdb_root_cli_tests` | Release. n=72 smoke only: plain and planted campaigns exported, run at 1 and 8 threads and checked exact; a changed table, an incomplete campaign, a misnamed `--duckdb` refused; `--resume` of a cut campaign keeps the run order and passes the checker. Skip 77 off the reference host or without DuckDB. |

**Files directly in this folder:** 25 (besides this README).
Repository-wide status of every file: [`LEGACY_MAP.md`](../../LEGACY_MAP.md).
