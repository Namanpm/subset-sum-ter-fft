# Phase 2: parallel baselines on the 64-cell n=108 sample

Root `n108_s0x1001_a0` (`results/root-queue-generalization/snapshots/n108_s0x1001_a0.snap`,
SHA-256 `63fc31e8...c161`), digest mode only (no `--witness`). Five methods
(ARWLF, IPS2Ra sort-merge, Abseil hash join, K2, the repository hash join)
x 3 thread groups (1, 8, 24) x 3 repeats = 45 records. Every record is
`Completed` and `exact: true`. This is a declared sample of 64 of the 4,096
microproblems, not the full root.

## Provenance

- Commit `72e9d98`, clean tree at configure (`git_dirty_at_configure` 0),
  MSVC 19.52 Release with `TER_NATIVE_OPT`, `build-phase2-msvc`.
  `executable_sha256` `1e84ce8b...00a9`, the same in every record.
- Abseil 20250127.1; IPS2Ra `ef34076` with patch `ef34076-stripe-boundary`;
  oneTBB v2021.12.0.
- Run ID `phase2-n108-s0x1001`. Process start 2026-12-23 13:14:34 UTC; first
  record 14:19:01 UTC; last record 2026-12-24 04:00:35 UTC (14 h 46 min in
  total; one repeat about 4 h 35-40 min).
- Host: 8 P and 16 E logical processors, 32,213 MiB RAM. Main thread on CPU
  13 in every record. Pins: 1 thread `13`; 8 threads `13,12,23,22,11,10,1,0`;
  24 threads the same 8 P, then `21..14,9..2`. Every worker started and
  ended on its requested CPU (checked per record by the harness).
- ARWLF schedule: Steal, grain 1, steal_batches 8. The other joins claim
  batches dynamically.
- Memory ceiling 16,384 MiB (process job). Peak sampled working set per
  measurement at most 921 MiB; process peak 3,280.7 MiB (includes the
  references).
- Command:

```
ter_arwlf_parallel_baselines_bench.exe --snapshot=results/root-queue-generalization/snapshots/n108_s0x1001_a0.snap
  --out=results/arwlf-parallel/phase2/n108_s0x1001_phase2.jsonl --run=phase2-n108-s0x1001
  --threads=1,8,24 --repeats=3 --shuffle=20261213
```

- Run under `ter2_root/scripts/bench_guard.ps1 -SuspendHeavy` as
  Administrator. Guard logs: `bench_guard_phase2.csv` and
  `bench_guard_phase2_cores.csv`.

## Sample

SplitMix64 seed `0x20261213`, rule `splitmix64_block8_v1`: one cell drawn
uniformly in each 8 x 8 block of the 64 x 64 (s, t) grid. Flat IDs s*64+t,
as recorded in `sample_cells`:

```
  71   74   23   92  164  426  498  510
 839  906  727  925  608  814 1010  888
1217 1160 1362 1180 1443 1257 1271 1080
1989 1741 1555 1754 1895 1963 1846 1913
2177 2441 2263 2142 2208 2094 2421 2361
2759 2831 2711 2904 2853 3050 2613 2684
3207 3528 3221 3096 3494 3435 3570 3262
3843 3855 3792 4062 3938 3695 3890 3775
```

Cost proxy (|Q_s| x nonempty Y leaves): sample mean 467,237,760.0, whole-root
mean 467,287,300.7 (ratio 0.99989). Logical pairs on the sample:
393,469,505,453 in every record.

## Correctness

- References (once, before the timed runs, 3,166.1 s): frozen serial K2 and
  frozen serial ARWLF on the same 64 cells. They agree on the witness
  multiset, residue sum and structural count.
- Each timed record equals its reference digest in all fields: K2 against
  frozen K2 (its native low-25-bit candidate digest, 80,888,869,042
  candidate triples), the other four against frozen ARWLF. Cell count 64 and
  logical pairs are checked per record.
- The sample has zero residue (no full-key triple), so the witness multiset
  is empty for every method and no witness pass ran.

## Wall time (seconds), median of 3 (min-max)

| Method | 1 thread | 8 P | 24 all |
|---|---:|---:|---:|
| ARWLF | 53.6 (53.3-55.9) | 7.5 (7.5-7.9) | 4.8 (4.7-4.8) |
| IPS2Ra sort-merge | 2,560.6 (2,556.2-2,563.1) | 401.6 (376.5-409.4) | 177.4 (175.9-181.7) |
| Abseil hash join | 3,147.9 (3,144.0-3,156.1) | 499.8 (480.2-518.3) | 235.9 (233.3-246.7) |
| K2 | 3,269.4 (3,139.4-3,308.8) | 684.3 (674.2-700.0) | 243.6 (241.4-245.4) |
| Hash join | 4,223.7 (4,191.9-4,258.1) | 679.5 (675.9-691.9) | 497.7 (495.1-501.5) |

Median time relative to ARWLF at the same thread count:

| Method | 1 thread | 8 P | 24 all |
|---|---:|---:|---:|
| IPS2Ra sort-merge | 47.8x | 53.3x | 37.3x |
| Abseil hash join | 58.7x | 66.3x | 49.6x |
| K2 | 61.0x | 90.8x | 51.2x |
| Hash join | 78.8x | 90.1x | 104.6x |

Speedup over each method's own 1-thread median:

| Method | 8 P | 24 all |
|---|---:|---:|
| ARWLF | 7.11 | 11.26 |
| IPS2Ra sort-merge | 6.38 | 14.43 |
| Abseil hash join | 6.30 | 13.34 |
| K2 | 4.78 | 13.42 |
| Hash join | 6.22 | 8.49 |

The 15 configurations ran in a fresh shuffled order per repeat (seed
20261213), all methods interleaved in one session.

## Consistency check

ARWLF at 1 thread, 53.6 s on 64 cells, against the Phase 3 1-thread driver
on the full root (3,413.9 s) scaled by 64/4096: 53.3 s, 0.5 % apart. The cost
proxy says the sample is representative to 0.01 %; no further cause is
claimed.

## Limitations

- A 64-cell sample, not the full root. Full-root baseline times are not
  measured; scaling them by 64x from this table is an extrapolation.
- Digest mode only, and the sample holds no positive triple, so witness
  collection was not timed for any method.
- The Abseil join hashes the packed W+H-bit key; the repository hash join
  keys on the W-bit residual and filters the high bits per hit. Both are
  exact; the comparison is of two complete hash-join implementations, not
  of hash tables in isolation. K2 is compared on its own native digest.
- Other load (guard log, 8,279 samples while the benchmark ran): AC on in
  every sample. Foreign CPU median 1.17 cores; above 2 cores in 332 samples
  (4.0 %), 20 of them during setup and the references, the rest spread over
  the timed runs. The largest single samples inside timed runs, each with
  the record it fell in:
  - 7.18 cores, 15:41:16 UTC (svchost): `hash:1:p` repeat 0, 4,258.1 s,
    the maximum of its three;
  - 5.50 and 4.83 cores, 23:11:42-48 UTC (WmiPrvSE, MsMpEng): `k2:8:p`
    repeat 1, 700.0 s, the maximum of its three;
  - 5.41 cores, 21:56:16 UTC (svchost): `abseil:1:p` repeat 1, 3,144.0 s,
    the minimum of its three;
  - 4.96 cores, 14:26:15 UTC: `hash:24:all` repeat 0, 497.7 s, its median;
  - 4.78 cores, 18:45:48 UTC (AWCC.UCSubAgent): `ips2ra:1:p` repeat 0,
    2,563.1 s, the maximum of its three.
  About 1 core from a `grep` 16:46-16:47 UTC fell in `abseil:1:p` repeat 0
  (3,156.1 s, the maximum of its three). The guard keeps foreign processes
  off CPU 13;
  0 affinity moves failed. `mspdbsrv` and `vctip` (left from the build)
  stayed suspended.
- Spread is widest at 8 threads: IPS2Ra 8.2 %, Abseil 7.6 %. Medians of
  three, not confidence intervals.
- Host cooling state was not recorded. Single host.
- The plan estimated about 16 h; the run took 14 h 46 min.
