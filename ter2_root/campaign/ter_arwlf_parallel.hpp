#pragma once
// Parallel ARWLF driver (PHASE_PLANS.txt, Phase 1).  Wiring only: every
// microproblem is solved by the frozen, unmodified ter::arwlf::run_arwlf; this
// file only decides which thread runs which microproblems and merges outputs.
//
// Work units.  The 64 x 64 microproblem grid (s, t) is cut into square tiles
// of grain x grain cells (grain a power of two, 1..64).  A unit is a tile with
// at least one selected cell; its cells are the tile's selected cells.  Unit
// order and every split below are scheduling policy only: they never change an
// output.
//
// Cost model (policy only).  Cell (s, t), u = s + t mod 64, is estimated in
// AVX2 row tests plus a family-build share:
//   rows(s, t)  = |Q_s| x nonempty leaves of Y_u x (1 + x_overflow[t])
//   build(s, t) = kBuildRowsPerKey x (|Q_s| + |X_t| + |Y_u| + 8192) / 64
// The frozen AVX2 sweep tests every Q row once per nonempty target leaf (main
// rows) plus one extra row per 16-lane overflow block of the partner X leaf;
// x_overflow[t] is X_t's mean number of overflow blocks per leaf, the
// expected extra rows per main row.  Each family is built once per call that
// touches it (|keys| for the leaf partition, plus the 8192-leaf, 1 MiB filter
// table for Y); build() charges a cell 1/64 of its three families, the share
// when each family is built once.  kBuildRowsPerKey (1.0) is a provisional
// policy weight: the pilot reports build_ns per key and sweep time per row to
// calibrate it.  Survivor resolution is left out: its volume is known only
// after the sweep (telemetry filter_survivors).  Telemetry::predicted_rows is
// the rows() total, reported next to the measured rows.
//
// Schedules.  Each call is one frozen run_arwlf over a set of units; it builds
// the families its cells touch and frees them on return (frozen behaviour), so
// fewer, more compact calls mean fewer rebuilds.  Static and Steal walk the
// units along a Hilbert curve over the tile grid, so a contiguous run of units
// is a compact block touching few Q rows, X columns and Y anti-diagonals.
//   Steal    (default) every thread starts with an equal-cost contiguous range
//            of the Hilbert order and claims, as one call, the front half (by
//            cost) of what remains while more than two minimum batches
//            (1 / steal_batches of an equal share) remain; then the shortest
//            front run reaching one batch, leaving the rest claimable by
//            thieves; then the rest once it is at most one batch (claim rule
//            kStealClaimRule = 2, 2026-12-10).  Fewer, larger calls rebuild
//            less; a thread holds at most about one batch that no thief can
//            reach.  Rule 1 (the n=108 pilot, 2026-12-09) took all of a range
//            once at most two batches remained: with 8 threads each thread's
//            last claim was 1/32 of the root, and in digest mode no thread
//            stole (8 P-cores, 0 steals, slowest thread 7-10 % above the mean).  A
//            thread whose range is empty steals the back half of the largest
//            remaining range, reserves one batch immediately, and exposes
//            only the unclaimed remainder to thieves. With one worker, Steal
//            makes one counting call across the selection. One lock-free
//            64-bit word per thread holds its range; claims and steals are
//            compare-exchanges on it, so every
//            unit runs exactly once.  Faster cores (P-cores) end up doing more
//            of the work.  steal_batches = 8 is a starting point (n=72 anchor
//            timings could not separate 4, 8 and none from run-to-run noise);
//            the Phase 1b pilot sweeps it on n=108.
//   Static   thread i runs the i-th equal-cost contiguous range of the
//            Hilbert order as ONE call: the fewest rebuilds, but fixed shares
//            (no stealing), so a slower core sets the wall time.  A control.
//   Dynamic  threads claim single units in descending cost order through one
//            relaxed atomic fetch_add, one call per unit: adaptive, but every
//            unit rebuilds its families.  A control.
// Only min(threads, units) threads are started: a thread beyond the unit count
// could never receive work.  It is neither started nor pinned, and its
// telemetry record stays zero.  One started thread with no pinning runs on the
// calling thread.
//
// Per-thread state.  Each thread owns a 64-byte-aligned slot: a selection-only
// RootIndex, a RootSink copy and a witness buffer, all set up before the
// threads are released.  Each Steal range word, the Dynamic counter and the
// flags own a cache line.  The frozen call allocates its own leaf cache and
// survivor queue.
//
// Witnesses.  The frozen RootSink::emit_triple is noexcept and appends each
// residue-exact witness with push_back, so an allocation failure there would
// terminate the process.  The frozen path is therefore never given a buffer
// that can grow: each call first runs with no witness buffer, and only if it
// counted r > 0 residue-exact triples (digest.residue, one per witness) are
// they replayed into a buffer with room for r more (grown geometrically here,
// where exceptions propagate).  The replay splits the call's units into at
// most kReplayPieces equal-cost contiguous pieces and runs them in order,
// stopping as soon as r witnesses are found: a single witness costs on average
// about (P + 1) / 2P of the call, not the whole call again.  The replay must
// reproduce the counting call exactly: all r witnesses into the same storage,
// and the same residue count, residue multiset hash and structural count; if
// every piece ran, the whole digest.  Anything else is InvariantViolation.
// Witness time includes buffer growth, replay and the thread's own sort, while
// logical work counters describe the counting pass.  Without a witness buffer
// in the caller's sink there is no replay.
//
// Why a selection-only index is exact.  run_arwlf reads its `index` argument
// only through index.active(s, t) (frozen ter_arwlf.cpp, the microproblem
// loop); the sink is the only other consumer of the index, and each thread's
// sink keeps pointing at the caller's full index.  So a thread passes a
// RootIndex whose group vectors are empty and whose `selected` array holds its
// cells.  The differential tests (ter_arwlf_parallel_tests) check the result
// against single-threaded run_arwlf and independent oracles.
//
// Merge.  OutputDigest is order-independent: counts and multiset sums add
// (mod 2^64), triple_xor combines by xor.  Each thread sorts its own witnesses
// in parallel; the caller k-way merges the sorted runs (O(W log T)), so the
// output is the sorted multiset whatever the thread count, schedule or timing.
//
// Pinning.  Options::cpus empty: no pinning.  Otherwise each started thread i
// is pinned to logical processor cpus[i] (group 0) before any work starts; if
// any pin fails, no thread runs work and the status is PinFailed, so a pinned
// label is never attached to an unpinned run.  Which processors are P- or
// E-cores is the caller's policy; cpu_classes() reports them.

#include "ter_a64_chqr.hpp"
#include "ter_arwlf.hpp"
#include "ter_root_queue_kernels.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ter::arwlf_parallel {

namespace rg = ter::root_generalization;
namespace mr8 = ter::microreport8;
namespace a64 = ter::a64;
namespace aw = ter::arwlf;

using Witness = std::array<EntryId, 3>;

inline constexpr std::uint32_t kMaxThreads = 64U;     // one processor group's affinity mask
inline constexpr std::uint32_t kReplayPieces = 8U;    // most pieces one witness replay is split into
inline constexpr double kBuildRowsPerKey = 1.0;       // provisional cost-model weight (see above)
inline constexpr std::uint32_t kStealClaimRule = 2U;  // Steal front-claim rule (see above); recorded by the benchmark

enum class Schedule : std::uint8_t { Static, Dynamic, Steal };

enum class Status : std::uint8_t {
  Completed,             // every selected microproblem ran; sink holds the exact output
  NotApplicable,         // run_arwlf is NotApplicable for these keys; no work ran
  InvalidConfiguration,  // Options or Config rejected; no work ran, sink untouched
  PinFailed,             // a requested pin failed; no work ran, sink untouched
  InvariantViolation,    // a unit call did not complete after the preflight passed; sink untouched
};

[[nodiscard]] const char* status_label(Status status) noexcept;
[[nodiscard]] const char* schedule_label(Schedule schedule) noexcept;

// Per-family statistics for the cost model.  Computed once per FamilyKeys with
// family_stats() and passed through Options::stats, they are reused by every
// run on those keys; without them each run scans the families it touches.
struct FamilyStats {
  const a64::FamilyKeys* keys = nullptr;               // the keys these describe
  std::array<std::uint32_t, rg::kFamilies> y_leaves{};  // nonempty leaves of Y_u
  std::array<double, rg::kFamilies> x_overflow{};       // mean 16-lane overflow blocks per X_t leaf
};

[[nodiscard]] FamilyStats family_stats(const a64::FamilyKeys& keys);

struct Options {
  std::uint32_t threads = 1;               // 1..kMaxThreads
  Schedule schedule = Schedule::Steal;
  std::uint32_t grain = 1;                 // tile side in microproblems: 1, 2, 4, ..., 64
  std::vector<int> cpus;                   // empty, or >= threads distinct processors in [0, 64)
  std::size_t witness_reserve = 256;       // per-thread witness capacity reserved up front
  std::uint32_t steal_batches = 8;         // Steal: minimum batch = 1/steal_batches of an equal share (>= 1)
  const FamilyStats* stats = nullptr;      // optional; must describe the `keys` of the run
};

// Per-thread record.  Logical work counters describe the counting calls.
struct ThreadTelemetry {
  int cpu_requested = -1;  // -1: not pinned
  int cpu_start = -1;      // processor when work started / ended (-1: unavailable)
  int cpu_end = -1;
  std::uint32_t units = 0;
  std::uint32_t cells = 0;  // microproblems run
  std::uint32_t calls = 0;  // counting run_arwlf calls
  std::uint32_t steals = 0;           // Steal: ranges taken from another thread
  std::uint32_t witness_calls = 0;    // counting calls whose witnesses were replayed
  std::uint32_t witness_pieces = 0;   // replay run_arwlf calls (<= kReplayPieces per witness call)
  std::uint32_t witness_buffer_growths = 0;  // capacity increases after thread start
  std::uint64_t family_builds = 0;    // families built by the counting calls (Q + X + Y)
  std::uint64_t y_builds = 0;         // ... of which Y families (1 MiB filter table each)
  std::uint64_t witness_family_builds = 0;  // families built by replay calls
  std::uint64_t wall_ns = 0;          // release of the start latch to the end of the last call
  std::uint64_t witness_ns = 0;       // on-demand buffer growth, witness replay, own-run sort
  std::uint64_t witness_reserve_ns = 0;  // on-demand reserve within witness_ns (initial reserve is in plan_ns)
  std::uint64_t build_ns = 0;         // frozen cache builds across counting and replay
  std::uint64_t witness_build_ns = 0; // replay's share of build_ns and witness_ns
  std::uint64_t index_bytes_sum = 0;  // sum of frozen cache payload bytes across counting and replay
  std::uint64_t witness_index_bytes_sum = 0;  // replay's share of index_bytes_sum
  std::uint64_t index_bytes_max = 0;  // largest cache payload reported by a single call
  std::uint64_t logical_pairs = 0;
  std::uint64_t rows = 0;
  std::uint64_t main_rows = 0;
  std::uint64_t filter_survivors = 0;
  std::uint64_t projected_hits = 0;
  std::uint64_t fast_hits = 0;
  std::uint64_t full_hits = 0;
  std::uint64_t leaf_triples = 0;  // Config::account only
  std::uint64_t packets = 0;
  std::uint64_t lanes = 0;
  std::uint64_t witnesses = 0;
};

struct Telemetry {
  std::vector<ThreadTelemetry> threads;  // one per requested thread, in thread order
  std::uint32_t launched = 0;            // threads started: min(threads, units); later records are zero
  std::uint32_t units = 0;               // units in the plan
  std::uint32_t cells = 0;               // selected microproblems
  double predicted_rows = 0.0;           // cost model's AVX2 rows for the selection
  std::uint64_t plan_ns = 0;             // preflight + unit plan, before threads start
  std::uint64_t run_ns = 0;              // thread start to last join
  std::uint64_t merge_ns = 0;            // digest merge + k-way witness merge
  std::uint32_t mid_bits = 0;            // from the preflight call
  std::uint32_t check_bits = 0;
  std::uint32_t chunks = 0;
  bool avx2 = false;
};

// Runs every microproblem `index` selects with the frozen run_arwlf on
// options.threads threads.  Like run_arwlf, it does not reset `sink`: on
// Completed it adds the run's digest to sink.digest and, if sink.witnesses is
// set, appends the run's residue-exact witnesses, sorted.  On any other status,
// and when an exception escapes, the sink is unchanged.  `*telemetry` is reset
// on entry for every status; it holds per-thread records only once threads
// have run.  An unknown Schedule value, or options.stats computed from other
// keys, is InvalidConfiguration.  `config` is passed to every call; the guards
// and work_divisor are per-call measurements whose meaning would change with
// the split, so a nonzero guard or work_divisor > 1 is InvalidConfiguration.
// An exception thrown inside a worker (e.g. std::bad_alloc from a leaf cache or
// a witness reserve) stops the other workers and is rethrown here after every
// thread has joined.
[[nodiscard]] Status run_arwlf_parallel(const mr8::Dataset& data, const rg::RootIndex& index,
                                        const a64::FamilyKeys& keys, const aw::Config& config,
                                        const Options& options, rg::RootSink& sink, Telemetry* telemetry);

// Logical processors of group 0 by efficiency class (Windows; empty elsewhere).
// performance: the highest class present; efficiency: every lower class.
// Both in bench_host::preference_order (favored cores first, so a k-thread
// P-core run takes the k preferred P-cores and 1 thread lands on the core
// pin_to_p_core chooses).
struct CpuClasses {
  std::vector<int> performance;
  std::vector<int> efficiency;
};

[[nodiscard]] CpuClasses cpu_classes();

}  // namespace ter::arwlf_parallel
