#pragma once

// JPDC Phase 5 (PHASE_PLANS.txt): synthetic exact three-list modular joins
//     Q[a] + X[b] == Y[c]  (mod 2^w),  35 <= w <= 69,
// on data with no TER origin: no instance, no ternary parent, no attempt.
//
// Regimes (spec() is the only source of their parameters; PHASE_PLANS.txt
// Phase 5 records them):
//   sparse    uniform w = 64 values: only planted triples match
//   moderate  uniform w = 36 values: about |Q||X||Y| / 2^36 random matches
//   dense     top-of-range cluster, w = 40: Q, X = 2^w - 1 - a with a below
//             2^R, Y with a below 2^(R+1), so every random match wraps 2^w and
//             about |Q||X||Y| / 2^(R+1) triples match
//   skewed    key-frequency skew, uniform w = 69 values (5 bits above 64):
//             random X and Y keys come in runs of 1, 2, 4, ..., 256 equal
//             values, each run length holding the same share of the entries;
//             planted members repeated 1, 2 or 4 times.  Q (the 2^12-entry
//             list) gets no runs and families stay uniform: |Q_s| scales every
//             method's per-cell cost, so uneven families would mainly measure
//             the Phase 2 adapters' flat-order batches, not the joins.
// Every regime also plants carry chains (the 2^w wrap, the carry out of bit
// 64 when w > 64, carries across bits 6, 19, 32, 45, 58 where below
// min(w, 64)) and near misses one bit away from a match (bits 0, 6, 19, 25,
// 32, 45, 58, 64, w - 1 where below w).  Every value comes from one SplitMix64
// stream (integer arithmetic only), so a Spec fixes its instance on any host.
//
// The workload has the donor shape every root backend reads, built by
// ter::synthetic_root::finish(), the construction the synthetic root tests
// use: 64 families by the low 6 bits, all 4,096 (s, t) cells selected, full
// keys.  The join authority stands in for TER's: its low-32 prefilter and its
// multi-word residue check (frozen tt::residue_sum_matches_root) hold exactly
// when the whole values satisfy the equation, and it has no structural rule.
// So the frozen sink counts every exact triple as residue-exact and collects
// it as a witness, `structural` stays 0, and nothing is labelled TER.

#include "ter_synthetic_root.hpp"
#include "ter_translated_tag_dataset.hpp"

#include <array>
#include <cstdint>
#include <string_view>
#include <vector>

namespace ter::phase5 {

namespace sr = ter::synthetic_root;
namespace rg = ter::root_generalization;
namespace tt = ter::translated_tag;

using Witness = std::array<EntryId, 3>;

enum class Regime : std::uint8_t { Sparse, Moderate, Dense, Skewed };
inline constexpr std::array regimes{Regime::Sparse, Regime::Moderate, Regime::Dense, Regime::Skewed};

// Paper: |Q| = 2^12, |X| = |Y| = 2^21.  Smoke: |Q| = 2^8, |X| = |Y| = 2^15
// (the CTest oracle suite and the CLI smoke run).  Same laws and seeds.
enum class Scale : std::uint8_t { Paper, Smoke };

struct Spec {
  Regime regime = Regime::Sparse;
  Scale scale = Scale::Smoke;
  std::uint32_t bits = 64;                // w: 35 (ARWLF needs W >= 29) .. 69 (5 high bits)
  std::uint64_t seed = 0;
  std::array<std::uint32_t, 3> size{};    // |Q|, |X|, |Y|, planted and special entries included
  std::uint32_t cluster_bits = 0;         // 0: uniform values; R: the top-of-range cluster above
  bool duplicates = false;                // random X and Y keys in runs of 1..256 equal values
  std::uint32_t planted = 0;              // planted value triples, besides the fixed specials
  bool planted_multiplicity = false;      // each planted member repeated 1, 2 or 4 times
};

[[nodiscard]] const char* label(Regime regime) noexcept;
[[nodiscard]] const char* label(Scale scale) noexcept;
[[nodiscard]] Regime parse_regime(std::string_view name);  // std::invalid_argument if unknown
[[nodiscard]] Spec spec(Regime regime, Scale scale);

// Expected matches if every entry, specials included, followed the regime
// law: |Q||X||Y| times the law's match probability (2^-w uniform, 2^-(R+1)
// cluster).  Planted members are drawn from the law; the carry chains and
// near misses (under 20 entries per list) are not.  A statistical figure: the
// CTest pins it and checks the dense smoke volume against it.
[[nodiscard]] double expected_random_outputs(const Spec& spec);

// One planted value triple: member L occupies EntryIds [first[L], first[L] + count[L]).
// Every combination of the three ranges is an exact match.
struct Planted {
  std::array<EntryId, 3> first{};
  std::array<std::uint32_t, 3> count{};
};

struct Instance {
  Spec spec;
  sr::Synthetic root;                    // whole values by EntryId, donor families, index, keys
  std::array<std::uint32_t, 3> random{}; // EntryIds below random[L] were drawn from the regime law
  std::vector<Planted> planted;          // planted value triples and carry chains
  std::vector<Witness> near_misses;      // one bit from a match: never an output
  tt::AuthorityTables authority;         // q + x - y == 0 (mod 2^w); no structural rule
  std::uint64_t hash = 0;                // over w, the sizes and every whole value, EntryId order
};

// Throws std::invalid_argument for a spec outside the documented ranges.
[[nodiscard]] Instance generate(const Spec& spec);

// Planted combinations, sum over planted of count[0] * count[1] * count[2].
[[nodiscard]] std::uint64_t planted_witnesses(const Instance& instance) noexcept;

// Independent whole-value oracle for 35..69 bit inputs. Return sorted
// (a, b, c) with a in q_ids (strictly increasing) and Q[a] + X[b] == Y[c]
// (mod 2^w). In a nonempty search, each selected Q value and every X and Y
// value must fit w bits, otherwise the oracle throws std::invalid_argument.
// A low-word bitmap skips impossible searches. Each hit still
// requires whole-value sr::add, lower_bound and equality over sorted Y,
// independent of the backends' families, keys, leaves and authority.
[[nodiscard]] std::vector<Witness> oracle(const sr::Synthetic& root, const std::vector<EntryId>& q_ids);

// The 14-field digest a full-key reporter must produce with the join
// authority for exactly these witnesses: the frozen sink's triple hashes, every
// triple low-32 and residue exact, residue_sum = triple_sum, all else zero.
[[nodiscard]] rg::OutputDigest expected_digest(const std::vector<Witness>& witnesses) noexcept;

}  // namespace ter::phase5
