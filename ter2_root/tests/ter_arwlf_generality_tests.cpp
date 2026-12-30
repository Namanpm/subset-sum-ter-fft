// JPDC Phase 5 oracle tests (no snapshot).  On every regime at smoke scale,
// the methods the benchmark times (ARWLF through the Phase 1 driver, the
// IPS2Ra sort-merge and the Abseil hash join, all through phase2::run) and
// serial frozen ARWLF (AVX2 and scalar sweeps) must reproduce the independent
// whole-value oracle: all 14 digest fields and the sorted witness multiset,
// duplicate multiplicities and 2^w wrap included.  The oracle is checked
// against a cubic brute force on tiny instances of every regime law.
#include "ter_phase5_workload.hpp"
#include "ter_parallel_baselines.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <map>
#include <numeric>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace {
namespace ph = ter::phase5;
namespace p2 = ter::phase2;
namespace rg = ter::root_generalization;
namespace sr = ter::synthetic_root;
namespace tt = ter::translated_tag;
namespace aw = ter::arwlf;
using ter::EntryId;
using Witness = ph::Witness;

unsigned checks = 0;
unsigned failures = 0;

void check(const bool ok, const std::string& context) {
  ++checks;
  if (!ok && ++failures <= 25U) {
    std::cerr << "FAIL: " << context << '\n';
  }
}

bool same(const sr::Value a, const sr::Value b) { return a.lo == b.lo && a.hi == b.hi; }

bool same_lists(const sr::Synthetic& a, const sr::Synthetic& b) {
  for (std::size_t l = 0U; l < 3U; ++l) {
    if (!std::equal(a.lists[l].begin(), a.lists[l].end(), b.lists[l].begin(), b.lists[l].end(), same)) {
      return false;
    }
  }
  return true;
}

// Every (a, b, c), whole values: the most direct reading of the equation.
std::vector<Witness> cubic(const sr::Synthetic& root) {
  const auto& l = root.lists;
  std::vector<Witness> out;
  for (std::size_t a = 0U; a < l[0].size(); ++a) {
    for (std::size_t b = 0U; b < l[1].size(); ++b) {
      const sr::Value s = sr::add(l[0][a], l[1][b], root.bits);
      for (std::size_t c = 0U; c < l[2].size(); ++c) {
        if (same(s, l[2][c])) {
          out.push_back({static_cast<EntryId>(a), static_cast<EntryId>(b), static_cast<EntryId>(c)});
        }
      }
    }
  }
  return out;  // generated in ascending (a, b, c) order
}

std::vector<EntryId> all_q(const sr::Synthetic& root) {
  std::vector<EntryId> ids(root.lists[0].size());
  std::iota(ids.begin(), ids.end(), EntryId{0});
  return ids;
}

// True iff the unreduced sum Q[a] + X[b] reaches 2^w: the match wraps.
bool wraps(const sr::Synthetic& root, const Witness& w) {
  const sr::Value q = root.lists[0][w[0]];
  const sr::Value x = root.lists[1][w[1]];
  const std::uint64_t lo = q.lo + x.lo;
  const std::uint64_t carry = lo < q.lo ? 1U : 0U;
  if (root.bits < 64U) { return (lo >> root.bits) != 0U; }  // both below 2^w <= 2^63: no 64-bit carry
  if (root.bits == 64U) { return carry != 0U; }
  return ((q.hi + x.hi + carry) >> (root.bits - 64U)) != 0U;
}

// (Y - Q - X) mod 2^w, for near-miss distances.
sr::Value distance(const sr::Synthetic& root, const Witness& w) {
  const sr::Value s = sr::add(root.lists[0][w[0]], root.lists[1][w[1]], root.bits);
  const sr::Value y = root.lists[2][w[2]];
  const std::uint64_t borrow = y.lo < s.lo ? 1U : 0U;
  return sr::mask_value({y.lo - s.lo, y.hi - s.hi - borrow}, root.bits);
}

std::uint32_t low32_sum(const tt::AuthorityTables& a, const Witness& w) {
  return a.quotient[0][w[0]] + a.quotient[1][w[1]] + a.quotient[2][w[2]];
}

// The preregistered paper specs, pinned (PHASE_PLANS.txt Phase 5).
void test_specs() {
  struct Pin {
    ph::Regime regime;
    std::uint32_t bits;
    std::uint64_t seed;
    std::uint32_t cluster;
    bool duplicates;
    double expected;  // |Q||X||Y| = 2^54 times the law's match probability
  };
  for (const Pin pin : {Pin{ph::Regime::Sparse, 64U, 0x5001U, 0U, false, std::ldexp(1.0, -10)},
                        Pin{ph::Regime::Moderate, 36U, 0x5002U, 0U, false, std::ldexp(1.0, 18)},
                        Pin{ph::Regime::Dense, 40U, 0x5003U, 27U, false, std::ldexp(1.0, 26)},
                        Pin{ph::Regime::Skewed, 69U, 0x5004U, 0U, true, std::ldexp(1.0, -15)}}) {
    const ph::Spec s = ph::spec(pin.regime, ph::Scale::Paper);
    const std::string tag = std::string("paper spec ") + ph::label(pin.regime);
    check(s.bits == pin.bits && s.seed == pin.seed && s.cluster_bits == pin.cluster && s.duplicates == pin.duplicates &&
              s.planted_multiplicity == pin.duplicates && s.planted == 256U &&
              s.size == std::array<std::uint32_t, 3>{4096U, 2097152U, 2097152U},
          tag);
    check(ph::expected_random_outputs(s) == pin.expected, tag + " expected random outputs (exact powers of two)");
    const ph::Spec smoke = ph::spec(pin.regime, ph::Scale::Smoke);
    check(smoke.bits == s.bits && smoke.seed == s.seed && smoke.planted == 32U &&
              smoke.size == std::array<std::uint32_t, 3>{256U, 32768U, 32768U} &&
              smoke.cluster_bits == (pin.cluster != 0U ? 23U : 0U),
          tag + " smoke spec");
  }
}

void test_refusals() {
  const auto refused = [](ph::Spec s) {
    try {
      static_cast<void>(ph::generate(s));
    } catch (const std::invalid_argument&) {
      return true;
    }
    return false;
  };
  ph::Spec s = ph::spec(ph::Regime::Sparse, ph::Scale::Smoke);
  s.bits = 34U;
  check(refused(s), "w = 34 refused (ARWLF needs W >= 29)");
  s.bits = 70U;
  check(refused(s), "w = 70 refused (5 high bits at most)");
  s = ph::spec(ph::Regime::Sparse, ph::Scale::Smoke);
  s.size[1] = 0U;
  check(refused(s), "empty list refused");
  s = ph::spec(ph::Regime::Sparse, ph::Scale::Smoke);
  s.size[0] = 8U;
  check(refused(s), "specials beyond a list refused");
  s.planted = std::numeric_limits<std::uint32_t>::max();
  check(refused(s), "impossible planted count refused before any allocation");
  s = ph::spec(ph::Regime::Sparse, ph::Scale::Smoke);
  s.size = {47U, 47U, 46U};  // 32 planted + 7 carry cases + 8 misses
  check(refused(s), "last near miss exceeds Y");
  s.size.fill(std::numeric_limits<std::uint32_t>::max());
  s.planted = s.size[0] - 14U;
  check(refused(s), "mandatory entries counted before allocation at the EntryId limit");
  // At 46, 59 and 65 the final w-1 near miss coincides with a fixed
  // boundary. Both independent draws must still appear in the stream.
  for (const auto [bits, mandatory] : {std::array{46U, 13U}, std::array{59U, 15U}, std::array{64U, 15U},
                                      std::array{65U, 17U}}) {
    s = ph::spec(ph::Regime::Sparse, ph::Scale::Smoke);
    s.bits = bits;
    s.size.fill(s.planted + mandatory);
    const auto exact = ph::generate(s);
    check(exact.random == std::array<std::uint32_t, 3>{}, "specials alone fill all three lists");
    --s.size[2];
    check(refused(s), "one slot short at near-miss boundary");
    ++s.size[2];
    s.planted_multiplicity = true;
    check(refused(s), "extra copies cannot use the slots reserved for near misses");
  }
  s = ph::spec(ph::Regime::Dense, ph::Scale::Smoke);
  s.scale = static_cast<ph::Scale>(255);
  check(refused(s), "invalid scale does not select smoke");
  s = ph::spec(ph::Regime::Dense, ph::Scale::Smoke);
  s.regime = static_cast<ph::Regime>(255);
  check(refused(s), "invalid regime refused");
  s = ph::spec(ph::Regime::Dense, ph::Scale::Smoke);
  s.cluster_bits = 39U;
  check(refused(s), "cluster reaching 2^w refused");
  s = ph::spec(ph::Regime::Dense, ph::Scale::Smoke);
  s.cluster_bits = 31U;
  check(refused(s), "cluster wider than 30 bits refused");
  bool unknown = false;
  try {
    static_cast<void>(ph::parse_regime("tiny"));
  } catch (const std::invalid_argument&) {
    unknown = true;
  }
  check(unknown && ph::parse_regime("dense") == ph::Regime::Dense, "regime names");
  const ph::Instance inst = ph::generate(ph::spec(ph::Regime::Sparse, ph::Scale::Smoke));
  for (const std::vector<EntryId>& bad : {std::vector<EntryId>{3U, 3U}, std::vector<EntryId>{4U, 2U},
                                          std::vector<EntryId>{static_cast<EntryId>(inst.root.lists[0].size())}}) {
    bool threw = false;
    try {
      static_cast<void>(ph::oracle(inst.root, bad));
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    check(threw, "oracle refuses repeated, descending or out-of-range Q ids");
  }
}

// Generator determinism, laws and specials, and the join authority.
void test_instance(const ph::Instance& inst) {
  const ph::Spec& spec = inst.spec;
  const sr::Synthetic& root = inst.root;
  const std::string tag = ph::label(spec.regime);
  {
    const ph::Instance again = ph::generate(spec);
    check(again.hash == inst.hash && same_lists(again.root, root), tag + " generation is deterministic");
  }
  ph::Spec other = spec;
  ++other.seed;
  check(ph::generate(other).hash != inst.hash, tag + " the seed changes the instance");
  bool sizes = true, masked = true;
  for (std::size_t l = 0U; l < 3U; ++l) {
    sizes = sizes && root.lists[l].size() == spec.size[l];
    for (const sr::Value v : root.lists[l]) { masked = masked && same(sr::mask_value(v, spec.bits), v); }
  }
  check(sizes && masked, tag + " exact list sizes, every value below 2^w");

  const tt::AuthorityTables& a = inst.authority;
  check(a.ok && a.n == spec.bits && a.residue_words == (spec.bits + 31U) / 32U && !a.shape_available &&
            a.tau_low32 == 0U && a.digits[1].size() == spec.size[1] * std::size_t{spec.bits},
        tag + " join authority layout");
  bool planted = true;
  for (const ph::Planted& p : inst.planted) {
    for (std::uint32_t i = 0U; i < p.count[0]; ++i) {
      for (std::uint32_t j = 0U; j < p.count[1]; ++j) {
        for (std::uint32_t k = 0U; k < p.count[2]; ++k) {
          const Witness w{p.first[0] + i, p.first[1] + j, p.first[2] + k};
          planted = planted && same(sr::add(root.lists[0][w[0]], root.lists[1][w[1]], spec.bits), root.lists[2][w[2]]) &&
                    low32_sum(a, w) == 0U && tt::residue_sum_matches_root(a, w[0], w[1], w[2]) &&
                    !tt::structural_parent_valid(a, w[0], w[1], w[2]);
        }
      }
    }
  }
  check(planted && !inst.planted.empty(), tag + " planted triples exact; authority accepts, no structural rule");
  bool one_bit = true, both_stages = false;
  for (const Witness& w : inst.near_misses) {
    const sr::Value d = distance(root, w);
    const bool high = (d.lo & 0xFFFFFFFFULL) == 0U;  // the miss lies at bit 32 or above
    one_bit = one_bit && std::popcount(d.lo) + std::popcount(d.hi) == 1 &&
              !tt::residue_sum_matches_root(a, w[0], w[1], w[2]) && (low32_sum(a, w) == 0U) == high;
    both_stages = both_stages || high;
  }
  check(one_bit && both_stages && inst.near_misses.size() >= 6U,
        tag + " near misses one bit away; low-32 passes exactly those at bit >= 32, residue rejects all");

  // The law of the random part.
  if (spec.cluster_bits != 0U) {
    const sr::Value top = sr::mask_value({~0ULL, ~0ULL}, spec.bits);
    bool inside = true;
    for (std::size_t l = 0U; l < 3U; ++l) {
      const std::uint64_t width = std::uint64_t{1} << (spec.cluster_bits + (l == 2U ? 1U : 0U));
      for (std::size_t id = 0U; id < inst.random[l]; ++id) {
        const sr::Value v = root.lists[l][id];
        inside = inside && v.hi == top.hi && top.lo - v.lo < width;
      }
    }
    check(inside, tag + " random entries inside the top-of-range cluster");
  }
  if (spec.duplicates) {
    // Longest run of equal consecutive keys among the random EntryIds of list l.
    const auto longest = [&](const std::size_t l) {
      std::size_t run = 1U, best = 1U;
      for (std::size_t id = 1U; id < inst.random[l]; ++id) {
        run = same(root.lists[l][id], root.lists[l][id - 1U]) ? run + 1U : 1U;
        best = std::max(best, run);
      }
      return best;
    };
    const std::size_t x = longest(1U);
    check(x >= 64U && x <= 256U && longest(2U) <= 256U && longest(0U) == 1U,
          tag + " X and Y keys in runs of at most 256 (one of 64 or more in X), none in Q");
  } else {
    const auto& xf = root.data->x_family;
    const auto [lo, hi] = std::minmax_element(xf.begin(), xf.end(), [](const auto& f, const auto& g) {
      return f.size() < g.size();
    });
    check(hi->size() < 2U * lo->size(), tag + " families balanced");
  }
}

// Reference triples for an instance, then the instance's coverage.
std::vector<Witness> truth_of(const ph::Instance& inst) {
  const sr::Synthetic& root = inst.root;
  const std::string tag = ph::label(inst.spec.regime);
  const std::vector<Witness> truth = ph::oracle(root, all_q(root));
  check(std::adjacent_find(truth.begin(), truth.end(), [](const Witness& x, const Witness& y) { return !(x < y); }) ==
            truth.end(),
        tag + " oracle output strictly increasing");
  bool planted = true;
  for (const ph::Planted& p : inst.planted) {
    for (std::uint32_t i = 0U; i < p.count[0]; ++i) {
      for (std::uint32_t j = 0U; j < p.count[1]; ++j) {
        for (std::uint32_t k = 0U; k < p.count[2]; ++k) {
          planted = planted &&
                    std::binary_search(truth.begin(), truth.end(), Witness{p.first[0] + i, p.first[1] + j, p.first[2] + k});
        }
      }
    }
  }
  bool misses = true;
  for (const Witness& w : inst.near_misses) { misses = misses && !std::binary_search(truth.begin(), truth.end(), w); }
  const auto wrapped = static_cast<std::size_t>(std::count_if(truth.begin(), truth.end(), [&](const Witness& w) {
    return wraps(root, w);
  }));
  check(planted && misses && truth.size() >= ph::planted_witnesses(inst) && wrapped != 0U,
        tag + " oracle holds every planted combination, no near miss, and wrapped matches");
  // Equal-value groups: the largest number of id triples sharing one value triple.
  std::map<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t>, std::size_t> groups;
  std::size_t largest = 0U;
  for (const Witness& w : truth) {
    const sr::Value q = root.lists[0][w[0]];
    const sr::Value x = root.lists[1][w[1]];
    largest = std::max(largest, ++groups[{q.lo, q.hi, x.lo, x.hi}]);
  }
  if (inst.spec.duplicates) { check(largest >= 8U, tag + " some value triple matches with 8 or more id triples"); }
  if (inst.spec.cluster_bits != 0U) {
    const double e = ph::expected_random_outputs(inst.spec);
    check(std::fabs(static_cast<double>(truth.size()) - e) < 0.1 * e && 10U * wrapped > 9U * truth.size(),
          tag + " dense volume near |Q||X||Y| / 2^(R+1), nearly every match wraps");
  }
  return truth;
}

void test_oracle_collisions() {
  sr::Synthetic root;
  root.bits = 69U;
  root.lists[0] = {{0, 0}, {0, 1}, {0, 31}};
  root.lists[1] = {{3, 0}, {67, 0}, {131, 0}, {3, 1}};
  // Same bitmap bit, different low and high words, interleaved duplicate ids.
  root.lists[2] = {{3, 1}, {67, 0}, {3, 0}, {3, 1}, {3, 0}, {67, 31}, {3, 1}};
  check(ph::oracle(root, {}).empty(), "empty Q selection");
  check(ph::oracle(root, all_q(root)) == cubic(root), "whole-value collisions and duplicate Y order");
  root.lists[2] = {{3, 1ULL << 32U}};
  bool refused = false;
  try {
    static_cast<void>(ph::oracle(root, all_q(root)));
  } catch (const std::invalid_argument&) {
    refused = true;
  }
  check(refused, "out-of-range Y cannot alias an exact hit by narrowing");
  root.bits = 35U;
  for (auto& list : root.lists) list = {{0, 0}};
  for (auto& list : root.lists) {
    list[0].lo = 1ULL << root.bits;
    refused = false;
    try {
      static_cast<void>(ph::oracle(root, {0}));
    } catch (const std::invalid_argument&) {
      refused = true;
    }
    check(refused, "out-of-range low word cannot alias zero or produce an empty oracle answer");
    list[0].lo = 0;
  }
  root.lists[2].clear();
  check(ph::oracle(root, all_q(root)).empty(), "empty oracle Y");
}

void test_oracle_vs_cubic() {
  for (const ph::Regime regime : ph::regimes) {
    ph::Spec s = ph::spec(regime, ph::Scale::Smoke);
    s.size = {48U, 400U, 400U};
    s.planted = 4U;
    if (s.cluster_bits != 0U) { s.cluster_bits = 12U; }  // about 937 random matches
    const ph::Instance inst = ph::generate(s);
    const std::vector<Witness> fast = ph::oracle(inst.root, all_q(inst.root));
    check(fast == cubic(inst.root) && !fast.empty(), std::string("oracle equals cubic brute force, ") + ph::label(regime));
    std::vector<EntryId> some{1U, 7U, 30U, 47U};
    std::vector<Witness> part;
    for (const Witness& w : fast) {
      if (std::binary_search(some.begin(), some.end(), w[0])) { part.push_back(w); }
    }
    check(ph::oracle(inst.root, some) == part, std::string("oracle on a Q subset, ") + ph::label(regime));
  }
}

void test_methods(const ph::Instance& inst, const std::vector<Witness>& truth) {
  const sr::Synthetic& root = inst.root;
  const std::string tag = ph::label(inst.spec.regime);
  const rg::OutputDigest expect = ph::expected_digest(truth);
  check(expect.triples == truth.size() && expect.residue == truth.size() && expect.structural == 0U &&
            expect.pair_hits == 0U && expect.residue_sum == expect.triple_sum,
        tag + " expected digest shape");
  rg::RootSink proto = sr::make_sink(root);
  proto.authority = &inst.authority;
  // The frozen sweep falls back to the scalar packets without usable AVX2;
  // check which sweep ran rather than trusting the request.
  const bool usable = aw::avx2::translation_unit_is_avx2() && ter::microreport8::detect_isa().usable;
  if (!usable) { std::cout << "NOTE: AVX2 unusable here, the AVX2 sweep is not exercised (" << tag << ")\n"; }
  for (const bool avx2 : {true, false}) {
    rg::RootSink sink = proto;
    std::vector<Witness> ids;
    ids.reserve(truth.size());  // the frozen sink appends inside a noexcept function
    sink.witnesses = &ids;
    sink.reset();
    aw::Config config;
    config.use_avx2 = avx2;
    aw::Telemetry telemetry;
    const aw::Status status = aw::run_arwlf(*root.data, root.index, root.keys, config, sink, &telemetry);
    std::sort(ids.begin(), ids.end());
    check(status == aw::Status::Completed && telemetry.avx2 == (avx2 && usable) && p2::equal(sink.digest, expect) &&
              ids == truth,
          tag + " serial frozen ARWLF " + (avx2 ? "AVX2" : "scalar") + " sweep vs oracle");
  }
  const std::uint64_t pairs = std::uint64_t{root.lists[0].size()} * root.lists[1].size();
  for (const p2::Backend backend : {p2::Backend::Arwlf, p2::Backend::Ips2ra, p2::Backend::Abseil}) {
    for (const std::uint32_t threads : {1U, 3U, 8U}) {
      for (const bool collect : {false, true}) {
        const std::string name = tag + " " + p2::label(backend) + " T=" + std::to_string(threads) +
                                 (collect ? " witness" : " digest");
        p2::Options options;
        options.threads = threads;
        const p2::Result r = p2::run(backend, *root.data, root.index, root.keys, proto, options, collect);
        check(p2::equal(r.digest, expect), name + " all 14 digest fields");
        check(collect ? r.witnesses == truth : r.witnesses.empty(), name + " sorted witness multiset");
        check(backend != p2::Backend::Arwlf || r.telemetry.avx2 == usable, name + " sweep kind");
        std::uint64_t cells = 0U, logical = 0U, held = 0U;
        for (const auto& th : r.telemetry.threads) {
          cells += th.cells;
          logical += th.logical_pairs;
          held += th.witnesses;
        }
        check(cells == rg::kFamilies * rg::kFamilies && logical == pairs && held == r.witnesses.size(),
              name + " one pass over all 4,096 cells");
      }
    }
  }
}
}  // namespace

int main() try {
  test_specs();
  test_refusals();
  test_oracle_collisions();
  test_oracle_vs_cubic();
  for (const ph::Regime regime : ph::regimes) {
    const ph::Instance inst = ph::generate(ph::spec(regime, ph::Scale::Smoke));
    test_instance(inst);
    test_methods(inst, truth_of(inst));
  }
  std::cout << "Phase 5 generality: " << checks << " checks, " << failures << " failures\n";
  return failures == 0U ? 0 : 1;
} catch (const std::exception& e) {
  std::cerr << "FAIL: " << e.what() << '\n';
  return 1;
}
