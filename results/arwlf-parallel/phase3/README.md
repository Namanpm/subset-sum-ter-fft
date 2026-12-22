# Phase 3: strong scaling on the full n=108 root

Root `n108_s0x1001_a0` (`results/root-queue-generalization/snapshots/n108_s0x1001_a0.snap`),
digest mode only (no `--witness`). 27 records: 9 configurations x 3 repeats.
Every record is `Completed` and `exact: true`; rows 2,252,127,651,586 as in
Pilot 3.

## Provenance

- Commit `4bd5ad1`, clean tree at configure (`git_dirty_at_configure` 0),
  MSVC Release, `build-full`.
- Run ID `phase3-n108-s0x1001`, 2026-12-13 15:00 UTC to 2026-12-14 00:39 UTC.
- Schedule for every parallel config: Steal, grain 1, steal_batches 8
  (fixed by Pilot 3).
- Command:

```
ter_arwlf_parallel_bench.exe --snapshot=results/root-queue-generalization/snapshots/n108_s0x1001_a0.snap
  --out=results/arwlf-parallel/phase3/n108_s0x1001_phase3.jsonl --run=phase3-n108-s0x1001
  --config=serial --config=steal:1:p --config=steal:2:p --config=steal:4:p --config=steal:8:p
  --config=steal:12:all --config=steal:16:all --config=steal:20:all --config=steal:24:all
  --repeats=3 --shuffle=20261213
```

- Run under `ter2_root/scripts/bench_guard.ps1 -SuspendHeavy`. Guard logs:
  `bench_guard_phase3.csv` and `bench_guard_phase3_cores.csv` (named
  `bench_guard_phase3_phase2.*` while the run was in progress).
- In every record the main thread ran on CPU 13 and AC was on at start and end.

## Wall time (seconds), median of 3 (min-max), speedup over frozen serial median

| Config | Threads | Median | Min-max | Speedup |
|---|---:|---:|---|---:|
| serial (frozen `run_arwlf`) | 1 | 3,420.8 | 3,418.5-3,421.6 | 1.000 |
| steal 1, P | 1 | 3,413.9 | 3,410.0-3,415.0 | 1.002 |
| steal 2, P | 2 | 1,835.3 | 1,811.6-1,862.9 | 1.864 |
| steal 4, P | 4 | 948.2 | 933.9-960.6 | 3.608 |
| steal 8, P | 8 | 505.6 | 494.3-508.4 | 6.766 |
| steal 12, all | 12 | 446.3 | 432.2-459.7 | 7.665 |
| steal 16, all | 16 | 380.7 | 357.5-389.6 | 8.986 |
| steal 20, all | 20 | 333.6 | 333.0-354.8 | 10.253 |
| steal 24, all | 24 | 290.2 | 285.8-299.7 | 11.787 |

Configurations ran in a shuffled order (seed 20261213), serial and parallel
interleaved in the same session.

## Consistency check

Serial 3,418.5-3,421.6 s against October's 3,470-3,576 s: 1.4-4.4 % lower.
Pilot 3 serial (3,414.7-3,440.3 s) agrees with this run. October was a
different host state; no further cause is claimed.

## Limitations

- Mains power dropped briefly: the guard log shows `on_ac` 0 in five samples,
  23:05:37-23:05:55 UTC and 23:17:34 UTC on 2026-12-13, inside the third
  1-thread repeat (`steal:1:p`, finished 23:24:10 UTC). That record reports AC
  on at start and end, and its time (3,413.9 s) lies within the other two
  repeats (3,410.0 and 3,415.0 s). The cause is unknown.
- The host cooling state (fans, F12 diagnostics) was not recorded before the run.
- Spread is largest at 12 threads (6.4 %) and 16 threads (8.9 %); the
  speedup column is a median of three, not a confidence interval.
- Not covered here: weak scaling, memory bandwidth, per-thread cache memory
  from telemetry. Single host; the dual-socket run is undecided.
- Digest mode only; witness timings were not taken.
