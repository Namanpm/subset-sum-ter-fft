# Phase 5: generality on synthetic non-TER three-list joins

The exact join Q[a] + X[b] == Y[c] (mod 2^w) on four synthetic regimes, with
no TER instance, parent or attempt. |Q| = 2^12, |X| = |Y| = 2^21, 256
planted triples plus carry-chain specials per regime. Three methods (ARWLF,
IPS2Ra sort-merge, Abseil hash join) x 3 thread groups (1, 8, 24) x 2 passes
(digest, witness) x 3 repeats = 54 records per regime, 216 in all. Every
record is `Completed` and `exact: true`. Each pass covers the full grid: all
4,096 cells, 8,589,934,592 logical pairs. No sampling.

Result, by median wall time at the same thread count:

- sparse and moderate: ARWLF is fastest. IPS2Ra takes 8.4-17.7x ARWLF's
  time and Abseil 4.0-7.2x.
- dense (67.1 million outputs): ARWLF is fastest, but the gap narrows.
  IPS2Ra takes 2.3-3.4x and Abseil 2.0-3.4x.
- skewed (equal-key runs of up to 256 in X and Y): ARWLF is slowest at every
  thread count and in both passes. Abseil takes 0.57-0.61x ARWLF's time and
  IPS2Ra 0.71-0.77x. The records and the frozen source point to one loop in
  ARWLF's AVX2 sweep (see "Skewed" below); no profile was taken.

## Provenance

- Commit `78cbfe7`, clean tree at configure (`git_dirty_at_configure` 0).
  MSVC 19.52 (`195237032`) Release with `TER_NATIVE_OPT`, `build-phase2-msvc`.
  `executable_sha256` `2e97da9c...6559`, the same in all 216 records.
- Abseil 20250127.1; IPS2Ra `ef34076` with patch `ef34076-stripe-boundary`;
  oneTBB v2021.12.0.
- One process and one session per regime (`session_first_repeat` 0 in every
  record; nothing was resumed). Run IDs `phase5-sparse`, `phase5-moderate`,
  `phase5-dense` and `phase5-skewed`.
- Timeline, 2026-12-31 UTC. "Process seen" is the guard's first sample
  listing the benchmark process. The reference and checks run between that
  sample and the first record.

| Regime | Process seen | First record | Last record |
|---|---|---|---|
| sparse | 12:10:08 | 12:10:12 | 12:25:21 |
| moderate | 12:25:22 | 12:25:30 | 12:40:52 |
| dense | 12:40:56 | 12:41:38 | 13:02:45 |
| skewed | 13:02:47 | 13:03:50 | 13:16:10 |

  12:10:08 to 13:16:10 is 66 min in total. The plan estimated 1.3-1.6 h.
- Host: 8 P and 16 E logical processors, 32,213 MiB RAM.
  - The main thread was on CPU 13 in every record.
  - Every worker started and ended on its requested CPU (the harness checks
    each record).
  - The 8-thread group was always the 8 P processors and the 24-thread group
    all 24. After CPU 13, the order comes from Windows' ranking at process
    start, so it differs between regimes (it is fixed within each one):
    - sparse and skewed: 8 = `13,12,23,22,11,10,1,0`, 24 = those, then
      `21..14,9..2`;
    - moderate: 8 = `13,22,11,10,1,0,12,23`, 24 = those, then `21..14,9..2`;
    - dense: 8 = `13,12,22,11,10,1,0,23`, 24 = those, then
      `21..18,9..2,17..14`.
- ARWLF schedule: Steal, grain 1, steal_batches 8. IPS2Ra and Abseil claim
  batches dynamically through the unchanged Phase 2 adapters (`phase2::run`).
- Memory ceiling 16,384 MiB (process job). Process peak working set: 990.5,
  893.4, 2,720.4 and 1,070.8 MiB (sparse, moderate, dense, skewed).
- Command, run once per regime in the order sparse, moderate, dense, skewed:

```
ter_arwlf_generality_bench.exe --regime=REGIME --out=results/arwlf-parallel/phase5/REGIME.jsonl
  --run=phase5-REGIME --threads=1,8,24 --repeats=3 --shuffle=20261229
```

  The same shell first rebuilt and ran CTest on `ter_frozen_root_backends`,
  `ter_arwlf_generality_tests` and `ter_arwlf_generality_cli_tests`. All
  three passed in 26.5 s.
- Run under `ter2_root/scripts/bench_guard.ps1 -SuspendHeavy` as
  Administrator. Guard logs: `bench_guard_phase5.csv` and
  `bench_guard_phase5_cores.csv`.

## Instances

Each instance comes from one SplitMix64 stream (`splitmix64_phase5_v1`). The
specs are fixed in `phase5::spec` and pinned by `ter_arwlf_generality_tests`.
The rules are in PHASE_PLANS.txt, Phase 5.

| | sparse | moderate | dense | skewed |
|---|---:|---:|---:|---:|
| w (W, high bits) | 64 (58, 0) | 36 (30, 0) | 40 (34, 0) | 69 (58, 5) |
| value law | uniform | uniform | top cluster, R = 27 | uniform, equal-key runs 1-256 in X, Y |
| seed | 0x5001 | 0x5002 | 0x5003 | 0x5004 |
| instance_hash | 0x87a04a0c7c8573e9 | 0xa679251e0889f22b | 0x8e27b2b17103eb8d | 0x2660a76aa8d7e2c5 |
| planted combinations (with specials) | 263 | 261 | 261 | 264 |
| planted witnesses | 263 | 261 | 261 | 3,295 |
| near misses (all absent) | 8 | 6 | 6 | 9 |
| expected random matches | 0.00098 | 262,144 | 67,108,864 | 0.000031 |
| outputs (exact triples) | 300 | 262,783 | 67,071,827 | 3,345 |
| outputs per logical pair | 3.49e-8 | 3.06e-5 | 7.81e-3 | 3.89e-7 |
| largest multiplicity Q / X / Y | 2 / 6 / 1 | 2 / 4 / 2 | 2 / 4 / 3 | 4 / 256 / 256 |
| ARWLF packets per pair | 0.244 | 0.245 | 0.244 | 0.161 |
| nonempty Y leaves | 514,526 | 514,511 | 514,879 | 308,640 |
| X overflow blocks (all families) | 0 | 0 | 0 | 61,703 |

The frozen dispatcher admits ARWLF only at <= 1/16 packets per pair. It would
not have chosen ARWLF for any of these instances; Phase 5 runs it anyway. The
TER Phase 2 sample has about 13 X entries per leaf; these regimes have about
4.

## Correctness

- References, once per regime before any timed run, all passed: serial frozen
  ARWLF (a counting pass, then a collecting pass) took 6.5, 7.4, 41.0 and
  59.6 s. Checks against it:
  - its digest equals the join authority's on its witnesses;
  - every witness is exact on whole values and unique;
  - every planted combination is present and every near miss absent;
  - an independent whole-value spot oracle on 16 Q entries (8 planted, 8
    drawn) agrees with the reference restricted to those entries. It found
    8, 1,023, 261,468 and 39 witnesses.
- Every timed record equals the reference in all 14 digest fields. Every
  witness pass also equals it in the sorted witness multiset, duplicates
  included. The harness also checks, per record:
  - pins, cells and units (4,096), logical pairs and worker accounting;
  - for ARWLF: AVX2, and full_hits == triples <= fast_hits <= projected_hits.
- Re-checked from the JSONL files:
  - each (method, threads, pass) holds exactly repeats 0, 1 and 2;
  - the 14-field digest is identical across all 54 records of each regime,
    with residue sums `0xf5deab253fe4369`, `0xd5376c3da2d2201d`,
    `0x512d87557f2db086` and `0xff5207228d11b3d9`;
  - witness_count equals the output count in every witness record;
  - AC was on at the start and end of every record.

## Wall time (seconds), median of 3 (min-max)

The witness pass counts, then replays the work that counted witnesses to
collect them. ARWLF replays each call; the baselines use the Phase 2 rule.
It takes 1.6-2.2x the digest pass outside dense, and 2.3-7.4x in dense.

### sparse

| Method | Pass | 1 thread | 8 P | 24 all |
|---|---|---:|---:|---:|
| ARWLF | digest | 3.261 (3.220-3.269) | 0.514 (0.505-0.574) | 0.374 (0.349-0.395) |
| ARWLF | witness | 6.594 (6.541-6.723) | 1.112 (1.104-1.368) | 0.610 (0.602-0.610) |
| IPS2Ra sort-merge | digest | 57.57 (57.50-57.81) | 8.443 (8.003-9.040) | 3.816 (3.791-3.894) |
| IPS2Ra sort-merge | witness | 114.55 (114.42-115.07) | 15.50 (15.38-16.33) | 6.146 (6.144-6.288) |
| Abseil hash join | digest | 23.42 (23.37-23.47) | 3.257 (3.202-3.361) | 1.596 (1.548-1.606) |
| Abseil hash join | witness | 46.75 (46.70-47.06) | 6.238 (6.215-6.308) | 2.668 (2.641-2.671) |

### moderate

| Method | Pass | 1 thread | 8 P | 24 all |
|---|---|---:|---:|---:|
| ARWLF | digest | 3.667 (3.609-3.668) | 0.569 (0.545-0.581) | 0.388 (0.352-0.388) |
| ARWLF | witness | 7.510 (7.458-7.511) | 1.262 (1.261-1.294) | 0.814 (0.810-0.820) |
| IPS2Ra sort-merge | digest | 57.62 (57.61-57.86) | 8.014 (7.976-8.143) | 3.586 (3.539-3.614) |
| IPS2Ra sort-merge | witness | 114.48 (114.45-114.61) | 16.10 (15.99-16.37) | 6.873 (6.864-7.010) |
| Abseil hash join | digest | 23.70 (23.44-23.71) | 3.295 (3.290-3.344) | 1.607 (1.596-1.624) |
| Abseil hash join | witness | 47.50 (47.01-49.01) | 6.623 (6.609-6.816) | 3.241 (3.221-3.254) |

### dense

| Method | Pass | 1 thread | 8 P | 24 all |
|---|---|---:|---:|---:|
| ARWLF | digest | 12.44 (12.38-12.59) | 1.722 (1.717-1.741) | 1.022 (1.012-1.024) |
| ARWLF | witness | 41.46 (41.44-41.52) | 7.573 (7.556-7.628) | 5.363 (5.298-5.436) |
| IPS2Ra sort-merge | digest | 40.80 (40.38-40.90) | 5.647 (5.639-5.728) | 2.505 (2.445-2.563) |
| IPS2Ra sort-merge | witness | 94.25 (94.24-95.38) | 24.53 (24.35-24.86) | 18.10 (18.08-18.17) |
| Abseil hash join | digest | 34.61 (34.20-34.71) | 4.969 (4.845-4.984) | 2.497 (2.493-2.505) |
| Abseil hash join | witness | 82.15 (81.96-82.90) | 23.58 (23.46-23.67) | 18.37 (18.16-18.40) |

### skewed

| Method | Pass | 1 thread | 8 P | 24 all |
|---|---|---:|---:|---:|
| ARWLF | digest | 29.83 (29.82-30.05) | 4.334 (4.126-4.347) | 2.016 (2.003-2.031) |
| ARWLF | witness | 60.12 (59.90-60.21) | 7.933 (7.933-7.973) | 3.600 (3.551-3.626) |
| IPS2Ra sort-merge | digest | 21.61 (21.51-21.62) | 3.215 (3.199-3.233) | 1.549 (1.542-1.582) |
| IPS2Ra sort-merge | witness | 43.18 (43.11-43.29) | 6.130 (6.097-6.159) | 2.543 (2.538-2.545) |
| Abseil hash join | digest | 17.12 (17.08-17.14) | 2.506 (2.500-2.539) | 1.184 (1.183-1.189) |
| Abseil hash join | witness | 34.24 (34.14-34.33) | 4.833 (4.803-4.896) | 2.044 (2.038-2.089) |

## Median time relative to ARWLF at the same thread count

Above 1.00x, ARWLF is faster; below 1.00x, the baseline is faster.

| Regime | Pass | IPS2Ra 1 | IPS2Ra 8 | IPS2Ra 24 | Abseil 1 | Abseil 8 | Abseil 24 |
|---|---|---:|---:|---:|---:|---:|---:|
| sparse | digest | 17.65x | 16.42x | 10.22x | 7.18x | 6.33x | 4.27x |
| sparse | witness | 17.37x | 13.94x | 10.08x | 7.09x | 5.61x | 4.38x |
| moderate | digest | 15.71x | 14.09x | 9.24x | 6.46x | 5.79x | 4.14x |
| moderate | witness | 15.24x | 12.75x | 8.44x | 6.33x | 5.25x | 3.98x |
| dense | digest | 3.28x | 3.28x | 2.45x | 2.78x | 2.89x | 2.44x |
| dense | witness | 2.27x | 3.24x | 3.38x | 1.98x | 3.11x | 3.43x |
| skewed | digest | 0.72x | 0.74x | 0.77x | 0.57x | 0.58x | 0.59x |
| skewed | witness | 0.72x | 0.77x | 0.71x | 0.57x | 0.61x | 0.57x |

## Speedup over each method's own 1-thread median

| Regime | Pass | ARWLF 8 | ARWLF 24 | IPS2Ra 8 | IPS2Ra 24 | Abseil 8 | Abseil 24 |
|---|---|---:|---:|---:|---:|---:|---:|
| sparse | digest | 6.34 | 8.73 | 6.82 | 15.09 | 7.19 | 14.68 |
| sparse | witness | 5.93 | 10.81 | 7.39 | 18.64 | 7.49 | 17.52 |
| moderate | digest | 6.45 | 9.45 | 7.19 | 16.07 | 7.19 | 14.75 |
| moderate | witness | 5.95 | 9.22 | 7.11 | 16.66 | 7.17 | 14.66 |
| dense | digest | 7.22 | 12.16 | 7.22 | 16.29 | 6.97 | 13.86 |
| dense | witness | 5.47 | 7.73 | 3.84 | 5.21 | 3.48 | 4.47 |
| skewed | digest | 6.88 | 14.80 | 6.72 | 13.95 | 6.83 | 14.45 |
| skewed | witness | 7.58 | 16.70 | 7.04 | 16.98 | 7.08 | 16.75 |

At 24 threads, ARWLF scales less than the baselines in sparse and moderate,
where a whole pass lasts 0.35-0.82 s.

- The driver makes 1 call at 1 thread, 32-39 at 8 and 107-140 at 24. Each
  call's frozen cache builds the Q, X and Y families of its own cells.
- ARWLF's summed build time (sparse digest, medians) rises from 0.061 s at 1
  thread to 1.856 s at 24.
- Its summed worker time rises from 3.261 s to 8.297 s. The build accounts
  for 1.80 s of that rise. E cores and shared bandwidth plausibly account for
  much of the rest; they were not measured separately.
- Where each call does more work (skewed), ARWLF scales 14.8x on the digest
  pass, like the baselines.

## Dense: output volume and the witness merge

In dense, ARWLF's filter passes 124,093,690 lanes per pass (sparse: 1,736),
and every pass resolves 67,071,827 exact triples. ARWLF costs 5.90 ns per row
at 1 thread (sparse: 1.55 ns).

The baselines' witness pass also sorts their whole output on the calling
thread inside `wall_ms`; `merge_ms` records that time. The ARWLF driver sorts
per thread and k-way merges. Medians in seconds, run / merge:

| Method | 1 thread | 8 P | 24 all |
|---|---:|---:|---:|
| ARWLF | 41.23 / 0.204 | 5.637 / 1.897 | 2.897 / 2.425 |
| IPS2Ra sort-merge | 80.75 / 13.51 | 11.25 / 13.25 | 4.796 / 13.28 |
| Abseil hash join | 68.63 / 13.50 | 10.31 / 13.31 | 5.071 / 13.27 |

On `run_ms` alone, ARWLF is 1.66-2.00x faster than IPS2Ra and 1.66-1.83x
faster than Abseil at 1, 8 and 24 threads. On `wall_ms` it is 1.98-3.43x
faster. The single-threaded merge is also why the baselines' dense witness
pass scales only 3.5-5.2x.

## Skewed: why ARWLF is slower (supported, not profiled)

ARWLF's time per row jumps on this regime, even though it tests fewer rows
than sparse:

- ARWLF tests 1,412,953,169 rows per pass: 1,264,189,440 main rows plus
  148,763,729 overflow rows. Sparse tests 2,107,498,496.
- At 1 thread on the digest pass that costs 29.83 s, or 21.1 ns per row
  (sparse: 1.55 ns).
- The cause is not build time (0.057 s), the filter (1,453 survivors) or the
  parallel driver: the serial frozen reference is just as slow (59.6 s for
  two passes).

The frozen source accounts for the rest. In `ter2_root/frozen/ter_arwlf_avx2.cpp`
(`sweep_rows`, lines 198-227), the overflow loop runs once per target Y leaf.
It visits every 16-lane overflow block of X_t, and only then reads the
matching Q leaf, which is almost always empty:

- X leaves with more than 16 entries produce overflow blocks. The equal-key
  runs create 61,703 of them; the other three regimes have none.
- Visits per pass = nonempty Y leaves x overflow blocks = 308,640 x 61,703 =
  1.904e10. The sum over the 64 x 64 cells factorizes, because each X family
  meets every Y family once.
- With about 64 Q entries per family over 8,192 leaves, a visited block meets
  64 / 8,192 = 0.0078 Q entries on average. Predicted overflow rows:
  1.904e10 x 64 / 8,192 = 1.488e8. Recorded: 148,763,729.
- Suppose the main rows cost what they do in sparse (1.264e9 x 1.55 ns = 1.96
  s). The other 27.9 s is then about 1.46 ns per visit.

So the cost here scales with Y leaves x X overflow blocks, not with the rows
the telemetry counts. That last step is an inference from the counts; no
profiler was run.

The baselines do not have this path. They are faster on skewed than on
sparse: IPS2Ra takes 21.6 s and Abseil 17.1 s at 1 thread (digest), against
57.6 s and 23.4 s.

The frozen ARWLF is not changed. Any change would be a new backend in new
files, and this negative result stands as measured.

## Memory

Working-set growth per measurement is `peak_ws_sampled_mib - ws_before_mib`,
in MiB. The table gives the maximum of 3 at 1 / 8 / 24 threads.

| Regime | Pass | ARWLF | IPS2Ra | Abseil |
|---|---|---:|---:|---:|
| sparse | digest | 112 / 359 / 525 | 64 / 65 / 78 | 3 / 15 / 35 |
| sparse | witness | 65 / 361 / 559 | 36 / 47 / 77 | 1 / 9 / 26 |
| moderate | digest | 104 / 364 / 545 | 64 / 64 / 69 | 1 / 13 / 34 |
| moderate | witness | 64 / 367 / 563 | 67 / 57 / 71 | 6 / 15 / 30 |
| dense | digest | 106 / 413 / 579 | 65 / 65 / 68 | 3 / 14 / 35 |
| dense | witness | 1,515 / 1,545 / 1,538 | 1,560 / 1,581 / 1,600 | 1,535 / 1,535 / 1,537 |
| skewed | digest | 99 / 355 / 607 | 64 / 64 / 70 | 2 / 16 / 35 |
| skewed | witness | 64 / 350 / 628 | 27 / 49 / 35 | 1 / 9 / 26 |

Outside dense witness passes, ARWLF grows the most of the three. In dense
witness passes the growth is similar for all three; the witness output there
is 67,071,827 triples at 12 bytes each, 805 MB per copy.

## Other load (guard log)

The guard took 636 samples while a benchmark ran (12:10:08-13:16:07 UTC).

- AC was on and the guard ran as Administrator in every sample. Power plan:
  Ultimate Performance. Free memory never fell below 12.58 GiB.
- 0 affinity moves failed. `mspdbsrv` and `vctip`, left over from the build,
  stayed suspended.
- Foreign CPU load: median 0.62 cores, maximum 3.44.
- Above 2 cores in 6 samples (0.9 %). Each is listed with the record it fell
  in:
  - 3.44 and 2.29 cores, 12:26:47-53 UTC (Dell.TechHub.DataManager.SubAgent):
    moderate `abseil:1:p` witness repeat 0, 49.01 s, the maximum of its
    three (median 47.50 s).
  - 2.84 cores, 12:10:42 UTC (svchost): sparse `abseil:1:p` digest repeat 0,
    23.37 s, the minimum of its three.
  - 2.13 and 2.04 cores, 12:14:08-51 UTC (WmiPrvSE, then SystemSettings and
    svchost): sparse `ips2ra:1:p` witness repeat 0, 115.07 s, the maximum of
    its three (median 114.55 s).
  - 2.08 cores, 13:12:38 UTC (BackgroundDownload): skewed `ips2ra:1:p`
    digest repeat 2, 21.51 s, the minimum of its three.

## Limitations

**Instances**
- One synthetic instance per regime (one seed each). Instance-to-instance
  variance is not measured.
- These are not TER workloads, and the dispatcher would not have chosen
  ARWLF on any of them (above).
- The leaves hold about 4 X entries, against about 13 on the TER Phase 2
  sample. ARWLF's 16-lane rows are about a quarter full, which understates
  its TER-root advantage.

**Comparability**
- Dense: the cluster varies only filter byte 0 and bit 27, so a weaker filter
  and output volume are confounded.
- Dense witness: the baselines' serial output merge is inside `wall_ms`. Both
  `run_ms` and `merge_ms` are given above.
- Abseil rebuilds a Y table per cell, 64 times per Y family per pass. That is
  7-16 % of its summed worker time on digest passes (`sum_build_ms`). IPS2Ra sorts each family
  once.
- ARWLF's FamilyStats (input to the cost model) is built once and not timed
  (`setup_stats_ms` 3.9-5.4 ms).

**Measurement**
- The same shuffle seed gave every regime the same configuration order.
  - Every process started with `arwlf:8:p`, with no untimed warm-up pass.
  - Its digest pass was the slowest of its three in sparse, moderate and
    dense: 11.6 %, 2.1 % and 1.1 % above the median.
  - Spread above 10 % occurs only in sparse: ARWLF 8 P digest 13.3 % and
    witness 23.7 % (both from that first configuration), ARWLF 24 digest
    12.3 %, and IPS2Ra 8 P digest 12.3 %. Every other configuration is at
    most 9.3 %.
- The order of the 8 P processors after CPU 13 differs between regimes
  (above).
- Medians of three, not confidence intervals. Single host. Cooling state was
  not recorded.

**Not established**
- The skewed mechanism is a deduction from the frozen source and the
  recorded counts, not a profile.
