#include "ter_phase5_workload.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <compare>
#include <stdexcept>

namespace ter::phase5 {
namespace {

// SplitMix64: rg::mix64 adds the golden gamma and finalizes, then the state
// advances by the same gamma, so draw i is finalize(seed + (i + 1) * gamma).
struct Stream {
  std::uint64_t state;
  std::uint64_t next() noexcept {
    const std::uint64_t r = rg::mix64(state);
    state += 0x9E3779B97F4A7C15ULL;
    return r;
  }
};

[[nodiscard]] sr::Value top(const std::uint32_t bits) { return sr::mask_value({~0ULL, ~0ULL}, bits); }

[[nodiscard]] sr::Value negate(const sr::Value v, const std::uint32_t bits) {
  return sr::mask_value({0ULL - v.lo, ~v.hi + (v.lo == 0U ? 1U : 0U)}, bits);
}

[[nodiscard]] sr::Value plus_bit(const sr::Value v, const std::uint32_t bit, const std::uint32_t bits) {
  const sr::Value one = bit < 64U ? sr::Value{std::uint64_t{1} << bit, 0U} : sr::Value{0U, std::uint64_t{1} << (bit - 64U)};
  return sr::add(v, one, bits);
}

// One value of list `list` (0 = Q, 1 = X, 2 = Y) under the regime law.
[[nodiscard]] sr::Value draw(Stream& rng, const Spec& spec, const std::size_t list) {
  if (spec.cluster_bits == 0U) {
    const std::uint64_t lo = rng.next();
    const std::uint64_t hi = rng.next();
    return sr::mask_value({lo, hi}, spec.bits);
  }
  // 2^w - 1 - a, a below 2^R (Q, X) or 2^(R+1) (Y).  R + 1 <= 31 < w: no borrow.
  const std::uint32_t width = spec.cluster_bits + (list == 2U ? 1U : 0U);
  sr::Value v = top(spec.bits);
  v.lo -= rng.next() & ((std::uint64_t{1} << width) - 1U);
  return v;
}

// Run length of a duplicated key: 2^(8 - k) for r in [2^k, 2^(k+1)), so with
// probability 2^k / 511; lengths 1, 2, 4, ..., 256 each carry the same share
// (256 / 511) of the entries.
[[nodiscard]] std::uint32_t run_length(Stream& rng) noexcept {
  const std::uint64_t r = rng.next() % 511U + 1U;  // 1..511
  return 512U >> std::bit_width(r);
}

void validate(const Spec& s) {
  const bool sizes = std::all_of(s.size.begin(), s.size.end(), [](const std::uint32_t n) { return n != 0U; });
  const bool cluster = s.cluster_bits == 0U || (s.cluster_bits <= 30U && s.cluster_bits + 1U < s.bits);
  if (s.bits < 35U || s.bits > 69U || !sizes || !cluster ||
      s.regime > Regime::Skewed || s.scale > Scale::Smoke) {
    throw std::invalid_argument("Phase 5 spec out of range");
  }
}

void build_authority(Instance& out) {
  const sr::Synthetic& root = out.root;
  tt::AuthorityTables& a = out.authority;
  a.ok = true;
  a.n = a.quotient_bits = root.bits;
  a.residue_words = (root.bits + 31U) / 32U;
  a.tau_low32 = 0U;
  a.root_target.assign(a.residue_words, 0U);
  a.shape_available = false;  // no ternary parent: structural_parent_valid is always false
  std::uint64_t h = rg::mix64(root.bits);
  for (std::size_t l = 0U; l < 3U; ++l) {
    const std::vector<sr::Value>& list = root.lists[l];
    a.list_sizes[l] = list.size();
    a.quotient[l].reserve(list.size());
    a.residue[l].reserve(list.size() * a.residue_words);
    // phase2::run's layout guard requires n digits per entry; without a shape
    // the frozen structural check returns before reading them.
    a.digits[l].assign(list.size() * root.bits, std::int8_t{0});
    // Hash the original words in EntryId order while they are in cache.
    h = rg::mix64(h ^ list.size());
    for (const sr::Value value : list) {
      h = rg::mix64(h ^ value.lo);
      h = rg::mix64(h ^ value.hi);
      // Y enters negated: Q + X + (-Y) == 0 (mod 2^w) against the zero target.
      const sr::Value v = l == 2U ? negate(value, root.bits) : value;
      a.quotient[l].push_back(static_cast<std::uint32_t>(v.lo));
      a.residue[l].push_back(static_cast<std::uint32_t>(v.lo));
      a.residue[l].push_back(static_cast<std::uint32_t>(v.lo >> 32U));  // w >= 35
      if (a.residue_words > 2U) { a.residue[l].push_back(static_cast<std::uint32_t>(v.hi)); }
    }
    a.bytes += (a.quotient[l].size() + a.residue[l].size()) * sizeof(std::uint32_t) + a.digits[l].size();
  }
  out.hash = h;
}

}  // namespace

const char* label(const Regime regime) noexcept {
  switch (regime) {
    case Regime::Sparse: return "sparse";
    case Regime::Moderate: return "moderate";
    case Regime::Dense: return "dense";
    case Regime::Skewed: return "skewed";
  }
  return "unknown";
}

const char* label(const Scale scale) noexcept {
  return scale == Scale::Paper ? "paper" : scale == Scale::Smoke ? "smoke" : "unknown";
}

Regime parse_regime(const std::string_view name) {
  for (const Regime r : regimes) {
    if (name == label(r)) { return r; }
  }
  throw std::invalid_argument("unknown regime");
}

Spec spec(const Regime regime, const Scale scale) {
  if (regime > Regime::Skewed || scale > Scale::Smoke) {
    throw std::invalid_argument("unknown Phase 5 regime or scale");
  }
  const bool paper = scale == Scale::Paper;
  Spec s;
  s.regime = regime;
  s.scale = scale;
  s.size = paper ? std::array<std::uint32_t, 3>{1U << 12U, 1U << 21U, 1U << 21U}
                 : std::array<std::uint32_t, 3>{1U << 8U, 1U << 15U, 1U << 15U};
  s.planted = paper ? 256U : 32U;
  switch (regime) {
    case Regime::Sparse:
      s.bits = 64U;
      s.seed = 0x5001U;
      break;
    case Regime::Moderate:
      s.bits = 36U;
      s.seed = 0x5002U;
      break;
    case Regime::Dense:
      s.bits = 40U;
      s.seed = 0x5003U;
      s.cluster_bits = paper ? 27U : 23U;  // about 2^26 (paper) and 2^14 (smoke) random matches
      break;
    case Regime::Skewed:
      s.bits = 69U;
      s.seed = 0x5004U;
      s.duplicates = s.planted_multiplicity = true;
      break;
  }
  return s;
}

double expected_random_outputs(const Spec& spec) {
  validate(spec);
  // Match probability of one (q, x, y) drawn from the law.  Duplicate runs
  // tie entries within a list, never across lists, so they keep it.  Cluster:
  // y = q + x means c = a + b + 1 < 2^(R+1), probability exactly 2^-(R+1).
  const double p = std::ldexp(1.0, -static_cast<int>(spec.cluster_bits != 0U ? spec.cluster_bits + 1U : spec.bits));
  return static_cast<double>(spec.size[0]) * static_cast<double>(spec.size[1]) * static_cast<double>(spec.size[2]) * p;
}

Instance generate(const Spec& spec) {
  validate(spec);
  // Account for every mandatory slot before allocating, even for a count
  // close to UINT32_MAX. Multiple copies are checked as they are drawn.
  constexpr std::array carries{6U, 19U, 32U, 45U, 58U};
  const std::array miss_bits{0U, 6U, 19U, 25U, 32U, 45U, 58U, 64U, spec.bits - 1U};
  const auto below_width = [&](std::uint32_t b) { return b < spec.bits; };
  const std::size_t chains = 2U + (spec.bits > 64U ? 1U : 0U) +
      static_cast<std::size_t>(std::count_if(carries.begin(), carries.end(), below_width));
  const auto miss_count = static_cast<std::size_t>(std::count_if(miss_bits.begin(), miss_bits.end(), below_width));
  const auto smallest = *std::min_element(spec.size.begin(), spec.size.end());
  if (spec.planted > smallest || chains + miss_count > smallest - spec.planted) {
    throw std::invalid_argument("Phase 5 specials exceed a list");
  }
  Instance out;
  out.spec = spec;
  out.planted.reserve(spec.planted + chains);
  out.near_misses.reserve(miss_count);
  sr::Synthetic& root = out.root;
  root.bits = spec.bits;
  Stream rng{spec.seed};

  // Specials first, so their values do not depend on the list sizes.  Offsets
  // are into special[L] until the random part's size is known.
  std::array<std::vector<sr::Value>, 3> special;
  for (auto& list : special) { list.reserve(spec.planted + chains + miss_count); }
  const auto plant = [&](const sr::Value q, const sr::Value x, const std::array<std::uint32_t, 3>& copies) {
    const std::array<sr::Value, 3> v{q, x, sr::add(q, x, spec.bits)};
    Planted p;
    for (std::size_t l = 0U; l < 3U; ++l) {
      if (copies[l] > spec.size[l] - miss_count - special[l].size()) {
        throw std::invalid_argument("Phase 5 specials exceed a list");
      }
      p.first[l] = static_cast<EntryId>(special[l].size());
      p.count[l] = copies[l];
      special[l].insert(special[l].end(), copies[l], v[l]);
    }
    out.planted.push_back(p);
  };
  for (std::uint32_t k = 0U; k < spec.planted; ++k) {
    const sr::Value q = draw(rng, spec, 0U);
    const sr::Value x = draw(rng, spec, 1U);
    std::array<std::uint32_t, 3> copies{1U, 1U, 1U};
    if (spec.planted_multiplicity) {
      for (std::uint32_t& c : copies) { c = 1U << (rng.next() % 3U); }
    }
    plant(q, x, copies);
  }
  // Carry chains: the 2^w wrap, a carry out of the low 64 bits, and a carry
  // across each digit boundary of the family split, leaf, mid and key.
  const sr::Value ones = top(spec.bits);
  const sr::Value one{1U, 0U};
  plant(ones, one, {1U, 1U, 1U});
  plant(ones, ones, {1U, 1U, 1U});
  if (spec.bits > 64U) { plant({~0ULL, 0U}, one, {1U, 1U, 1U}); }
  for (const std::uint32_t b : carries) {
    if (below_width(b)) {
      const std::uint64_t lo = rng.next();
      const std::uint64_t hi = rng.next();
      plant(sr::mask_value({((std::uint64_t{1} << b) - 1U) | (lo << b), hi}, spec.bits), one, {1U, 1U, 1U});
    }
  }
  // Near misses: y = q + x + 2^b, one bit from a match.  (Not named `near`:
  // <windows.h> defines that as an empty macro.)
  auto& misses = out.near_misses;
  for (const std::uint32_t b : miss_bits) {
    if (below_width(b)) {
      const sr::Value q = draw(rng, spec, 0U);
      const sr::Value x = draw(rng, spec, 1U);
      misses.push_back({static_cast<EntryId>(special[0].size()), static_cast<EntryId>(special[1].size()),
                        static_cast<EntryId>(special[2].size())});
      special[0].push_back(q);
      special[1].push_back(x);
      special[2].push_back(plus_bit(sr::add(q, x, spec.bits), b, spec.bits));
    }
  }

  // Random part, then the specials, in EntryId order.
  for (std::size_t l = 0U; l < 3U; ++l) {
    const auto random = static_cast<std::uint32_t>(spec.size[l] - special[l].size());
    out.random[l] = random;
    std::vector<sr::Value>& list = root.lists[l];
    list.reserve(spec.size[l]);
    if (spec.duplicates && l != 0U) {
      // Duplicate runs belong only to X and Y. Keep Q balanced.
      while (list.size() < random) {
        const sr::Value v = draw(rng, spec, l);
        const std::size_t run = run_length(rng);
        list.insert(list.end(), std::min(run, random - list.size()), v);
      }
    } else {
      for (std::uint32_t i = 0; i < random; ++i) { list.push_back(draw(rng, spec, l)); }
    }
    list.insert(list.end(), special[l].begin(), special[l].end());
  }
  for (Planted& p : out.planted) {
    for (std::size_t l = 0U; l < 3U; ++l) { p.first[l] += out.random[l]; }
  }
  for (Witness& n : misses) {
    for (std::size_t l = 0U; l < 3U; ++l) { n[l] += out.random[l]; }
  }

  sr::finish(root);  // donor families, the index over all 4,096 cells, full keys
  build_authority(out);
  return out;
}

std::uint64_t planted_witnesses(const Instance& instance) noexcept {
  std::uint64_t total = 0U;
  for (const Planted& p : instance.planted) {
    total += std::uint64_t{p.count[0]} * p.count[1] * p.count[2];
  }
  return total;
}

std::vector<Witness> oracle(const sr::Synthetic& root, const std::vector<EntryId>& q_ids) {
  const std::vector<sr::Value>& q = root.lists[0];
  const std::vector<sr::Value>& x = root.lists[1];
  const std::vector<sr::Value>& y = root.lists[2];
  if (std::adjacent_find(q_ids.begin(), q_ids.end(), [](const EntryId a, const EntryId b) { return a >= b; }) !=
          q_ids.end() ||
      (!q_ids.empty() && q_ids.back() >= q.size())) {
    throw std::invalid_argument("oracle Q ids must be strictly increasing EntryIds");
  }
  if (root.bits < 35U || root.bits > 69U) { throw std::invalid_argument("invalid Phase 5 oracle width"); }
  if (q_ids.empty() || x.empty() || y.empty()) { return {}; }
  struct Entry {
    std::uint64_t lo;
    std::uint32_t hi;  // at most five bits above the low word
    EntryId id;
    auto operator<=>(const Entry&) const = default;
  };
  // A missing low-word bit proves absence. Collisions only cause extra
  // binary searches. Always compare both words before accepting a match.
  const std::size_t words = std::bit_ceil((y.size() + 3U) / 4U);
  std::vector<std::uint64_t> present(words);
  const auto word = [words](std::uint64_t lo) { return (lo >> 6U) & (words - 1U); };
  const auto bit = [](std::uint64_t lo) { return std::uint64_t{1} << (lo & 63U); };
  std::vector<Entry> sorted;
  sorted.reserve(y.size());
  const auto mask = top(root.bits);
  const auto outside = [mask](sr::Value v) { return v.hi > mask.hi || v.lo > mask.lo; };
  if (std::any_of(q_ids.begin(), q_ids.end(), [&](EntryId a) { return outside(q[a]); }) ||
      std::any_of(x.begin(), x.end(), outside)) {
    throw std::invalid_argument("oracle input outside width");
  }
  for (std::size_t i = 0U; i < y.size(); ++i) {
    if (outside(y[i])) { throw std::invalid_argument("oracle Y outside width"); }
    present[word(y[i].lo)] |= bit(y[i].lo);
    sorted.push_back({y[i].lo, static_cast<std::uint32_t>(y[i].hi), static_cast<EntryId>(i)});
  }
  // The id tie-break orders equal Y values. Ascending a and b then give
  // lexicographic witnesses without sorting the (potentially huge) output.
  std::sort(sorted.begin(), sorted.end());
  std::vector<Witness> out;
  for (const EntryId a : q_ids) {
    for (std::size_t b = 0U; b < x.size(); ++b) {
      const sr::Value sum = sr::add(q[a], x[b], root.bits);
      if ((present[word(sum.lo)] & bit(sum.lo)) == 0U) { continue; }
      const Entry key{sum.lo, static_cast<std::uint32_t>(sum.hi), 0U};
      for (auto it = std::lower_bound(sorted.begin(), sorted.end(), key);
           it != sorted.end() && it->hi == sum.hi && it->lo == sum.lo; ++it) {
        out.push_back({a, static_cast<EntryId>(b), it->id});
      }
    }
  }
  return out;
}

rg::OutputDigest expected_digest(const std::vector<Witness>& witnesses) noexcept {
  rg::RootSink sink;  // no data, index or authority: only the frozen triple hashes
  for (const Witness& w : witnesses) {
    sink.emit_triple(w[0], w[1], w[2]);
  }
  rg::OutputDigest d = sink.digest;
  d.full_q = d.residue = d.triples;
  d.residue_sum = d.triple_sum;
  return d;
}

}  // namespace ter::phase5
