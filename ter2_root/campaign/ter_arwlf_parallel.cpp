#include "ter_arwlf_parallel.hpp"

#include "ter_bench_host.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <exception>
#include <latch>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace ter::arwlf_parallel {
namespace {

using Clock = std::chrono::steady_clock;

constexpr std::size_t kLine = 64U;

[[nodiscard]] std::uint64_t ns_since(const Clock::time_point start) noexcept {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
}

// Every OutputDigest field is a count or a multiset hash that adds mod 2^64,
// except triple_xor.  A field added to the frozen struct must be merged here.
static_assert(sizeof(rg::OutputDigest) == 14U * sizeof(std::uint64_t),
              "OutputDigest changed: update merge()");

void merge(rg::OutputDigest& into, const rg::OutputDigest& from) noexcept {
  into.pair_hits += from.pair_hits;
  into.group_emissions += from.group_emissions;
  into.triples += from.triples;
  into.full_q += from.full_q;
  into.residue += from.residue;
  into.structural += from.structural;
  into.residue_sum += from.residue_sum;
  into.pair_sum += from.pair_sum;
  into.group_sum += from.group_sum;
  into.triple_sum += from.triple_sum;
  into.triple_xor ^= from.triple_xor;
  into.triple_sum2 += from.triple_sum2;
  into.residual_mismatches += from.residual_mismatches;
  into.directory_misses += from.directory_misses;
}

// Fourteen uint64_t fields and no padding (asserted above): bytewise equality
// is field-wise equality.
[[nodiscard]] bool same_digest(const rg::OutputDigest& a, const rg::OutputDigest& b) noexcept {
  return std::memcmp(&a, &b, sizeof(rg::OutputDigest)) == 0;
}

void accumulate_build(ThreadTelemetry& into, const aw::Telemetry& from) noexcept {
  into.build_ns += from.build_ns;
  into.index_bytes_sum += from.index_bytes;
  into.index_bytes_max = std::max(into.index_bytes_max, from.index_bytes);
}

void accumulate(ThreadTelemetry& into, const aw::Telemetry& from) noexcept {
  ++into.calls;
  accumulate_build(into, from);
  into.logical_pairs += from.logical_pairs;
  into.rows += from.rows;
  into.main_rows += from.main_rows;
  into.filter_survivors += from.filter_survivors;
  into.projected_hits += from.projected_hits;
  into.fast_hits += from.fast_hits;
  into.full_hits += from.full_hits;
  into.leaf_triples += from.leaf_triples;
  into.packets += from.packets;
  into.lanes += from.lanes;
}

// ---------------------------------------------------------------------------
// Cost model and plan (policy only; see the header).
// ---------------------------------------------------------------------------
constexpr std::uint32_t kLeafMask = aw::kLeaves - 1U;

// Statistics of the families whose bit is set in x_mask / y_mask.
void fill_stats(const a64::FamilyKeys& keys, const std::uint64_t x_mask, const std::uint64_t y_mask,
                FamilyStats& out) {
  out.keys = &keys;
  std::vector<std::uint32_t> count(aw::kLeaves);
  for (std::uint32_t f = 0U; f < rg::kFamilies; ++f) {
    const bool want_x = ((x_mask >> f) & 1U) != 0U;
    const bool want_y = ((y_mask >> f) & 1U) != 0U;
    if (want_y) {
      std::fill(count.begin(), count.end(), 0U);
      for (const std::uint64_t key : keys.key[2][f]) {
        ++count[key & kLeafMask];
      }
      out.y_leaves[f] = static_cast<std::uint32_t>(
          std::count_if(count.begin(), count.end(), [](const std::uint32_t c) { return c != 0U; }));
    }
    if (want_x) {
      std::fill(count.begin(), count.end(), 0U);
      for (const std::uint64_t key : keys.key[1][f]) {
        ++count[key & kLeafMask];
      }
      std::uint64_t blocks = 0U;  // 16-lane blocks past each leaf's first
      for (const std::uint32_t c : count) {
        blocks += c > aw::kPacket ? (c + aw::kPacket - 1U) / aw::kPacket - 1U : 0U;
      }
      out.x_overflow[f] = static_cast<double>(blocks) / static_cast<double>(aw::kLeaves);
    }
  }
}

// Position of tile (x, y) on the Hilbert curve over an n x n grid (n a power
// of two): consecutive positions are adjacent tiles, and every aligned run of
// 4^k positions is a 2^k x 2^k block.
[[nodiscard]] std::uint32_t hilbert(const std::uint32_t n, std::uint32_t x, std::uint32_t y) noexcept {
  std::uint32_t d = 0U;
  for (std::uint32_t s = n / 2U; s > 0U; s /= 2U) {
    const std::uint32_t rx = (x & s) != 0U ? 1U : 0U;
    const std::uint32_t ry = (y & s) != 0U ? 1U : 0U;
    d += s * s * ((3U * rx) ^ ry);
    if (ry == 0U) {
      if (rx == 1U) {
        x = n - 1U - x;
        y = n - 1U - y;
      }
      std::swap(x, y);
    }
  }
  return d;
}

struct Unit {
  std::uint32_t tile = 0;   // ts * (64 / grain) + tt
  std::uint32_t cells = 0;  // selected cells of the tile
  std::uint32_t key = 0;    // Hilbert position (Static, Steal)
  double cost = 0.0;        // cost model, summed over its cells
};

struct Plan {
  std::vector<Unit> units;    // in schedule order
  std::vector<double> prefix; // prefix[k] = cost of units [0, k)
  double predicted_rows = 0.0;
};

Plan make_plan(const rg::RootIndex& index, const a64::FamilyKeys& keys, const FamilyStats* given,
               const std::uint32_t grain, const Schedule schedule) {
  std::uint64_t x_mask = 0U;
  std::uint64_t y_mask = 0U;
  for (std::uint32_t s = 0U; s < rg::kFamilies; ++s) {
    for (std::uint32_t t = 0U; t < rg::kFamilies; ++t) {
      if (index.active(s, t)) {
        x_mask |= std::uint64_t{1} << t;
        y_mask |= std::uint64_t{1} << ((s + t) & (rg::kFamilies - 1U));
      }
    }
  }
  FamilyStats local;
  if (given == nullptr) {
    fill_stats(keys, x_mask, y_mask, local);
  }
  const FamilyStats& stats = given != nullptr ? *given : local;

  Plan plan;
  const std::uint32_t side = rg::kFamilies / grain;
  plan.units.reserve(static_cast<std::size_t>(side) * side);
  for (std::uint32_t tile = 0U; tile < side * side; ++tile) {
    Unit unit;
    unit.tile = tile;
    unit.key = hilbert(side, tile / side, tile % side);
    const std::uint32_t s0 = (tile / side) * grain;
    const std::uint32_t t0 = (tile % side) * grain;
    for (std::uint32_t s = s0; s < s0 + grain; ++s) {
      for (std::uint32_t t = t0; t < t0 + grain; ++t) {
        if (!index.active(s, t)) {
          continue;
        }
        const std::uint32_t u = (s + t) & (rg::kFamilies - 1U);
        const auto q = static_cast<double>(keys.key[0][s].size());
        const double rows = q * static_cast<double>(stats.y_leaves[u]) * (1.0 + stats.x_overflow[t]);
        const double build = kBuildRowsPerKey *
                             (q + static_cast<double>(keys.key[1][t].size()) +
                              static_cast<double>(keys.key[2][u].size()) + static_cast<double>(aw::kLeaves)) /
                             static_cast<double>(rg::kFamilies);
        ++unit.cells;
        unit.cost += rows + build;
        plan.predicted_rows += rows;
      }
    }
    if (unit.cells != 0U) {
      plan.units.push_back(unit);
    }
  }
  if (schedule == Schedule::Dynamic) {  // largest first, ties by tile id
    std::sort(plan.units.begin(), plan.units.end(), [](const Unit& a, const Unit& b) {
      return a.cost != b.cost ? a.cost > b.cost : a.tile < b.tile;
    });
  } else {  // Hilbert keys are a permutation of the tiles: no ties
    std::sort(plan.units.begin(), plan.units.end(), [](const Unit& a, const Unit& b) { return a.key < b.key; });
  }
  plan.prefix.resize(plan.units.size() + 1U);
  plan.prefix[0] = 0.0;
  for (std::size_t k = 0U; k < plan.units.size(); ++k) {
    plan.prefix[k + 1U] = plan.prefix[k] + plan.units[k].cost;
  }
  return plan;
}

// Cuts units [b, e) into `parts` contiguous, nonempty groups of near-equal
// cost (1 <= parts <= e - b): group i ends at the first unit boundary whose
// prefix cost reaches (i + 1) / parts of the range, clamped so every group
// keeps at least one unit.  bounds[0] = b, bounds[parts] = e.
void split_even(const std::vector<double>& prefix, const std::uint32_t b, const std::uint32_t e,
                const std::uint32_t parts, std::uint32_t* const bounds) noexcept {
  bounds[0] = b;
  bounds[parts] = e;
  const double base = prefix[b];
  const double span = prefix[e] - base;
  for (std::uint32_t i = 1U; i < parts; ++i) {
    const double target = base + span * static_cast<double>(i) / static_cast<double>(parts);
    const auto first = prefix.begin() + static_cast<std::ptrdiff_t>(b) + 1;
    const auto last = prefix.begin() + static_cast<std::ptrdiff_t>(e);
    auto at = static_cast<std::uint32_t>(std::lower_bound(first, last, target) - prefix.begin());
    at = std::max(at, bounds[i - 1U] + 1U);
    at = std::min(at, e - (parts - i));
    bounds[i] = at;
  }
}

// The cost midpoint of [b, e), e - b >= 2: the front half is [b, mid).
[[nodiscard]] std::uint32_t half(const std::vector<double>& prefix, const std::uint32_t b,
                                 const std::uint32_t e) noexcept {
  std::uint32_t bounds[3];
  split_even(prefix, b, e, 2U, bounds);
  return bounds[1];
}

[[nodiscard]] bool valid_options(const Options& options, const aw::Config& config, const a64::FamilyKeys& keys) {
  if (options.threads == 0U || options.threads > kMaxThreads) {
    return false;
  }
  if (options.schedule != Schedule::Static && options.schedule != Schedule::Dynamic &&
      options.schedule != Schedule::Steal) {
    return false;
  }
  const std::uint32_t g = options.grain;
  if (g == 0U || g > rg::kFamilies || (g & (g - 1U)) != 0U) {
    return false;
  }
  if (options.stats != nullptr && options.stats->keys != &keys) {
    return false;
  }
  if (options.steal_batches == 0U) {
    return false;
  }
  if (!options.cpus.empty()) {
    if (options.cpus.size() < options.threads) {
      return false;
    }
    std::uint64_t used = 0U;
    for (const int cpu : options.cpus) {
      if (cpu < 0 || cpu >= 64) {
        return false;
      }
      const std::uint64_t bit = std::uint64_t{1} << static_cast<unsigned>(cpu);
      if ((used & bit) != 0U) {
        return false;
      }
      used |= bit;
    }
  }
  // Per-call measurements whose meaning changes when the selection is split.
  return config.guard_ns_per_pair == 0.0 && config.guard_survivor_rate == 0.0 && config.work_divisor <= 1U;
}

[[nodiscard]] bool pin_current_thread(const int cpu) noexcept {
#if defined(_WIN32)
  return SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << static_cast<unsigned>(cpu)) != 0;
#else
  static_cast<void>(cpu);
  return false;  // as ter_bench_host: no pinned label without a real pin
#endif
}

// ---------------------------------------------------------------------------
// Shared and per-thread state.
// ---------------------------------------------------------------------------
// The padding of the cache-line-aligned structs below is their purpose, so
// MSVC's C4324 ("structure was padded due to alignment specifier") is
// disabled for exactly these definitions.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

// The only shared mutable words, one cache line each.
struct alignas(kLine) Counter {
  std::atomic<std::uint32_t> next{0U};
};
struct alignas(kLine) Flag {
  std::atomic<bool> raised{false};
};
// Steal: a thread's unclaimed units [begin, end) of the plan, as
// (begin << 32) | end.  The owner claims from the front, thieves from the back,
// both by compare-exchange on this one word.
struct alignas(kLine) Range {
  std::atomic<std::uint64_t> word{0U};
};
static_assert(sizeof(Counter) == kLine && sizeof(Flag) == kLine && sizeof(Range) == kLine,
              "shared words own their cache lines");
static_assert(std::atomic<std::uint32_t>::is_always_lock_free && std::atomic<bool>::is_always_lock_free &&
                  std::atomic<std::uint64_t>::is_always_lock_free,
              "the scheduler must be lock-free");

// Everything one thread writes.  Aligned so no two threads share a line.
struct alignas(kLine) Slot {
  rg::RootIndex selection;  // only selected / selected_count are written
  rg::RootSink sink;        // per-call scratch: digest reset before each call
  rg::OutputDigest digest;  // sum of this thread's completed calls
  std::vector<Witness> witnesses;
  ThreadTelemetry telemetry;
  bool pin_ok = true;
  bool call_failed = false;
  std::exception_ptr error;
};

struct Shared {
  const mr8::Dataset& data;
  const rg::RootIndex& index;
  const a64::FamilyKeys& keys;
  const aw::Config& config;
  const Plan& plan;
  const Options& options;
  const std::vector<std::uint32_t>& starts;  // Static / Steal: initial range of thread i is [starts[i], starts[i + 1])
  Range* ranges;                             // Steal: one per started thread
  double min_batch;                          // Steal: smallest claim, in cost (Options::steal_batches)
  std::uint32_t launched;
  bool collect_witnesses;
  std::latch start;
  Counter next;
  Flag stop;
  Flag pin_failed;
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

[[nodiscard]] constexpr std::uint64_t pack(const std::uint32_t b, const std::uint32_t e) noexcept {
  return (std::uint64_t{b} << 32U) | e;
}

// Sets (value 1) or clears (value 0) the selected cells of units [b, e) in a
// thread's selection-only index.
void mark(const Shared& sh, Slot& slot, const std::uint32_t b, const std::uint32_t e,
          const std::uint8_t value) noexcept {
  const std::uint32_t grain = sh.options.grain;
  const std::uint32_t side = rg::kFamilies / grain;
  std::uint32_t cells = 0U;
  for (std::uint32_t k = b; k < e; ++k) {
    const Unit& unit = sh.plan.units[k];
    cells += unit.cells;
    const std::uint32_t s0 = (unit.tile / side) * grain;
    const std::uint32_t t0 = (unit.tile % side) * grain;
    for (std::uint32_t s = s0; s < s0 + grain; ++s) {
      for (std::uint32_t t = t0; t < t0 + grain; ++t) {
        if (sh.index.active(s, t)) {
          slot.selection.selected[s * rg::kFamilies + t] = value;
        }
      }
    }
  }
  slot.selection.selected_count = value != 0U ? cells : 0U;
}

// Families a call over units [b, e) builds: the frozen cache builds Q_s, X_t
// and Y_u once for each distinct s, t and u among its cells.
struct Builds {
  std::uint32_t all = 0;
  std::uint32_t y = 0;
};

[[nodiscard]] Builds builds_of(const Shared& sh, const std::uint32_t b, const std::uint32_t e) noexcept {
  const std::uint32_t grain = sh.options.grain;
  const std::uint32_t side = rg::kFamilies / grain;
  std::uint64_t q = 0U;
  std::uint64_t x = 0U;
  std::uint64_t y = 0U;
  for (std::uint32_t k = b; k < e; ++k) {
    const Unit& unit = sh.plan.units[k];
    const std::uint32_t s0 = (unit.tile / side) * grain;
    const std::uint32_t t0 = (unit.tile % side) * grain;
    for (std::uint32_t s = s0; s < s0 + grain; ++s) {
      for (std::uint32_t t = t0; t < t0 + grain; ++t) {
        if (sh.index.active(s, t)) {
          q |= std::uint64_t{1} << s;
          x |= std::uint64_t{1} << t;
          y |= std::uint64_t{1} << ((s + t) & (rg::kFamilies - 1U));
        }
      }
    }
  }
  const auto ny = static_cast<std::uint32_t>(std::popcount(y));
  return Builds{static_cast<std::uint32_t>(std::popcount(q) + std::popcount(x)) + ny, ny};
}

// Replays a counting call over units [b, e) that found `counted.residue` > 0
// witnesses (see "Witnesses" in the header).  Units [b, e) are marked on entry
// and cleared on return.
void replay(const Shared& sh, Slot& slot, const std::uint32_t b, const std::uint32_t e,
            const rg::OutputDigest& counted) {
  const auto begin = Clock::now();
  const std::size_t before = slot.witnesses.size();
  const std::size_t limit = slot.witnesses.max_size();
  if (counted.residue > limit - before) {
    throw std::length_error("arwlf_parallel: witness count exceeds vector capacity");
  }
  const std::size_t required = before + static_cast<std::size_t>(counted.residue);
  const std::size_t capacity = slot.witnesses.capacity();
  if (capacity < required) {
    // Leave room for subsequent positive calls without re-copying the
    // accumulated prefix on every call. Clamp before adding to capacity.
    const std::size_t grown = capacity + std::min(capacity / 2U, limit - capacity);
    const auto reserve_start = Clock::now();
    slot.witnesses.reserve(std::max(required, grown));
    slot.telemetry.witness_reserve_ns += ns_since(reserve_start);
    ++slot.telemetry.witness_buffer_growths;
  }
  const Witness* const storage = slot.witnesses.data();
  ++slot.telemetry.witness_calls;

  const std::uint32_t parts = std::min(kReplayPieces, e - b);
  std::uint32_t bounds[kReplayPieces + 1U];
  split_even(sh.plan.prefix, b, e, parts, bounds);
  mark(sh, slot, b, e, std::uint8_t{0});
  slot.sink.witnesses = &slot.witnesses;
  rg::OutputDigest found;
  bool failed = false;
  std::uint32_t ran = 0U;
  while (ran < parts) {
    const std::uint32_t pb = bounds[ran];
    const std::uint32_t pe = bounds[ran + 1U];
    ++ran;
    mark(sh, slot, pb, pe, std::uint8_t{1});
    slot.sink.digest = rg::OutputDigest{};
    aw::Telemetry t;
    const aw::Status status = aw::run_arwlf(sh.data, slot.selection, sh.keys, sh.config, slot.sink, &t);
    mark(sh, slot, pb, pe, std::uint8_t{0});
    ++slot.telemetry.witness_pieces;
    accumulate_build(slot.telemetry, t);
    slot.telemetry.witness_build_ns += t.build_ns;
    slot.telemetry.witness_index_bytes_sum += t.index_bytes;
    slot.telemetry.witness_family_builds += builds_of(sh, pb, pe).all;
    if (status != aw::Status::Completed) {
      failed = true;
      break;
    }
    merge(found, slot.sink.digest);
    if (found.residue >= counted.residue) {
      break;  // every witness found: the remaining pieces have none
    }
  }
  slot.sink.witnesses = nullptr;
  // Pieces left unrun hold no residue-exact triple, so the residue fields of
  // the run pieces must equal the counting call's; if every piece ran, the
  // whole digest must.
  const bool same = ran == parts ? same_digest(found, counted)
                                 : found.residue == counted.residue && found.residue_sum == counted.residue_sum &&
                                       found.structural == counted.structural;
  if (failed || !same || slot.witnesses.size() != required || slot.witnesses.data() != storage) {
    slot.call_failed = true;
  }
  slot.telemetry.witness_ns += ns_since(begin);
}

// One counting call over units [b, e) (plus its witness replay).  The
// selection is empty on entry and on return.
void run_call(const Shared& sh, Slot& slot, const std::uint32_t b, const std::uint32_t e) {
  mark(sh, slot, b, e, std::uint8_t{1});
  slot.sink.digest = rg::OutputDigest{};
  aw::Telemetry t;
  const aw::Status status = aw::run_arwlf(sh.data, slot.selection, sh.keys, sh.config, slot.sink, &t);
  accumulate(slot.telemetry, t);
  const Builds built = builds_of(sh, b, e);
  slot.telemetry.family_builds += built.all;
  slot.telemetry.y_builds += built.y;
  slot.telemetry.units += e - b;
  slot.telemetry.cells += slot.selection.selected_count;
  if (status != aw::Status::Completed) {
    slot.call_failed = true;
  } else {
    const rg::OutputDigest counted = slot.sink.digest;
    merge(slot.digest, counted);
    if (sh.collect_witnesses && counted.residue != 0U) {
      replay(sh, slot, b, e, counted);
    }
  }
  mark(sh, slot, b, e, std::uint8_t{0});
}

// End of a front claim on [b, e) (claim rule kStealClaimRule = 2, see the
// header): one unit or at most one minimum batch is taken whole; above two
// batches the front half by cost; in between, the shortest front run reaching
// one batch, so the remainder (at least one unit) stays visible to thieves.
// Rule 1 took everything once at most two batches were left, which locked up
// to two batches per thread at the tail where no thief could reach them.
[[nodiscard]] std::uint32_t batch_end(const Shared& sh, const std::uint32_t b,
                                     const std::uint32_t e) noexcept {
  const std::vector<double>& prefix = sh.plan.prefix;
  const double left = prefix[e] - prefix[b];
  if (e - b == 1U || left <= sh.min_batch) {
    return e;
  }
  if (left > 2.0 * sh.min_batch) {
    return half(prefix, b, e);
  }
  const auto first = prefix.begin() + static_cast<std::ptrdiff_t>(b) + 1;
  const auto last = prefix.begin() + static_cast<std::ptrdiff_t>(e);
  const auto at = static_cast<std::uint32_t>(std::lower_bound(first, last, prefix[b] + sh.min_batch) - prefix.begin());
  return std::min(at, e - 1U);
}

// Steal from the largest other range. Reserve the first batch for execution
// immediately; only the unclaimed remainder becomes visible to other thieves.
// False when no other range has work. The caller's own range is empty on entry.
[[nodiscard]] bool steal(Shared& sh, const std::uint32_t self,
                         std::uint32_t& first, std::uint32_t& last) noexcept {
  for (;;) {
    std::uint32_t victim = sh.launched;
    double best = 0.0;
    for (std::uint32_t i = 0U; i < sh.launched; ++i) {
      const std::uint64_t w = sh.ranges[i].word.load(std::memory_order_relaxed);
      const auto b = static_cast<std::uint32_t>(w >> 32U);
      const auto e = static_cast<std::uint32_t>(w);
      const double left = b < e ? sh.plan.prefix[e] - sh.plan.prefix[b] : 0.0;
      if (i != self && b < e && (victim == sh.launched || left > best)) {
        victim = i;
        best = left;
      }
    }
    if (victim == sh.launched) {
      return false;
    }
    std::uint64_t w = sh.ranges[victim].word.load(std::memory_order_relaxed);
    const auto b = static_cast<std::uint32_t>(w >> 32U);
    const auto e = static_cast<std::uint32_t>(w);
    if (b >= e) {
      continue;
    }
    const std::uint32_t mid = e - b == 1U ? b : half(sh.plan.prefix, b, e);
    if (sh.ranges[victim].word.compare_exchange_weak(w, pack(b, mid), std::memory_order_relaxed)) {
      first = mid;
      last = batch_end(sh, mid, e);
      if (last < e) {
        sh.ranges[self].word.store(pack(last, e), std::memory_order_relaxed);
      }
      return true;
    }
  }
}

void work(Shared& sh, Slot& slot, const std::uint32_t thread) {
  const std::vector<Unit>& units = sh.plan.units;
  switch (sh.options.schedule) {
    case Schedule::Static:
      run_call(sh, slot, sh.starts[thread], sh.starts[thread + 1U]);
      return;
    case Schedule::Dynamic:
      for (;;) {
        if (sh.stop.raised.load(std::memory_order_relaxed)) {
          return;
        }
        // Relaxed suffices: the RMW order alone makes every claim unique, and
        // all results are published to the caller by thread join.
        const std::uint32_t k = sh.next.next.fetch_add(1U, std::memory_order_relaxed);
        if (k >= units.size()) {
          return;
        }
        run_call(sh, slot, k, k + 1U);
        if (slot.call_failed) {
          sh.stop.raised.store(true, std::memory_order_relaxed);
          return;
        }
      }
    case Schedule::Steal: {
      if (sh.launched == 1U) {
        // There is no other worker to balance; reuse the frozen cache across the root.
        run_call(sh, slot, sh.starts[0], sh.starts[1]);
        return;
      }
      std::atomic<std::uint64_t>& mine = sh.ranges[thread].word;
      for (;;) {
        if (sh.stop.raised.load(std::memory_order_relaxed)) {
          return;
        }
        std::uint64_t w = mine.load(std::memory_order_relaxed);
        auto first = static_cast<std::uint32_t>(w >> 32U);
        const auto end = static_cast<std::uint32_t>(w);
        std::uint32_t last = 0U;
        if (first >= end) {
          if (!steal(sh, thread, first, last)) {
            return;
          }
          ++slot.telemetry.steals;
        } else {
          last = batch_end(sh, first, end);
          // The compare-exchange order alone makes relaxed claims unique.
          if (!mine.compare_exchange_weak(w, pack(last, end), std::memory_order_relaxed)) {
            continue;
          }
        }
        run_call(sh, slot, first, last);
        if (slot.call_failed) {
          sh.stop.raised.store(true, std::memory_order_relaxed);
          return;
        }
      }
    }
  }
}

void thread_main(Shared& sh, Slot& slot, const std::uint32_t thread) {
  if (!sh.options.cpus.empty()) {
    slot.telemetry.cpu_requested = sh.options.cpus[thread];
    slot.pin_ok = pin_current_thread(slot.telemetry.cpu_requested);
    if (!slot.pin_ok) {
      sh.pin_failed.raised.store(true, std::memory_order_relaxed);
    }
  }
  // The latch orders every pin result (and a launch failure's stop) before
  // any thread proceeds.
  sh.start.arrive_and_wait();
  if (sh.pin_failed.raised.load(std::memory_order_relaxed) || sh.stop.raised.load(std::memory_order_relaxed)) {
    return;
  }
  const auto begin = Clock::now();
  slot.telemetry.cpu_start = bench_host::current_cpu();
  try {
    work(sh, slot, thread);
    // Each thread sorts its own run, in parallel; the caller only merges.
    if (!slot.witnesses.empty()) {
      const auto sort_start = Clock::now();
      std::sort(slot.witnesses.begin(), slot.witnesses.end());
      slot.telemetry.witness_ns += ns_since(sort_start);
    }
  } catch (...) {
    slot.error = std::current_exception();
    sh.stop.raised.store(true, std::memory_order_relaxed);
  }
  slot.telemetry.cpu_end = bench_host::current_cpu();
  slot.telemetry.wall_ns = ns_since(begin);
}

}  // namespace

const char* status_label(const Status status) noexcept {
  switch (status) {
    case Status::Completed:
      return "Completed";
    case Status::NotApplicable:
      return "NotApplicable";
    case Status::InvalidConfiguration:
      return "InvalidConfiguration";
    case Status::PinFailed:
      return "PinFailed";
    case Status::InvariantViolation:
      return "InvariantViolation";
  }
  return "?";
}

const char* schedule_label(const Schedule schedule) noexcept {
  switch (schedule) {
    case Schedule::Static:
      return "static";
    case Schedule::Dynamic:
      return "dynamic";
    case Schedule::Steal:
      return "steal";
  }
  return "?";
}

FamilyStats family_stats(const a64::FamilyKeys& keys) {
  FamilyStats out;
  fill_stats(keys, ~std::uint64_t{0}, ~std::uint64_t{0}, out);
  return out;
}

Status run_arwlf_parallel(const mr8::Dataset& data, const rg::RootIndex& index, const a64::FamilyKeys& keys,
                          const aw::Config& config, const Options& options, rg::RootSink& sink,
                          Telemetry* const telemetry) {
  if (telemetry != nullptr) {  // no stale record survives any status
    *telemetry = Telemetry{};
  }
  if (!valid_options(options, config, keys)) {
    return Status::InvalidConfiguration;
  }
  const auto plan_start = Clock::now();
  // Preflight: the frozen applicability test, on an empty selection (no
  // microproblem runs), so the status matches a single-threaded call exactly.
  {
    rg::RootIndex none;
    rg::RootSink scratch = sink;
    scratch.pair_keys = nullptr;
    scratch.witnesses = nullptr;
    scratch.reset();
    aw::Telemetry t;
    const aw::Status pre = aw::run_arwlf(data, none, keys, config, scratch, &t);
    if (pre == aw::Status::NotApplicable) {
      return Status::NotApplicable;
    }
    if (pre != aw::Status::Completed) {
      return Status::InvariantViolation;
    }
    if (telemetry != nullptr) {
      telemetry->mid_bits = t.mid_bits;
      telemetry->check_bits = t.check_bits;
      telemetry->chunks = t.chunks;
      telemetry->avx2 = t.avx2;
    }
  }
  const Plan plan = make_plan(index, keys, options.stats, options.grain, options.schedule);
  const auto unit_count = static_cast<std::uint32_t>(plan.units.size());
  // A thread beyond the unit count could never receive work, so it is not
  // started (nor pinned); its record stays zero.
  const std::uint32_t threads = std::min(options.threads, unit_count);

  // Per-thread state, built before any thread starts.
  std::vector<std::uint32_t> starts(static_cast<std::size_t>(threads) + 1U, 0U);
  if (threads != 0U) {
    split_even(plan.prefix, 0U, unit_count, threads, starts.data());
  }
  std::vector<Range> ranges(options.schedule == Schedule::Steal ? threads : 0U);
  for (std::size_t i = 0U; i < ranges.size(); ++i) {
    ranges[i].word.store(pack(starts[i], starts[i + 1U]), std::memory_order_relaxed);
  }
  std::vector<Slot> slots(threads);
  const bool collect = sink.witnesses != nullptr;
  for (Slot& slot : slots) {
    slot.sink = sink;
    slot.sink.pair_keys = nullptr;  // ARWLF emits triples only
    slot.sink.witnesses = nullptr;  // attached only by the witness replay
    slot.sink.reset();
    if (collect) {
      slot.witnesses.reserve(options.witness_reserve);
    }
  }
  const double min_batch =
      threads != 0U ? plan.prefix.back() / (static_cast<double>(threads) * static_cast<double>(options.steal_batches))
                    : 0.0;
  Shared shared{data,      index,   keys,     config,
                plan,      options, starts,   ranges.data(),
                min_batch, threads, collect,  std::latch(static_cast<std::ptrdiff_t>(threads)),
                Counter{}, Flag{},  Flag{}};
  const std::uint64_t plan_ns = ns_since(plan_start);

  const auto run_start = Clock::now();
  if (threads == 1U && options.cpus.empty()) {
    thread_main(shared, slots[0], 0U);  // nothing to pin: no thread to start
  } else {
    std::vector<std::thread> pool;
    pool.reserve(threads);
    try {
      for (std::uint32_t i = 0U; i < threads; ++i) {
        pool.emplace_back([&shared, &slots, i] { thread_main(shared, slots[i], i); });
      }
    } catch (...) {
      // A thread could not be launched: release the started ones without work.
      shared.stop.raised.store(true, std::memory_order_relaxed);
      shared.start.count_down(static_cast<std::ptrdiff_t>(threads) - static_cast<std::ptrdiff_t>(pool.size()));
      for (std::thread& t : pool) {
        t.join();
      }
      throw;
    }
    for (std::thread& t : pool) {
      t.join();
    }
  }
  const std::uint64_t run_ns = ns_since(run_start);
  for (Slot& slot : slots) {
    slot.telemetry.witnesses = slot.witnesses.size();
  }

  if (telemetry != nullptr) {
    telemetry->threads.reserve(options.threads);
    for (const Slot& slot : slots) {
      telemetry->threads.push_back(slot.telemetry);
    }
    telemetry->threads.resize(options.threads);  // threads not started: zero records
    telemetry->launched = threads;
    telemetry->units = unit_count;
    telemetry->cells = 0U;
    for (const Unit& unit : plan.units) {
      telemetry->cells += unit.cells;
    }
    telemetry->predicted_rows = plan.predicted_rows;
    telemetry->plan_ns = plan_ns;
    telemetry->run_ns = run_ns;
    telemetry->merge_ns = 0U;
  }
  for (const Slot& slot : slots) {  // thread order: the same error every time
    if (slot.error) {
      std::rethrow_exception(slot.error);
    }
  }
  if (shared.pin_failed.raised.load(std::memory_order_relaxed)) {
    return Status::PinFailed;
  }
  for (const Slot& slot : slots) {
    if (slot.call_failed) {
      return Status::InvariantViolation;
    }
  }

  const auto merge_start = Clock::now();
  rg::OutputDigest total;
  std::size_t witness_count = 0U;
  for (const Slot& slot : slots) {
    merge(total, slot.digest);
    witness_count += slot.witnesses.size();
  }
  if (collect && witness_count != 0U) {
    // reserve is the only step that can throw; it leaves `out` unchanged, and
    // the digest is merged after it, so a failure leaves the sink untouched.
    // Then a k-way merge of the threads' sorted runs, O(W log T): a min-heap
    // of at most kMaxThreads cursors in fixed storage, appended within the
    // reserved capacity, so nothing after the reserve allocates or throws.
    std::vector<Witness>& out = *sink.witnesses;
    out.reserve(out.size() + witness_count);
    struct Run {
      const Witness* at;
      const Witness* end;
    };
    std::array<Run, kMaxThreads> heap{};
    std::size_t live = 0U;
    for (const Slot& slot : slots) {
      if (!slot.witnesses.empty()) {
        heap[live++] = Run{slot.witnesses.data(), slot.witnesses.data() + slot.witnesses.size()};
      }
    }
    const auto later = [](const Run& a, const Run& b) noexcept { return *b.at < *a.at; };
    const auto top = heap.begin();
    std::make_heap(top, top + static_cast<std::ptrdiff_t>(live), later);
    while (live != 0U) {
      std::pop_heap(top, top + static_cast<std::ptrdiff_t>(live), later);
      Run& run = heap[live - 1U];
      out.push_back(*run.at);
      if (++run.at == run.end) {
        --live;
      } else {
        std::push_heap(top, top + static_cast<std::ptrdiff_t>(live), later);
      }
    }
  }
  merge(sink.digest, total);
  if (telemetry != nullptr) {
    telemetry->merge_ns = ns_since(merge_start);
  }
  return Status::Completed;
}

CpuClasses cpu_classes() {
  const std::vector<int> classes = bench_host::efficiency_classes();
  const std::vector<int> order = bench_host::preference_order(classes, bench_host::scheduling_classes());
  CpuClasses out;
  if (order.empty()) {
    return out;
  }
  const int best = bench_host::class_of(classes, order.front());
  for (const int cpu : order) {
    (bench_host::class_of(classes, cpu) == best ? out.performance : out.efficiency).push_back(cpu);
  }
  return out;
}

}  // namespace ter::arwlf_parallel
