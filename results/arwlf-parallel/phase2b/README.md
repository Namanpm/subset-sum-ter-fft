# Phase 2b: DuckDB pilot (8 cells) and the hardware bound

Root `n108_s0x1001_a0` (`results/root-queue-generalization/snapshots/n108_s0x1001_a0.snap`,
SHA-256 `63fc31e8...c161`). Two measurements:

1. DuckDB pilot. The root's exact three-way join, written in SQL and run by
   DuckDB on a declared 8-cell sample: 3 repeats x 1, 8 and 24 threads = 9
   runs. All 9 were checked exact against frozen ARWLF and K2. This is a
   pilot on 8 of the 4,096 microproblems, not the 64-cell paper sample and
   not the full root.
2. Hardware bound. Peak memory bandwidth and peak AVX2 64-bit integer
   throughput of this host, with the Phase 2/3 processor order
   (`ter_hw_roofline`).

The 64-cell DuckDB campaign has not been run.

## Provenance

- Runner, checker and roofline: commit `f4cd8e6`, clean tree at configure
  (`git_dirty_at_configure` 0), MSVC 19.52 Release, `TER_PHASE2B=ON`,
  `TER_NATIVE_OPT=ON`, `build-phase2b-msvc`. `executable_sha256`: runner
  `7294f769...0c2a`, checker `45bc0821...c6a9`, roofline `7926f1a5...3faf`.
- Export: `ter_duckdb_export` at commit `72e9d98` (clean), format
  `ter_duckdb_root_v2`, `pilot_cells8_export/manifest.txt`; dataset SHA-256
  `b82f55ea...8083`. The export format did not change in `f4cd8e6`; the
  runner and checker re-hash every table against the manifest.
- Like the `.snap` files, `q.csv`, `x.csv` and `y.csv` (about 66 MB) are not
  committed. Running `ter_duckdb_export --cells=8` at `72e9d98` on the same
  snapshot regenerates them, and their SHA-256 values are in `manifest.txt`.
  `cells.csv` and `manifest.txt` are committed.
- DuckDB CLI v2.0.1 (Cyanoptera) `8d78114e90`, the WinGet `DuckDB.cli`
  package, fed the SQL script on stdin. `threads` = 1, 8 or 24,
  `memory_limit` 13,107 MiB (80 % of the 16,384 MiB process-job cap),
  spilling disabled, `preserve_insertion_order` false.
- Host: 8 P and 16 E logical processors, 32,213 MiB RAM, AC power in every
  guard sample of both runs. Process affinity: 1 thread `13`; 8 threads
  `13,12,23,22,11,10,1,0`; 24 threads the same 8 P, then `21..14,9..2`.
- Both runs were made under `ter2_root/scripts/bench_guard.ps1 -SuspendHeavy`
  as Administrator. Guard logs: `bench_guard_phase2b*.csv` (pilot) and
  `bench_guard_roofline*.csv` (roofline). For the roofline the guard pattern
  was extended to `ter_hw_roofline` (see the note at the end).

## 1. DuckDB pilot

Sample: `phase2::select_strata` with 8 cells, which is the same declared
rule as `ter_arwlf_parallel_baselines_bench --cells=8` (SplitMix64 seed
`0x20261213`, `splitmix64_block8_v1`). Cells `71, 906, 1362, 1754, 2208,
3050, 3570, 3775`. Tables q 455,840, x 861,929 and y 861,925 rows; 49,112,801,188
logical pairs. Cost proxy: sample mean 466,780,160 against the whole-root
mean 467,287,300.7 (ratio 0.9989).

Command (after `Remove-Item Env:AI_AGENT`):

```
ter_duckdb_root_bench.exe --export-dir=results/arwlf-parallel/phase2b/pilot_cells8_export
  --out=results/arwlf-parallel/phase2b/pilot_cells8.jsonl --run=phase2b-pilot-cells8 --shuffle=20261213
```

`--repeats` was not given, so the default of 3 applied (`repeats_planned` 3).
The lock was taken at 2026-12-24 19:46:05 UTC. The first record was written
at 19:56:55 and the last at 20:28:15 (42 min in total).

Plan. Every run log records `EXPLAIN (FORMAT JSON)` before the timed query
(`pilot_cells8.jsonl.work/run_r*_t*.log`, `@plan`). There is one hash join
on `u = fam AND target_p = p`, with y as the build side, probed by the
projected `(a, b, u, target_p)` of x joined with (cells joined with q).

Results (`pilot_cells8.jsonl`, checked in `pilot_cells8_check.jsonl`):

| Threads | Query wall s (repeat 0 / 1 / 2) | Median | Spread | Load ms | CPU / wall | Peak WS MiB |
|---|---|---|---|---|---|---|
| 1  | 649.1 / 637.8 / 637.3 | 637.8 | 1.9 % | 235-246 | 0.99-1.00 | 142-143 |
| 8  | 100.7 / 100.4 / 100.5 | 100.5 | 0.3 % | 119-121 | 6.88-6.92 | 149-150 |
| 24 | 99.6 / 99.9 / 101.3   | 99.9  | 1.7 % | 119-121 | 6.83-6.91 | 150-151 |

- Wall is the join only (`CREATE TABLE out AS ...`, DuckDB `.timer`). Load
  (four `read_csv`) and export are recorded separately and are under 0.25 s.
- 24 threads is no faster than 8: in both settings DuckDB kept about 6.9
  processors busy (`process_cpu_utilization`). The cause has not been
  investigated, and no DuckDB operator profile was collected.
- Every run returned 0 triples. The output file is empty, so its hash is the
  empty-file SHA-256 `e3b0c442...b855`.
- The guard recorded a foreign load of 1.3 to 3.3 cores from 19:52 to
  19:55 UTC (`svchost`, `SrTasks`, `MsMpEng`). It falls inside repeat 0 at
  1 thread, the slowest run (649.1 s, 1.8 % above the other two). Over the
  pilot window the mean foreign load was 0.53 cores, and free memory was
  always at least 11.6 GiB.

Exactness (`ter_duckdb_root_check`, run 2026-12-25, 346.7 s, exit 0):

```
ter_duckdb_root_check.exe --snapshot=results/root-queue-generalization/snapshots/n108_s0x1001_a0.snap
  --export-dir=results/arwlf-parallel/phase2b/pilot_cells8_export
  --runs=results/arwlf-parallel/phase2b/pilot_cells8.jsonl
  --out=results/arwlf-parallel/phase2b/pilot_cells8_check.jsonl
```

`9 of 9 runs exact (complete campaign); reference triples 0, residue 0`.
- Every export row was re-read against the snapshot.
- Frozen serial ARWLF has all 14 digest fields zero on these 8 cells, and
  frozen K2 agrees (`k2_crosscheck` true).
- Limitation: the reference has no triples, so this pilot shows only that
  DuckDB reports neither extra nor missing triples on these cells. The
  matching of real triples is covered by the n=72 planted campaign in
  `ter_duckdb_root_cli_tests`, which passed at `f4cd8e6` on 2026-12-25
  (3/3 Phase 2b tests).

Per-pair rate, with ARWLF from the Phase 2 sweep (64 cells, 393,469,505,453
logical pairs; `../phase2/n108_s0x1001_phase2.jsonl`). The two samples
differ: DuckDB is projected to 64 cells by the logical-pair ratio
(8.0115). This is a projection, not a measurement.

| Threads | DuckDB G pairs/s (8 cells) | DuckDB projected to 64 cells, s | ARWLF 64 cells, median s | ARWLF G pairs/s | Projected ratio |
|---|---|---|---|---|---|
| 1  | 0.077 | 5,110 | 53.6 | 7.34  | about 95x  |
| 8  | 0.489 | 805   | 7.5  | 52.2  | about 107x |
| 24 | 0.492 | 800   | 4.8  | 82.7  | about 168x |

Earlier attempts, kept for the record (no JSONL rows):
- `pilot_cells8_stopped_20261224.work`: stopped by the author after 72 min
  in the query.
- `pilot_cells8_stopped2_20261224.work`: stopped after about 2 h 44 min,
  unfinished. Binaries were at `72e9d98`. That SQL let DuckDB join y on
  family alone and test the key equality as a FILTER over every
  family-matched candidate triple, about 5 x 10^15 for these cells
  (`pilot_cells8_explain/explain_old_new.log`, the EXPLAIN of the old and
  the new SQL on the same tables). Commit `f4cd8e6` rewrites the join so
  that the key is part of the hash-join condition.

## 2. Hardware bound

```
ter_hw_roofline.exe --out=results/arwlf-parallel/phase2b/hw_roofline.jsonl
```

Defaults: 7 timed 1,000 ms windows per (kernel, threads) after one discarded
warm-up window. Three 512 MiB arrays, about 40x the 36 MiB L3. Workers are
pinned in the Phase 2/3 order (recorded per row in `cpus`). STREAM byte
convention: read 8 B, copy 16 B and add 24 B per element, without the
write-allocate read. `alu` runs 12 independent ymm `vpaddq`/`vpxor` chains
and counts 64-bit lane operations. 2026-12-25 07:17:37 to 07:21:47 UTC,
259.5 s.

Median (best) over 7 windows, GB/s (10^9 B/s) and G lane-ops/s:

| Threads | read | copy | add | alu |
|---|---|---|---|---|
| 1  | 24.6 (25.2) | 20.8 (21.1) | 23.5 (23.9) | 29.3 (29.3) |
| 2  | 43.0 (43.4) | 30.5 (30.6) | 34.7 (34.8) | 58.3 (58.4) |
| 4  | 67.3 (67.6) | 39.1 (39.4) | 45.8 (45.9) | 113.1 (113.1) |
| 8  | 82.0 (82.3) | 42.1 (42.3) | 49.5 (49.7) | 221.8 (222.1) |
| 12 | 83.3 (83.6) | 41.7 (42.0) | 48.9 (49.2) | 274.8 (275.3) |
| 16 | 84.5 (84.7) | 41.6 (42.2) | 48.6 (49.3) | 318.4 (318.7) |
| 20 | 84.1 (84.7) | 41.2 (41.6) | 47.7 (48.2) | 414.8 (416.1) |
| 24 | 91.2 (91.8) | 44.1 (44.2) | 53.0 (53.5) | 473.3 (483.1) |

- Bandwidth saturates on the 8 P-cores. Read rises from 82.0 GB/s (8
  threads) to 91.2 GB/s (24), copy and add by about 5-7 %.
- AVX2 throughput keeps scaling: 29.3 G lane-ops/s on one P-core, 221.8 on
  8 P-cores (7.57x), 473.3 on all 24.
- Spread (max - min over the 7 windows, divided by the median) is at most
  4.8 %, except copy at 1 thread (7.6 %) and add at 24 threads (6.4 %).
- The foreign load during the run averaged 1.81 cores, with a maximum of
  3.6 (mostly `AWCC` at about 1 core, plus Task Manager). That is above the
  pilot's 0.53. The 24-thread rows share every processor with it, so treat
  them as lower bounds.

What the bound says:
- One pass over the whole 837,470,872-byte snapshot file takes at least
  9.2 ms at the 24-thread read peak, and 34.0 ms at the 1-thread peak.
  ARWLF takes 290.2 s on the full root at 24 threads and 3,413.9 s at 1
  thread (Phase 3). Streaming the input once is therefore under 10^-4 of
  ARWLF's time: ARWLF is not bound by reading its input.
- ARWLF's fraction of the AVX2 peak needs the number of instructions per
  pair, which has not been measured. No SIMD-efficiency figure is claimed.

## Note: guard pattern

Before this run, `bench_guard.ps1` matched benchmark processes by
`^ter_arwlf_(campaign|whole_root)$|^ter_.*_bench$|^duckdb$`.
`ter_hw_roofline` did not match, so the guard would only have logged it
(no priority, working-set lock or protection of CPU 13). The pattern now
also includes `^ter_hw_roofline$`. The guard log shows the roofline as the
benchmark in each of the 38 samples taken while it ran (07:17:33 to
07:21:43 UTC). The guard was started with `-MaxIntervals 80`, so it kept
logging an idle machine after that and then stopped itself.
