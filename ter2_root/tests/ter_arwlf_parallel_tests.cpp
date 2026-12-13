// Parallel ARWLF driver: differential tests.
//
// Usage: ter_arwlf_parallel_tests                    synthetic suite
//        ter_arwlf_parallel_tests <n=72 snapshot>    authentic anchor only
// Two CTest entries, so the synthetic suite has its own pass/fail on a clean
// checkout; the anchor exits 77 (CTest SKIPPED) when the snapshot is absent,
// never a silent pass.
//
// Authorities: single-threaded frozen run_arwlf on the same selection (every
// OutputDigest field and every logical work counter must be equal); the
// whole-value brute-force oracle of ter_synthetic_root.hpp; on the authentic
// n = 72 anchor, frozen K2 over the whole root (witness list) and the root
// scalar oracle rg::run_oracle on a declared subsample.
//
// Coverage: option and config validation, including an unknown Schedule value,
// statistics of other keys and steal_batches 0 (sink untouched); telemetry
// reset on every status; NotApplicable matches the frozen call; reused
// FamilyStats give the same plan; steal_batches at both extremes; family
// builds never below the distinct families, exactly those for one static
// call; 1..24 threads x static/dynamic/steal x grains 1..64 on
// sparse, dense and single-leaf synthetic roots, AVX2 and scalar; unit
// coverage (every selected cell runs exactly once); declared subsample and
// empty selection; accumulation into a non-empty sink; pinning to P-cores and
// E-cores (Windows) or PinFailed (elsewhere); the anchor's witnesses for a
// planted positive, with the witness rerun accounted (at least one rerun when
// witnesses exist, never more reruns than witnesses, none without a buffer),
// also from a zero initial reserve. A synthetic fixture with multiple positive
// tiles checks buffer growth and cache accounting independently of the anchor,
// the merge of sorted witness runs from up to 12 threads, and the replay's
// early stop (only the piece holding the witnesses is replayed).  Every run
// checks that only min(threads, units) threads start and the rest keep zero
// records.  The anchor also prints the cost model against the measured rows
// and each schedule's family builds and build time at 24 threads.

#include "ter_arwlf_campaign.hpp"
#include "ter_arwlf_parallel.hpp"
#include "ter_arwlf_whole_root.hpp"
#include "ter_bench_host.hpp"
#include "ter_synthetic_root.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace {

namespace ac = ter::arwlf_campaign;
namespace ap = ter::arwlf_parallel;
namespace aw = ter::arwlf;
namespace bench_host = ter::bench_host;
namespace wr = ter::arwlf_whole_root;
using namespace ter::synthetic_root;

std::uint64_t g_checks = 0U;
std::uint64_t g_failures = 0U;

void check(const bool condition, const std::string& what) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    if (g_failures <= 40U) {
      std::cerr << "FAIL: " << what << '\n';
    }
  }
}

[[nodiscard]] bool same_digest(const rg::OutputDigest& a, const rg::OutputDigest& b) {
  return a.pair_hits == b.pair_hits && a.group_emissions == b.group_emissions && a.triples == b.triples &&
         a.full_q == b.full_q && a.residue == b.residue && a.structural == b.structural &&
         a.residue_sum == b.residue_sum && a.pair_sum == b.pair_sum && a.group_sum == b.group_sum &&
         a.triple_sum == b.triple_sum && a.triple_xor == b.triple_xor && a.triple_sum2 == b.triple_sum2 &&
         a.residual_mismatches == b.residual_mismatches && a.directory_misses == b.directory_misses;
}

struct Single {
  aw::Status status = aw::Status::NotApplicable;
  rg::OutputDigest digest;
  std::vector<ap::Witness> witnesses;  // sorted
  aw::Telemetry telemetry;
};

struct Parallel {
  ap::Status status = ap::Status::InvalidConfiguration;
  rg::OutputDigest digest;
  std::vector<ap::Witness> witnesses;  // as appended by the driver
  ap::Telemetry telemetry;
};

// `proto` supplies data, index and authority; witnesses are collected iff it
// has an authority (only the authority chain records them).
Single run_single(const mr8::Dataset& data, const rg::RootIndex& index, const a64::FamilyKeys& keys,
                  const aw::Config& config, const rg::RootSink& proto) {
  Single out;
  rg::RootSink sink = proto;
  sink.witnesses = proto.authority != nullptr ? &out.witnesses : nullptr;
  sink.reset();
  out.status = aw::run_arwlf(data, index, keys, config, sink, &out.telemetry);
  out.digest = sink.digest;
  std::sort(out.witnesses.begin(), out.witnesses.end());
  return out;
}

Parallel run_parallel(const mr8::Dataset& data, const rg::RootIndex& index, const a64::FamilyKeys& keys,
                      const aw::Config& config, const ap::Options& options, const rg::RootSink& proto) {
  Parallel out;
  rg::RootSink sink = proto;
  sink.witnesses = proto.authority != nullptr ? &out.witnesses : nullptr;
  sink.reset();
  out.status = ap::run_arwlf_parallel(data, index, keys, config, options, sink, &out.telemetry);
  out.digest = sink.digest;
  return out;
}

ap::ThreadTelemetry sum_threads(const ap::Telemetry& t) {
  ap::ThreadTelemetry s;
  for (const ap::ThreadTelemetry& th : t.threads) {
    s.units += th.units;
    s.cells += th.cells;
    s.calls += th.calls;
    s.logical_pairs += th.logical_pairs;
    s.rows += th.rows;
    s.main_rows += th.main_rows;
    s.filter_survivors += th.filter_survivors;
    s.projected_hits += th.projected_hits;
    s.fast_hits += th.fast_hits;
    s.full_hits += th.full_hits;
    s.leaf_triples += th.leaf_triples;
    s.packets += th.packets;
    s.lanes += th.lanes;
    s.witnesses += th.witnesses;
    s.witness_calls += th.witness_calls;
    s.witness_pieces += th.witness_pieces;
    s.steals += th.steals;
    s.family_builds += th.family_builds;
    s.y_builds += th.y_builds;
  }
  return s;
}

// Distinct Q, X and Y families the selection touches: the fewest builds any
// split can make (one call over everything).
struct Families {
  std::uint32_t all = 0;
  std::uint32_t y = 0;
};

Families families_of(const rg::RootIndex& index) {
  std::uint64_t q = 0U;
  std::uint64_t x = 0U;
  std::uint64_t y = 0U;
  for (std::uint32_t s = 0U; s < rg::kFamilies; ++s) {
    for (std::uint32_t t = 0U; t < rg::kFamilies; ++t) {
      if (index.active(s, t)) {
        q |= std::uint64_t{1} << s;
        x |= std::uint64_t{1} << t;
        y |= std::uint64_t{1} << ((s + t) % rg::kFamilies);
      }
    }
  }
  const auto ny = static_cast<std::uint32_t>(std::popcount(y));
  return Families{static_cast<std::uint32_t>(std::popcount(q) + std::popcount(x)) + ny, ny};
}

constexpr std::array<ap::Schedule, 3> kSchedules = {ap::Schedule::Static, ap::Schedule::Dynamic,
                                                    ap::Schedule::Steal};

std::string describe(const ap::Options& o) {
  return std::string(ap::schedule_label(o.schedule)) + " T=" + std::to_string(o.threads) +
         " grain=" + std::to_string(o.grain);
}

// Parallel == single-threaded, field by field, plus the driver's bookkeeping.
void compare(const Single& single, const Parallel& p, const ap::Options& o, const rg::RootIndex& index,
             const std::string& tag) {
  const std::string where = tag + " " + describe(o);
  check(p.status == ap::Status::Completed, where + " completes");
  check(same_digest(single.digest, p.digest), where + " digest == single-threaded run_arwlf");
  check(p.witnesses == single.witnesses, where + " witnesses == single-threaded (sorted)");
  check(std::is_sorted(p.witnesses.begin(), p.witnesses.end()), where + " witnesses are sorted");
  const ap::ThreadTelemetry s = sum_threads(p.telemetry);
  const aw::Telemetry& t = single.telemetry;
  check(s.logical_pairs == t.logical_pairs && s.full_hits == t.full_hits && s.fast_hits == t.fast_hits &&
            s.projected_hits == t.projected_hits && s.filter_survivors == t.filter_survivors &&
            s.rows == t.rows && s.main_rows == t.main_rows,
        where + " work counters sum to the single-threaded counters");
  check(s.leaf_triples == t.leaf_triples && s.packets == t.packets && s.lanes == t.lanes,
        where + " account counters sum to the single-threaded counters");
  check(p.telemetry.threads.size() == o.threads, where + " one record per thread");
  check(p.telemetry.launched == std::min(o.threads, p.telemetry.units),
        where + " started threads == min(threads, units)");
  bool idle_zero = true;
  for (std::size_t i = p.telemetry.launched; i < p.telemetry.threads.size(); ++i) {
    const ap::ThreadTelemetry& th = p.telemetry.threads[i];
    idle_zero = idle_zero && th.units == 0U && th.calls == 0U && th.cells == 0U && th.wall_ns == 0U &&
                th.cpu_requested == -1 && th.cpu_start == -1 && th.build_ns == 0U;
  }
  check(idle_zero, where + " threads not started have zero records");
  check(s.cells == index.selected_count && p.telemetry.cells == index.selected_count,
        where + " every selected microproblem runs exactly once");
  check(s.units == p.telemetry.units, where + " every unit runs exactly once");
  check(s.witnesses == p.witnesses.size(), where + " per-thread witness counts");
  bool calls_ok = true;
  bool builds_ok = true;
  for (const ap::ThreadTelemetry& th : p.telemetry.threads) {
    switch (o.schedule) {
      case ap::Schedule::Static:
        calls_ok = calls_ok && th.calls == (th.units != 0U ? 1U : 0U) && th.steals == 0U;
        break;
      case ap::Schedule::Dynamic:
        calls_ok = calls_ok && th.calls == th.units && th.steals == 0U;
        break;
      case ap::Schedule::Steal:
        calls_ok = calls_ok && (th.units != 0U ? th.calls >= 1U && th.calls <= th.units : th.calls == 0U) &&
                   th.steals <= th.calls;
        break;
    }
    // Every call builds at least one family of each list.
    builds_ok = builds_ok && th.y_builds >= th.calls && th.family_builds >= th.y_builds + 2U * th.calls;
  }
  check(calls_ok, where + " calls: one per unit (dynamic), at most one per thread (static), "
                          "at most one per unit (steal)");
  const Families least = families_of(index);
  const bool one_call = o.schedule == ap::Schedule::Static && o.threads == 1U;
  check(builds_ok && s.y_builds >= least.y && s.family_builds >= least.all &&
            (!one_call || (s.y_builds == least.y && s.family_builds == least.all)),
        where + " family builds: >= the distinct families; exactly those for one static call");
  // Each witness replay follows a counting call that found residue-exact
  // triples, and every witness comes from one; a replay runs 1..8 pieces.
  check(p.witnesses.empty() ? s.witness_calls == 0U && s.witness_pieces == 0U
                            : s.witness_calls >= 1U && s.witness_calls <= p.witnesses.size() &&
                                  s.witness_calls <= s.calls && s.witness_pieces >= s.witness_calls &&
                                  s.witness_pieces <= ap::kReplayPieces * s.witness_calls,
        where + " witness replays: only for calls that found witnesses, at most 8 pieces each");
  check(p.telemetry.predicted_rows >= static_cast<double>(t.main_rows) * (1.0 - 1e-12),
        where + " predicted rows include the exact main rows");
  check(p.telemetry.mid_bits == t.mid_bits && p.telemetry.chunks == t.chunks && p.telemetry.avx2 == t.avx2,
        where + " preflight geometry == single-threaded");
}

// ---------------------------------------------------------------------------
// Validation.
// ---------------------------------------------------------------------------
void test_validation() {
  Synthetic root = make_root(69U, 0x0A11U, 300U);
  rg::RootSink sink = make_sink(root);
  sink.digest.triples = 7U;
  sink.digest.triple_xor = 0xABCDU;
  const rg::OutputDigest before = sink.digest;
  const auto refused = [&](const ap::Options& o, const aw::Config& c, const std::string& what) {
    rg::RootSink s = sink;
    check(ap::run_arwlf_parallel(*root.data, root.index, root.keys, c, o, s, nullptr) ==
                  ap::Status::InvalidConfiguration &&
              same_digest(s.digest, before),
          "refused, sink untouched: " + what);
  };
  const aw::Config plain;
  ap::Options o;
  o.threads = 0U;
  refused(o, plain, "0 threads");
  o.threads = ap::kMaxThreads + 1U;
  refused(o, plain, "65 threads");
  for (const std::uint32_t g : {0U, 3U, 6U, 128U}) {
    ap::Options bad;
    bad.grain = g;
    refused(bad, plain, "grain " + std::to_string(g));
  }
  {
    ap::Options bad;
    bad.threads = 2U;
    bad.cpus = {0};
    refused(bad, plain, "fewer cpus than threads");
    bad.cpus = {1, 1};
    refused(bad, plain, "duplicate cpu");
    bad.cpus = {-1, 0};
    refused(bad, plain, "negative cpu");
    bad.cpus = {0, 64};
    refused(bad, plain, "cpu 64");
  }
  aw::Config guard;
  guard.guard_ns_per_pair = 1.0;
  refused(ap::Options{}, guard, "ns/pair guard");
  aw::Config rate;
  rate.guard_survivor_rate = 1e-6;
  refused(ap::Options{}, rate, "survivor-rate guard");
  aw::Config probe;
  probe.work_divisor = 2U;
  refused(ap::Options{}, probe, "work_divisor 2");
  {
    Synthetic other = make_root(69U, 0x0A13U, 300U);
    const ap::FamilyStats foreign = ap::family_stats(other.keys);
    ap::Options bad;
    bad.stats = &foreign;
    refused(bad, plain, "family statistics of other keys");
  }
  {
    ap::Options bad;
    bad.steal_batches = 0U;
    refused(bad, plain, "steal_batches 0");
  }
  for (const std::uint8_t raw : {std::uint8_t{3}, std::uint8_t{255}}) {
    ap::Options bad;
    bad.threads = 3U;
    bad.schedule = static_cast<ap::Schedule>(raw);  // in range of the fixed underlying type
    refused(bad, plain, "unknown schedule value " + std::to_string(raw));
  }
  // The frozen call treats work_divisor 0 as 1.
  aw::Config zero;
  zero.work_divisor = 0U;
  rg::RootSink s = make_sink(root);
  check(ap::run_arwlf_parallel(*root.data, root.index, root.keys, zero, ap::Options{}, s, nullptr) ==
            ap::Status::Completed,
        "work_divisor 0 accepted (frozen: treated as 1)");

  // A reused telemetry object never carries a previous run's record.
  {
    ap::Telemetry t;
    ap::Options good;
    good.threads = 4U;
    rg::RootSink ok_sink = make_sink(root);
    check(ap::run_arwlf_parallel(*root.data, root.index, root.keys, plain, good, ok_sink, &t) ==
                  ap::Status::Completed &&
              t.threads.size() == 4U && t.cells != 0U,
          "telemetry filled by a completed run");
    ap::Options bad;
    bad.threads = 0U;
    rg::RootSink bad_sink = make_sink(root);
    check(ap::run_arwlf_parallel(*root.data, root.index, root.keys, plain, bad, bad_sink, &t) ==
                  ap::Status::InvalidConfiguration &&
              t.threads.empty() && t.units == 0U && t.cells == 0U && t.run_ns == 0U && t.mid_bits == 0U,
          "telemetry reset by InvalidConfiguration after a completed run");
  }
  check(ap::Options{}.grain == 1U && ap::Options{}.schedule == ap::Schedule::Steal && ap::Options{}.stats == nullptr &&
            ap::Options{}.steal_batches == 8U,
        "default: steal over grain-1 units, minimum claim 1/8 share");
  check(std::string(ap::status_label(ap::Status::PinFailed)) == "PinFailed" &&
            std::string(ap::schedule_label(ap::Schedule::Static)) == "static" &&
            std::string(ap::schedule_label(ap::Schedule::Steal)) == "steal",
        "labels");
}

void test_not_applicable() {
  Synthetic root = make_root(33U, 0x77U, 200U);  // W = 27 < 13 + 16
  rg::RootSink sink = make_sink(root);
  check(aw::run_arwlf(*root.data, root.index, root.keys, aw::Config{}, sink, nullptr) ==
            aw::Status::NotApplicable,
        "frozen: W < 29 is NotApplicable");
  for (const std::uint32_t threads : {1U, 4U}) {
    ap::Options o;
    o.threads = threads;
    rg::RootSink s = make_sink(root);
    s.digest.triples = 3U;
    check(ap::run_arwlf_parallel(*root.data, root.index, root.keys, aw::Config{}, o, s, nullptr) ==
                  ap::Status::NotApplicable &&
              s.digest.triples == 3U,
          "parallel: W < 29 is NotApplicable, sink untouched, T=" + std::to_string(threads));
  }
  // A telemetry object filled by a completed run is reset by NotApplicable.
  Synthetic good = make_root(69U, 0x0A12U, 300U);
  ap::Telemetry t;
  ap::Options o;
  o.threads = 3U;
  rg::RootSink ok_sink = make_sink(good);
  check(ap::run_arwlf_parallel(*good.data, good.index, good.keys, aw::Config{}, o, ok_sink, &t) ==
                ap::Status::Completed &&
            t.threads.size() == 3U && t.cells != 0U,
        "telemetry filled by a completed run");
  rg::RootSink na_sink = make_sink(root);
  check(ap::run_arwlf_parallel(*root.data, root.index, root.keys, aw::Config{}, o, na_sink, &t) ==
                ap::Status::NotApplicable &&
            t.threads.empty() && t.units == 0U && t.cells == 0U && t.run_ns == 0U && t.mid_bits == 0U,
        "telemetry reset by NotApplicable after a completed run");
}

// ---------------------------------------------------------------------------
// Synthetic exactness.
// ---------------------------------------------------------------------------
void test_exact(const std::uint32_t bits, const std::uint64_t seed, const std::size_t size, const std::uint32_t pool) {
  const std::string tag = "Q=" + std::to_string(bits) + " seed=" + std::to_string(seed) +
                          " pool=" + std::to_string(pool);
  Synthetic root = make_root(bits, seed, size, pool);
  const rg::OutputDigest expected = oracle(root);
  check(expected.triples >= 40U, tag + " planted solutions exist");
  const rg::RootSink proto = make_sink(root);
  for (const bool vector : {true, false}) {
    aw::Config config;
    config.use_avx2 = vector;
    config.account = true;
    const std::string vtag = tag + (vector ? " avx2" : " scalar");
    const Single single = run_single(*root.data, root.index, root.keys, config, proto);
    check(single.status == aw::Status::Completed && same_triples(expected, single.digest),
          vtag + " single-threaded run_arwlf == brute force");
    for (const ap::Schedule schedule : kSchedules) {
      for (const std::uint32_t grain : {1U, 2U, 8U, 64U}) {
        for (const std::uint32_t threads : {1U, 2U, 3U, 4U, 7U, 8U, 16U, 24U}) {
          // Grain 1 dynamic is one call per microproblem: keep it to a few
          // thread counts so the suite stays short.
          if (grain == 1U && schedule == ap::Schedule::Dynamic && threads != 1U && threads != 3U &&
              threads != 24U) {
            continue;
          }
          ap::Options o;
          o.threads = threads;
          o.schedule = schedule;
          o.grain = grain;
          const Parallel p = run_parallel(*root.data, root.index, root.keys, config, o, proto);
          compare(single, p, o, root.index, vtag);
          check(same_triples(expected, p.digest), vtag + " " + describe(o) + " == brute force");
          const std::uint32_t side = rg::kFamilies / grain;
          check(p.telemetry.units == side * side, vtag + " " + describe(o) + " every tile is a unit");
        }
      }
    }
    // Statistics computed once and reused: the same output and the same plan.
    const ap::FamilyStats stats = ap::family_stats(root.keys);
    for (const ap::Schedule schedule : kSchedules) {
      ap::Options o;
      o.threads = 5U;
      o.schedule = schedule;
      const Parallel fresh = run_parallel(*root.data, root.index, root.keys, config, o, proto);
      o.stats = &stats;
      const Parallel reused = run_parallel(*root.data, root.index, root.keys, config, o, proto);
      compare(single, reused, o, root.index, vtag + " reused stats");
      check(reused.telemetry.predicted_rows == fresh.telemetry.predicted_rows &&
                reused.telemetry.units == fresh.telemetry.units,
            vtag + " " + describe(o) + ": reused statistics give the same plan");
    }
    // Parallel Steal's minimum claim at both extremes. With one worker,
    // batching is unnecessary regardless of that setting.
    for (const std::uint32_t batches : {1U, 100000U}) {
      for (const std::uint32_t threads : {1U, 3U, 24U}) {
        ap::Options o;
        o.threads = threads;
        o.steal_batches = batches;
        const Parallel p = run_parallel(*root.data, root.index, root.keys, config, o, proto);
        compare(single, p, o, root.index, vtag + " steal_batches=" + std::to_string(batches));
        if (threads == 1U) {
          const ap::ThreadTelemetry totals = sum_threads(p.telemetry);
          check(p.telemetry.units > 1U && totals.calls == 1U && totals.steals == 0U,
                vtag + " steal_batches=" + std::to_string(batches) +
                    ": one worker processes all units in one frozen call with no steals");
        }
      }
    }
  }

  // Declared subsample and empty selection.
  const aw::Config config;
  for (const std::uint32_t count : {700U, 1U, 0U}) {
    rg::select_microproblems(root.index, count);
    const rg::OutputDigest sub = oracle(root);
    const Single single = run_single(*root.data, root.index, root.keys, config, proto);
    for (const ap::Schedule schedule : kSchedules) {
      for (const std::uint32_t grain : {1U, 4U}) {
        ap::Options o;
        o.threads = 5U;
        o.schedule = schedule;
        o.grain = grain;
        const Parallel p = run_parallel(*root.data, root.index, root.keys, config, o, proto);
        const std::string where = tag + " subsample " + std::to_string(count);
        compare(single, p, o, root.index, where);
        check(same_triples(sub, p.digest), where + " " + describe(o) + " == brute force");
        if (count == 0U) {
          check(p.telemetry.units == 0U && p.telemetry.launched == 0U && sum_threads(p.telemetry).calls == 0U &&
                    p.digest.triples == 0U,
                where + " " + describe(o) + ": no units, no threads, no calls, empty output");
        }
      }
    }
  }
  rg::select_microproblems(root.index, 4096U);

  // The driver adds to the sink instead of resetting it, as run_arwlf does.
  {
    const Single single = run_single(*root.data, root.index, root.keys, config, proto);
    rg::RootSink sink = make_sink(root);
    sink.digest.triples = 5U;
    sink.digest.triple_sum = 11U;
    sink.digest.triple_xor = 0x5555U;
    ap::Options o;
    o.threads = 6U;
    check(ap::run_arwlf_parallel(*root.data, root.index, root.keys, config, o, sink, nullptr) ==
                  ap::Status::Completed &&
              sink.digest.triples == single.digest.triples + 5U &&
              sink.digest.triple_sum == single.digest.triple_sum + 11U &&
              sink.digest.triple_xor == (single.digest.triple_xor ^ 0x5555U),
          tag + " output is added to a non-empty sink");
  }
}

// ---------------------------------------------------------------------------
// Witness replay.
// ---------------------------------------------------------------------------
void test_witness_replays() {
  constexpr std::uint32_t positive_cells = 12U;
  Synthetic root;
  root.bits = 47U;
  root.lists[0] = {{0U, 0U}, {0U, 0U}};
  for (std::uint32_t t = 0U; t <= positive_cells; ++t) {
    root.lists[1].push_back({t, 0U});
    if (t < positive_cells) {
      root.lists[2].push_back({t, 0U});
    }
  }
  finish(root);
  root.index.selected.fill(0U);
  root.index.selected_count = positive_cells + 1U;
  for (std::uint32_t t = 0U; t < root.index.selected_count; ++t) {
    root.index.selected[t] = 1U;
  }

  // The root target is zero. The Y keys are -C mod 2^47, so the original
  // C residues in the authority tables are the negatives of those keys.
  rg::tt::AuthorityTables authority;
  authority.ok = true;
  authority.n = root.bits;
  authority.quotient_bits = root.bits;
  authority.residue_words = 2U;
  authority.root_target = {0U, 0U};
  for (std::size_t list = 0U; list < root.lists.size(); ++list) {
    authority.list_sizes[list] = root.lists[list].size();
    for (const Value value : root.lists[list]) {
      const std::uint64_t residue = list == 2U ? mask_value(Value{0U - value.lo, 0U}, root.bits).lo : value.lo;
      authority.quotient[list].push_back(static_cast<std::uint32_t>(residue));
      authority.residue[list].push_back(static_cast<std::uint32_t>(residue));
      authority.residue[list].push_back(static_cast<std::uint32_t>(residue >> 32U));
    }
  }
  rg::RootSink proto = make_sink(root);
  proto.authority = &authority;
  aw::Config config;
  config.use_avx2 = false;
  config.account = true;
  const Single single = run_single(*root.data, root.index, root.keys, config, proto);
  std::vector<ap::Witness> expected;
  for (ter::EntryId q = 0U; q < 2U; ++q) {
    for (ter::EntryId t = 0U; t < positive_cells; ++t) {
      expected.push_back({q, t, t});
    }
  }
  check(single.status == aw::Status::Completed && single.witnesses == expected,
        "witness replay fixture: two exact witnesses in each positive tile");
  rg::RootIndex miss_index;
  miss_index.selected[positive_cells] = 1U;
  miss_index.selected_count = 1U;
  const Single miss = run_single(*root.data, miss_index, root.keys, config, proto);
  check(miss.status == aw::Status::Completed && miss.witnesses.empty() && miss.telemetry.index_bytes != 0U,
        "witness replay fixture: the non-matching tile still builds a cache");

  // Witnesses spread over several threads: each thread sorts its run and the
  // caller merges the runs.  13 units (grain 1): T = 24 starts only 13 threads.
  // Static gives every started thread a nonempty contiguous range and only the
  // cheap empty-Y cell (0, 12) can make up a range alone, so at least two and
  // at most min(T, 12) threads hold witnesses.
  for (const ap::Schedule schedule : kSchedules) {
    for (const std::uint32_t threads : {2U, 3U, 7U, 24U}) {
      ap::Options o;
      o.threads = threads;
      o.schedule = schedule;
      o.grain = 1U;
      o.witness_reserve = 0U;
      const Parallel p = run_parallel(*root.data, root.index, root.keys, config, o, proto);
      compare(single, p, o, root.index, "witness merge");
      check(p.witnesses == expected, "witness merge " + describe(o) + ": sorted merge == expected");
      if (schedule == ap::Schedule::Static) {
        std::uint32_t holding = 0U;
        for (const ap::ThreadTelemetry& th : p.telemetry.threads) {
          holding += th.witnesses != 0U ? 1U : 0U;
        }
        check(holding >= 2U && holding <= std::min(threads, positive_cells),
              "witness merge " + describe(o) + ": runs from 2..min(T, 12) threads are merged");
      }
    }
  }

  for (const ap::Schedule schedule : kSchedules) {
    ap::Options o;
    o.schedule = schedule;
    o.grain = 1U;  // one unit per cell: the replay counts below are per cell
    o.witness_reserve = 0U;
    const std::string where = "witness replay " + describe(o);
    const Parallel p = run_parallel(*root.data, root.index, root.keys, config, o, proto);
    compare(single, p, o, root.index, "witness replay");
    rg::RootSink bare = proto;
    ap::Telemetry counting;
    check(ap::run_arwlf_parallel(*root.data, root.index, root.keys, config, o, bare, &counting) ==
                  ap::Status::Completed &&
              same_digest(bare.digest, single.digest) && counting.threads.size() == 1U,
          where + ": counting-only control");
    if (p.telemetry.threads.size() != 1U || counting.threads.size() != 1U) {
      continue;
    }
    const ap::ThreadTelemetry& replay = p.telemetry.threads.front();
    const ap::ThreadTelemetry& baseline = counting.threads.front();
    // One thread: Static makes one call; Dynamic one per cell, 12 positive;
    // Steal halves its range, so its positive calls depend only on the plan.
    const std::uint32_t positive_calls = schedule == ap::Schedule::Static    ? 1U
                                         : schedule == ap::Schedule::Dynamic ? positive_cells
                                                                             : replay.witness_calls;
    check(replay.witness_calls == positive_calls && replay.witness_calls >= 1U && baseline.witness_calls == 0U,
          where + ": every positive call replays once and the empty tile never replays separately");
    check(replay.index_bytes_sum == baseline.index_bytes_sum + replay.witness_index_bytes_sum &&
              replay.index_bytes_max == baseline.index_bytes_max && replay.calls == baseline.calls &&
              replay.family_builds == baseline.family_builds && replay.witness_family_builds != 0U &&
              baseline.witness_family_builds == 0U && baseline.witness_pieces == 0U,
          where + ": the counting pass is unchanged; replay builds and bytes are reported on top");
    if (schedule == ap::Schedule::Dynamic) {
      // Single-cell calls replay whole: every positive cell exactly once.
      check(replay.witness_pieces == positive_cells &&
                replay.witness_index_bytes_sum + miss.telemetry.index_bytes == baseline.index_bytes_sum,
            where + ": a one-unit call replays as one piece");
    }
    check(replay.witness_reserve_ns <= replay.witness_ns &&
              replay.witness_build_ns <= replay.witness_ns - replay.witness_reserve_ns &&
              replay.witness_build_ns <= replay.build_ns,
          where + ": growth and rebuild time are included in the reported totals");
    check(replay.witness_buffer_growths != 0U &&
              (schedule == ap::Schedule::Static    ? replay.witness_buffer_growths == 1U
               : schedule == ap::Schedule::Dynamic ? replay.witness_buffer_growths < positive_calls
                                                   : replay.witness_buffer_growths <= positive_calls),
          where + ": geometric capacity growth amortizes successive positive calls");
    check(baseline.witness_buffer_growths == 0U && baseline.witness_ns == 0U && baseline.witness_reserve_ns == 0U &&
              baseline.witness_build_ns == 0U && baseline.witness_index_bytes_sum == 0U,
          where + ": a digest-only run incurs no witness costs");

    o.witness_reserve = expected.size();
    const Parallel reserved = run_parallel(*root.data, root.index, root.keys, config, o, proto);
    check(reserved.status == ap::Status::Completed && reserved.witnesses == expected &&
              same_digest(reserved.digest, single.digest) && reserved.telemetry.threads.size() == 1U &&
              reserved.telemetry.threads.front().witness_calls == positive_calls &&
              reserved.telemetry.threads.front().witness_buffer_growths == 0U &&
              reserved.telemetry.threads.front().witness_reserve_ns == 0U,
          where + ": a sufficient initial reserve avoids all in-worker growth");
  }

  // Early stop.  One static call over (0, 0) (first on the Hilbert curve, two
  // witnesses) and (0, 12) (no witness): the replay splits it into two pieces
  // and stops after the first, so (0, 12) is never rebuilt for the replay.
  {
    rg::RootIndex two;
    two.selected[0] = 1U;
    two.selected[positive_cells] = 1U;
    two.selected_count = 2U;
    const Single pair = run_single(*root.data, two, root.keys, config, proto);
    const std::vector<ap::Witness> first = {{0U, 0U, 0U}, {1U, 0U, 0U}};
    check(pair.status == aw::Status::Completed && pair.witnesses == first,
          "early stop fixture: cell (0, 0) holds the only two witnesses");
    ap::Options o;
    o.schedule = ap::Schedule::Static;
    o.grain = 1U;
    const Parallel p = run_parallel(*root.data, two, root.keys, config, o, proto);
    compare(pair, p, o, two, "early stop");
    const ap::ThreadTelemetry& th = p.telemetry.threads.front();
    check(p.witnesses == first && th.witness_calls == 1U && th.witness_pieces == 1U &&
              th.witness_family_builds == 3U && th.family_builds == 5U &&
              th.witness_index_bytes_sum < th.index_bytes_sum - th.witness_index_bytes_sum,
          "early stop: the replay runs only the piece holding the witnesses");
  }
}

// ---------------------------------------------------------------------------
// Processor preference order (bench_host::preference_order), on injected
// classes, against an independent restatement of the pin rule.
// ---------------------------------------------------------------------------
// The pre-2026-12-11 pin_to_p_core loop, kept verbatim as the oracle for the
// first processor of the order.
int old_pin_choice(const std::vector<int>& efficiency, const std::vector<int>& scheduling) {
  int best_class = -1;
  int best_scheduling = -1;
  int chosen = -1;
  for (std::size_t cpu = 0U; cpu < efficiency.size(); ++cpu) {
    const int c = efficiency[cpu];
    const int s = bench_host::class_of(scheduling, static_cast<int>(cpu));
    if (c >= 0 && (c > best_class || (c == best_class && s >= best_scheduling))) {
      best_class = c;
      best_scheduling = s;
      chosen = static_cast<int>(cpu);
    }
  }
  return chosen;
}

void test_preference_order() {
  // Reference host (Core Ultra 9 275HX): P-cores 0,1,10,11,12,13,22,23; 12 and
  // 13 favored; group-0 vectors padded to 64 with -1 as the queries return.
  const std::vector<int> p_cores = {0, 1, 10, 11, 12, 13, 22, 23};
  std::vector<int> efficiency(64, -1);
  std::vector<int> scheduling(64, -1);
  for (int cpu = 0; cpu < 24; ++cpu) {
    const bool p = std::find(p_cores.begin(), p_cores.end(), cpu) != p_cores.end();
    efficiency[static_cast<std::size_t>(cpu)] = p ? 1 : 0;
    scheduling[static_cast<std::size_t>(cpu)] = cpu == 12 || cpu == 13 ? 2 : p ? 1 : 0;
  }
  const std::vector<int> expected = {13, 12, 23, 22, 11, 10, 1,  0,  21, 20, 19, 18,
                                     17, 16, 15, 14, 9,  8,  7, 6,  5,  4,  3,  2};
  check(bench_host::preference_order(efficiency, scheduling) == expected,
        "preference order, reference host: favored 13, 12, then P-cores by number down, then E-cores");
  const std::vector<int> no_scheduling = bench_host::preference_order(efficiency, {});
  check(std::vector<int>(no_scheduling.begin(), no_scheduling.begin() + 8) ==
            std::vector<int>({23, 22, 13, 12, 11, 10, 1, 0}),
        "preference order without scheduling classes: highest number first (the rule before 2026-12-10)");
  check(bench_host::preference_order(std::vector<int>(64, -1), scheduling).empty() &&
            bench_host::preference_order({}, {}).empty(),
        "preference order: processors without an efficiency class are left out");
  std::vector<int> partial = scheduling;
  partial[22] = -1;
  const std::vector<int> partial_order = bench_host::preference_order(efficiency, partial);
  check(partial_order[0] == 13 && partial_order[1] == 12 && partial_order[2] == 23 && partial_order[7] == 22,
        "preference order: an unknown scheduling class ranks below every known one");

  // The first processor equals the old pin rule on random class layouts.
  std::uint64_t state = 0x5EEDF00DULL;
  const auto next = [&state]() {
    state += 0x9E3779B97F4A7C15ULL;
    std::uint64_t z = state;
    z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31U);
  };
  bool same = true;
  for (int trial = 0; trial < 2000; ++trial) {
    const std::size_t size = static_cast<std::size_t>(next() % 65U);
    std::vector<int> e(size);
    std::vector<int> s(static_cast<std::size_t>(next() % 65U));
    for (int& v : e) {
      v = static_cast<int>(next() % 4U) - 1;
    }
    for (int& v : s) {
      v = static_cast<int>(next() % 4U) - 1;
    }
    const std::vector<int> order = bench_host::preference_order(e, s);
    const int front = order.empty() ? -1 : order.front();
    std::size_t known = 0U;
    for (const int v : e) {
      known += v >= 0 ? 1U : 0U;
    }
    same = same && front == old_pin_choice(e, s) && order.size() == known;
  }
  check(same, "preference order: first processor == the previous pin_to_p_core loop (2,000 random layouts)");

#if defined(_WIN32)
  const std::vector<int> host =
      bench_host::preference_order(bench_host::efficiency_classes(), bench_host::scheduling_classes());
  const ap::CpuClasses classes = ap::cpu_classes();
  std::vector<int> joined = classes.performance;
  joined.insert(joined.end(), classes.efficiency.begin(), classes.efficiency.end());
  std::cout << "# preference order:";
  for (const int cpu : host) {
    std::cout << ' ' << cpu;
  }
  std::cout << '\n';
  check(!host.empty() && joined == host,
        "Windows: cpu_classes lists P-cores then E-cores in preference order");
#endif
}

// ---------------------------------------------------------------------------
// Pinning.
// ---------------------------------------------------------------------------
void test_pinning() {
  Synthetic root = make_root(69U, 0x9876U, 600U, 16U);
  const rg::RootSink proto = make_sink(root);
  const Single single = run_single(*root.data, root.index, root.keys, aw::Config{}, proto);
  const ap::CpuClasses classes = ap::cpu_classes();
#if defined(_WIN32)
  std::cout << "# cpu classes: " << classes.performance.size() << " performance, " << classes.efficiency.size()
            << " efficiency\n";
  check(!classes.performance.empty(), "Windows: efficiency classes are reported");
  for (const std::vector<int>* cpus : {&classes.performance, &classes.efficiency}) {
    if (cpus->empty()) {
      continue;
    }
    const std::string kind = cpus == &classes.performance ? "P-cores" : "E-cores";
    for (const ap::Schedule schedule : kSchedules) {
      ap::Options o;
      o.threads = static_cast<std::uint32_t>(cpus->size());
      o.schedule = schedule;
      o.grain = 4U;
      o.cpus = *cpus;
      const Parallel p = run_parallel(*root.data, root.index, root.keys, aw::Config{}, o, proto);
      check(p.status == ap::Status::Completed && same_digest(single.digest, p.digest),
            "pinned to " + kind + " " + describe(o) + ": output == single-threaded");
      bool pinned = p.telemetry.threads.size() == cpus->size();
      for (std::size_t i = 0U; pinned && i < cpus->size(); ++i) {
        const ap::ThreadTelemetry& th = p.telemetry.threads[i];
        pinned = th.cpu_requested == (*cpus)[i] && th.cpu_start == (*cpus)[i] && th.cpu_end == (*cpus)[i];
      }
      check(pinned, "pinned to " + kind + " " + describe(o) + ": every thread ran on its processor");
    }
  }
#else
  ap::Options o;
  o.threads = 2U;
  o.cpus = {0, 1};
  rg::RootSink sink = make_sink(root);
  sink.digest.triples = 9U;
  check(ap::run_arwlf_parallel(*root.data, root.index, root.keys, aw::Config{}, o, sink, nullptr) ==
                ap::Status::PinFailed &&
            sink.digest.triples == 9U,
        "no pinning support: PinFailed, sink untouched");
  static_cast<void>(single);
  static_cast<void>(classes);
#endif
}

// ---------------------------------------------------------------------------
// Authentic anchor.
// ---------------------------------------------------------------------------
void test_anchor(rg::Workload& w) {
  rg::RootIndex index;
  rg::build_root_index(*w.data, index);
  rg::RadixTables tables;
  tables.allocate();
  rg::select_microproblems(index, 1U);
  std::uint32_t anchor = ac::kCells;
  for (std::uint32_t cell = 0U; cell < ac::kCells; ++cell) {
    anchor = index.selected[cell] != 0U ? cell : anchor;
  }
  const ac::PlantedTargets planted(w, anchor, ac::Plant{ac::PlantKind::Positive, 1U, 0xB1A57002ULL});
  check(planted.expected().size() == 1U, "anchor: one planted output");
  const a64::FamilyKeys keys = a64::build_family_keys(w);
  check(keys.ok, "anchor: family keys");
  rg::build_root_index(*w.data, index);
  wr::select_all(index);

  rg::RootSink proto;
  proto.data = w.data.get();
  proto.index = &index;
  proto.authority = &w.authority;
  proto.reset();

  // Independent authority: frozen K2 over the whole root.
  const wr::Pass k2 = wr::run_selection(wr::Backend::K2, *w.data, index, keys, tables, w.authority);
  check(std::includes(k2.witnesses.begin(), k2.witnesses.end(), planted.expected().begin(),
                      planted.expected().end()),
        "anchor: K2 reports the planted output");
  const Single single = run_single(*w.data, index, keys, aw::Config{}, proto);
  check(single.status == aw::Status::Completed && single.witnesses == k2.witnesses &&
            single.digest.residue == k2.digest.residue && single.digest.structural == k2.digest.structural,
        "anchor: single-threaded ARWLF == K2");
  std::cout << "# anchor cell " << anchor << ": " << k2.witnesses.size() << " residue-exact outputs\n";
  std::cout << "# anchor rows: measured " << single.telemetry.rows << ", main " << single.telemetry.main_rows;

  // Report, 24 threads: cost model against measured rows, and the families
  // each schedule builds (minimum: one build per distinct family).
  {
    const Families least = families_of(index);
    struct Case {
      ap::Schedule schedule;
      std::uint32_t grain;
    };
    for (const Case c : {Case{ap::Schedule::Steal, 1U}, Case{ap::Schedule::Static, 1U},
                         Case{ap::Schedule::Dynamic, 4U}, Case{ap::Schedule::Dynamic, 1U}}) {
      ap::Options o;
      o.threads = 24U;
      o.schedule = c.schedule;
      o.grain = c.grain;
      const Parallel p = run_parallel(*w.data, index, keys, aw::Config{}, o, proto);
      compare(single, p, o, index, "anchor report");
      const ap::ThreadTelemetry s = sum_threads(p.telemetry);
      if (c.schedule == ap::Schedule::Steal) {
        std::cout << ", predicted " << static_cast<std::uint64_t>(p.telemetry.predicted_rows) << '\n';
      }
      std::uint64_t build_ns = 0U;
      std::uint64_t busy_ns = 0U;
      std::uint64_t slowest_ns = 0U;
      for (const ap::ThreadTelemetry& th : p.telemetry.threads) {
        build_ns += th.build_ns;
        busy_ns += th.wall_ns;
        slowest_ns = std::max(slowest_ns, th.wall_ns);
      }
      std::cout << "# anchor " << describe(o) << ": " << s.calls << " calls, " << s.family_builds
                << " family builds (" << s.y_builds << " Y; minimum " << least.all << " / " << least.y << "), "
                << s.steals << " steals; builds " << build_ns / 1000000U << " of " << busy_ns / 1000000U
                << " thread-ms; run " << p.telemetry.run_ns / 1000000U << " ms, mean thread "
                << busy_ns / 24U / 1000000U << " ms, slowest " << slowest_ns / 1000000U << " ms\n";
    }
  }

  for (const ap::Schedule schedule : kSchedules) {
    for (const std::uint32_t grain : {1U, 8U, 64U}) {
      for (const std::uint32_t threads : {1U, 2U, 4U, 8U, 24U}) {
        ap::Options o;
        o.threads = threads;
        o.schedule = schedule;
        o.grain = grain;
        const Parallel p = run_parallel(*w.data, index, keys, aw::Config{}, o, proto);
        compare(single, p, o, index, "anchor");
        check(p.witnesses == k2.witnesses && p.digest.residue == k2.digest.residue &&
                  p.digest.residue_sum == k2.digest.residue_sum && p.digest.structural == k2.digest.structural,
              "anchor " + describe(o) + ": witnesses and residue/structural survivors == K2");
      }
    }
  }

  // Zero initial reserve: every witness buffer is sized by the counted reserve
  // alone.  And no buffer in the caller's sink: no rerun, same digest.
  for (const ap::Schedule schedule : kSchedules) {
    ap::Options o;
    o.threads = 8U;
    o.schedule = schedule;
    o.grain = 4U;
    o.witness_reserve = 0U;
    const Parallel p = run_parallel(*w.data, index, keys, aw::Config{}, o, proto);
    compare(single, p, o, index, "anchor reserve 0");
    check(p.witnesses == k2.witnesses, "anchor reserve 0 " + describe(o) + ": witnesses == K2");
    rg::RootSink bare = proto;
    bare.witnesses = nullptr;
    bare.reset();
    ap::Telemetry t;
    check(ap::run_arwlf_parallel(*w.data, index, keys, aw::Config{}, o, bare, &t) == ap::Status::Completed &&
              same_digest(bare.digest, single.digest) && sum_threads(t).witness_calls == 0U,
          "anchor no witness buffer " + describe(o) + ": same digest, no rerun");
  }

  // Root scalar oracle on a declared subsample that contains the planted cell.
  rg::select_microproblems(index, 64U);
  index.selected_count += index.selected[anchor] == 0U ? 1U : 0U;
  index.selected[anchor] = 1U;
  rg::RootSink oracle_sink = proto;
  std::vector<ap::Witness> oracle_witnesses;
  oracle_sink.witnesses = &oracle_witnesses;
  oracle_sink.reset();
  rg::run_oracle(*w.data, index, oracle_sink);
  std::sort(oracle_witnesses.begin(), oracle_witnesses.end());
  check(std::includes(oracle_witnesses.begin(), oracle_witnesses.end(), planted.expected().begin(),
                      planted.expected().end()),
        "anchor subsample: the root scalar oracle reports the planted output");
  for (const ap::Schedule schedule : kSchedules) {
    ap::Options o;
    o.threads = 8U;
    o.schedule = schedule;
    o.grain = 2U;
    const Parallel p = run_parallel(*w.data, index, keys, aw::Config{}, o, proto);
    check(p.status == ap::Status::Completed && p.witnesses == oracle_witnesses &&
              p.digest.residue == oracle_sink.digest.residue &&
              p.digest.residue_sum == oracle_sink.digest.residue_sum &&
              p.digest.structural == oracle_sink.digest.structural,
          "anchor subsample " + describe(o) + ": witnesses and residue/structural survivors == root scalar oracle");
  }
  wr::select_all(index);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 1) {
    test_validation();
    test_not_applicable();
    test_exact(69U, 0x1234U, 2000U, 0U);
    test_exact(47U, 0x5555U, 2000U, 0U);
    test_exact(69U, 0x9876U, 600U, 16U);
    test_exact(47U, 0x2727U, 600U, 1U);
    test_witness_replays();
    test_preference_order();
    test_pinning();
    std::cout << "ter_arwlf_parallel_tests (synthetic): " << g_checks << " checks, " << g_failures
              << " failures\n";
    return g_failures == 0U ? 0 : 1;
  }
  if (argc != 2) {
    std::cerr << "usage: ter_arwlf_parallel_tests [<n=72 root snapshot>]\n";
    return 2;
  }
  if (!std::filesystem::exists(argv[1])) {
    std::cout << "SKIPPED: snapshot " << argv[1] << " not present\n";
    return 77;
  }
  auto workload = rg::load_snapshot_workload(argv[1], /*with_authority=*/true);
  if (workload->status != rg::WorkloadStatus::Completed || !workload->authority.ok) {
    std::cerr << "FAIL: snapshot did not load as an authentic root with authority\n";
    return 1;
  }
  test_anchor(*workload);
  std::cout << "ter_arwlf_parallel_tests (anchor): " << g_checks << " checks, " << g_failures << " failures\n";
  return g_failures == 0U ? 0 : 1;
}
