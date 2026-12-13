// Phase 2 differential tests. Synthetic arithmetic is on the original
// whole-Q values. K2's candidate universe is low 25 bits, while the other
// reporters emit only whole-Q matches. Their final witness multisets agree.
#include "ter_parallel_baselines.hpp"

#include "ter_arwlf_campaign.hpp"
#include "ter_synthetic_root.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
namespace ac = ter::arwlf_campaign;
namespace ap = ter::arwlf_parallel;
namespace aw = ter::arwlf;
namespace p2 = ter::phase2;
namespace rg = ter::root_generalization;
namespace sr = ter::synthetic_root;
using Backend = p2::Backend;
using Digest = rg::OutputDigest;
using Witness = ap::Witness;

unsigned checks = 0;
unsigned failures = 0;

void check(const bool ok, const std::string& context) {
  ++checks;
  if (!ok && ++failures <= 25U) {
    std::cerr << "FAIL: " << context << '\n';
  }
}

constexpr std::array fields{
    &Digest::pair_hits, &Digest::group_emissions, &Digest::triples, &Digest::full_q, &Digest::residue,
    &Digest::structural, &Digest::residue_sum, &Digest::pair_sum, &Digest::group_sum, &Digest::triple_sum,
    &Digest::triple_xor, &Digest::triple_sum2, &Digest::residual_mismatches, &Digest::directory_misses};
static_assert(fields.size() == 14U && sizeof(Digest) == fields.size() * sizeof(std::uint64_t));

bool same(const Digest& a, const Digest& b) {
  return std::all_of(fields.begin(), fields.end(), [&](const auto member) { return a.*member == b.*member; });
}

struct Reference {
  Digest k2;
  Digest full;
  std::vector<Witness> witnesses;
};

// Synthetic authority only. Encode Q + X - Y = 0 mod 2^bits in the original
// residue words. For bits < 32, align the low-32 prefilter to the high end of
// a word, so a full wrap is still zero in the prefilter. Odd A IDs violate the
// zero-parent shape to distinguish structural acceptance from residue hits.
ter::translated_tag::AuthorityTables authority(const sr::Synthetic& root) {
  ter::translated_tag::AuthorityTables a;
  a.ok = true;
  a.n = a.quotient_bits = root.bits;
  a.residue_words = (root.bits + 31U) / 32U;
  a.root_target.resize(a.residue_words);
  a.expected_parent.zero = root.bits;
  a.shape_available = true;
  for (std::size_t l = 0; l < 3U; ++l) {
    a.list_sizes[l] = root.lists[l].size();
    a.digits[l].resize(root.lists[l].size() * root.bits);
    for (std::size_t id = 0; id < root.lists[l].size(); ++id) {
      sr::Value v = root.lists[l][id];
      if (l == 2U) {
        v = sr::mask_value({0ULL - v.lo, ~v.hi + (v.lo == 0U ? 1U : 0U)}, root.bits);
      }
      a.quotient[l].push_back(static_cast<std::uint32_t>(v.lo << (root.bits < 32U ? 32U - root.bits : 0U)));
      a.residue[l].push_back(static_cast<std::uint32_t>(v.lo));
      if (root.bits > 32U) { a.residue[l].push_back(static_cast<std::uint32_t>(v.lo >> 32U)); }
      if (root.bits > 64U) { a.residue[l].push_back(static_cast<std::uint32_t>(v.hi)); }
      if (l == 0U && (id & 1U) != 0U) { a.digits[l][id * root.bits] = 1; }
    }
  }
  return a;
}

// Use the frozen sink with no authority only for the specified triple hashes.
// Membership, stage counts, global pair offsets and IDs are computed here.
Reference brute_force(const sr::Synthetic& root) {
  Reference out;
  rg::RootSink low;
  rg::RootSink full;
  std::uint64_t qpos = 0U;
  for (std::uint32_t s = 0; s < rg::kFamilies; ++s) {
    for (const auto& q : root.data->q_family[s]) {
      std::uint64_t xpos = 0U;
      for (std::uint32_t t = 0; t < rg::kFamilies; ++t) {
        for (const auto& x : root.data->x_family[t]) {
          const auto pair = (qpos << 32U) | xpos++;
          if (!root.index.active(s, t)) { continue; }
          const auto sum = sr::add(root.lists[0][q.id], root.lists[1][x.id], root.bits);
          bool pair_found = false;
          for (std::size_t i = 0; i < root.lists[2].size(); ++i) {
            const auto y = root.lists[2][i];
            if (((sum.lo ^ y.lo) & 0x1FFFFFFULL) != 0U) { continue; }
            if (!pair_found) {
              ++low.digest.pair_hits;
              low.digest.pair_sum += rg::mix64(pair);
              pair_found = true;
            }
            const auto c = static_cast<ter::EntryId>(i);
            low.emit_triple(q.id, x.id, c);
            if (static_cast<std::uint32_t>(sum.lo ^ y.lo) != 0U) { continue; }
            ++low.digest.full_q;
            if (sum.lo != y.lo || sum.hi != y.hi) { continue; }
            full.emit_triple(q.id, x.id, c);
            ++full.digest.full_q;
            out.witnesses.push_back({q.id, x.id, c});
            if ((q.id & 1U) == 0U) { ++full.digest.structural; }
          }
        }
      }
      ++qpos;
    }
  }
  std::sort(out.witnesses.begin(), out.witnesses.end());
  check(sr::same_triples(sr::oracle(root), full.digest), "whole-Q oracle agrees on raw IDs");
  low.digest.residue = full.digest.residue = out.witnesses.size();
  low.digest.residue_sum = full.digest.residue_sum = full.digest.triple_sum;
  low.digest.structural = full.digest.structural;
  out.k2 = low.digest;
  out.full = full.digest;
  return out;
}

void compare(const rg::RootSink& proto, const ter::a64::FamilyKeys& keys, const Reference& ref,
             const std::string& name) {
  const auto& index = *proto.index;
  const auto& data = *proto.data;
  std::uint64_t pairs = 0;
  for (std::uint32_t s = 0; s < rg::kFamilies; ++s) {
    for (std::uint32_t t = 0; t < rg::kFamilies; ++t) {
      if (index.active(s, t)) { pairs += data.q_family[s].size() * data.x_family[t].size(); }
    }
  }
  // One thread replays the selected cells in ascending order and must stop
  // at the last one holding a reference witness: `last` is its 1-based rank.
  std::uint32_t last = 0;
  if (!ref.witnesses.empty()) {
    std::vector<std::uint32_t> q_family(static_cast<std::size_t>(proto.authority->list_sizes[0]));
    std::vector<std::uint32_t> x_family(static_cast<std::size_t>(proto.authority->list_sizes[1]));
    for (std::uint32_t f = 0; f < rg::kFamilies; ++f) {
      for (const auto& posting : data.q_family[f]) { q_family.at(posting.id) = f; }
      for (const auto& posting : data.x_family[f]) { x_family.at(posting.id) = f; }
    }
    std::vector<std::uint32_t> rank(index.selected.size());
    for (std::uint32_t i = 0, r = 0; i < rank.size(); ++i) {
      if (index.selected[i] != 0U) { rank[i] = ++r; }
    }
    for (const auto& w : ref.witnesses) {
      last = std::max(last, rank[q_family.at(w[0]) * rg::kFamilies + x_family.at(w[1])]);
    }
  }
  for (const auto backend : {Backend::K2, Backend::Hash, Backend::Abseil, Backend::Ips2ra, Backend::Arwlf}) {
    if (backend == Backend::Arwlf && keys.full_bits < 35U) { continue; }
    for (const auto threads : {1U, 3U}) {
      p2::Options opts;
      opts.threads = threads;
      for (const bool collect : {false, true}) {
        const auto tag = name + " " + p2::label(backend) + " T=" + std::to_string(threads) +
                         (collect ? " witness" : " digest");
        const auto result = p2::run(backend, data, index, keys, proto, opts, collect);
        check(same(result.digest, backend == Backend::K2 ? ref.k2 : ref.full), tag + " 14 native fields");
        check(collect ? result.witnesses == ref.witnesses : result.witnesses.empty(), tag + " IDs and order");
        std::uint64_t logical = 0, witnesses = 0, cells = 0, replay = 0, pieces = 0;
        for (const auto& th : result.telemetry.threads) {
          logical += th.logical_pairs;
          witnesses += th.witnesses;
          cells += th.cells;
          replay += th.witness_calls;
          pieces += th.witness_pieces;
        }
        check(cells == index.selected_count && result.telemetry.cells == cells && logical == pairs,
              tag + " exactly one logical pass");
        check(witnesses == result.witnesses.size() && (collect || replay == 0U), tag + " replay accounting");
        if (backend != Backend::Arwlf) {
          check(collect ? (threads == 1U ? pieces == last : pieces <= cells) : pieces == 0U,
                tag + " replay stops at the last witness cell");
        }
      }
    }
  }
}

// The frozen sink appends in a noexcept function. Count first and reserve
// before allowing a replay, even for the test-only scalar authority.
template <class Run>
Digest serial(rg::RootSink sink, const Run& run, std::vector<Witness>& ids) {
  sink.reset();
  run(sink);
  const Digest counted = sink.digest;
  ids.clear();
  if (counted.residue != 0U) {
    ids.reserve(static_cast<std::size_t>(counted.residue));
    sink.witnesses = &ids;
    sink.reset();
    run(sink);
    check(same(sink.digest, counted) && ids.size() == counted.residue, "reference replay");
    std::sort(ids.begin(), ids.end());
  }
  return counted;
}

Reference synthetic(const sr::Synthetic& root, const std::string& name) {
  const auto auth = authority(root);
  auto proto = sr::make_sink(root);
  proto.authority = &auth;
  const Reference ref = brute_force(root);
  std::vector<Witness> ids;
  const Digest k2 = serial(proto, [&](rg::RootSink& sink) { rg::run_k2(*root.data, sink); }, ids);
  check(same(k2, ref.k2) && ids == ref.witnesses, name + " frozen K2 vs independent low-25 oracle");
  compare(proto, root.keys, ref, name);
  return ref;
}

void test_failures(const sr::Synthetic& root) {
  const auto auth = authority(root);
  auto proto = sr::make_sink(root);
  proto.authority = &auth;
  proto.digest.triples = 17U;
  const auto invoke = [&](const p2::Options& opts) {
    static_cast<void>(p2::run(Backend::Hash, *root.data, root.index, root.keys, proto, opts, true));
  };
  p2::Options bad;
  bad.threads = 0U;
  try {
    invoke(bad);
    check(false, "zero threads accepted");
  } catch (const std::invalid_argument&) {
    check(proto.digest.triples == 17U, "invalid input preserves caller state");
  }
  bad.threads = 1U;
  bad.memory_limit_bytes = 1U;
  try {
    invoke(bad);
    check(false, "one-byte hash budget accepted");
  } catch (const std::length_error&) {
    check(proto.digest.triples == 17U, "memory refusal preserves caller state");
  }
  for (const auto method : p2::backends) {
    try {
      (void)p2::run(method, *root.data, root.index, root.keys, proto, bad, false);
      check(false, "one byte accepted by " + std::string(p2::label(method)));
    } catch (const std::length_error&) {
      check(true, "preflight");
    }
  }
  bad.memory_limit_bytes = 1024U * 1024U;
  try {
    (void)p2::run(Backend::Arwlf, *root.data, root.index, root.keys, proto, bad, false);
    check(false, "one ARWLF Y table plus scratch exceeds one MiB");
  } catch (const std::length_error&) {
    check(true, "ARWLF table preflight");
  }
  auto malformed = auth;
  malformed.residue[0].clear();
  proto.authority = &malformed;
  try {
    (void)p2::run(Backend::Abseil, *root.data, root.index, root.keys, proto, {}, false);
    check(false, "bad authority accepted");
  } catch (const std::invalid_argument&) {
    check(true, "authority layout guard");
  }
}

void test_synthetic() {
  const Digest empty;
  check(p2::equal(empty, empty), "digest equality reflexive");
  for (const auto member : fields) {
    Digest changed;
    changed.*member = 1U;
    check(!p2::equal(empty, changed), "every field participates in the benchmark acceptance gate");
  }
  for (const auto bits : {25U, 35U, 47U, 63U, 64U, 65U, 69U}) {
    sr::Synthetic root;
    root.bits = bits;
    constexpr sr::Value one{1U, 0U};
    constexpr sr::Value zero{};
    const auto max = sr::mask_value({~0ULL, ~0ULL}, bits);
    root.lists[0] = {zero, zero, max, {63U, 0U}, {27U, 0U}};
    root.lists[1] = {zero, zero, one, max, {15U, 0U}};
    root.lists[2] = {zero, zero, {64U, 0U}, {42U, 0U}, sr::add(max, max, bits)};
    // Matches on low 25 only, low 32 only and low 64 only.
    if (bits > 25U) { root.lists[2].push_back({1ULL << 25U, 0U}); }
    if (bits > 32U) { root.lists[2].push_back({1ULL << 32U, 0U}); }
    if (bits > 64U) {
      root.lists[0].push_back({~0ULL, 0U});
      root.lists[2].push_back({0U, 1U});
    }
    sr::finish(root);
    auto& index = root.index;
    index.selected.fill(0U);
    // In particular (27,15) holds a real match and is deliberately excluded.
    for (const auto cell : {0U, 63U * 64U + 1U, 63U * 64U + 63U, 27U * 64U, 4U * 64U + 1U}) {
      index.selected[cell] = 1U;
    }
    index.selected_count = 5U;
    const auto ref = synthetic(root, "Q=" + std::to_string(bits));
    check(ref.full.residue >= 8U && ref.full.structural < ref.full.residue, "multiplicity and structural filter");
    if (bits > 32U) {
      check(ref.k2.triples > ref.k2.full_q && ref.k2.full_q > ref.k2.residue, "two distinct K2 rejection stages");
    }
    if (bits == 69U) {
      test_failures(root);
      index.selected.fill(0U);
      index.selected_count = 0U;
      synthetic(root, "empty selection");
      index.selected[27U * 64U] = 1U;
      index.selected_count = 1U;
      synthetic(root, "nonempty Q and X, no Y");
      // Witnesses only in cell 0: one thread must not replay cell 27*64.
      index.selected[0] = 1U;
      index.selected_count = 2U;
      const auto early = synthetic(root, "replay stops before a later empty cell");
      check(!early.witnesses.empty(), "early-stop fixture holds witnesses");
    }
  }
  // Every candidate matches the low 64 bits, none is exact.
  sr::Synthetic negative;
  negative.bits = 69U;
  negative.lists[0] = {{0U, 0U}};
  negative.lists[1] = {{0U, 0U}};
  negative.lists[2] = {{0U, 1U}};
  sr::finish(negative);
  negative.index.selected.fill(0U);
  negative.index.selected[0] = 1U;
  negative.index.selected_count = 1U;
  const auto miss = synthetic(negative, "high-bit-only mismatch");
  check(miss.k2.full_q == 1U && miss.full.triples == 0U && miss.witnesses.empty(), "high-bit rejection");

  // A nontrivial ordering of sorted inputs with repeated keys and wrap.
  auto skew = sr::make_root(69U, 0xD0B1EULL, 180U, 2U);
  skew.index.selected.fill(0U);
  skew.index.selected_count = 0;
  for (std::size_t i = 0; i < 180U; ++i) {
    const auto cell = (skew.lists[0][i].lo & 63U) * 64U + (skew.lists[1][i].lo & 63U);
    if (skew.index.selected[cell] == 0U) {
      skew.index.selected[cell] = 1U;
      ++skew.index.selected_count;
    }
  }
  synthetic(skew, "skewed families");
}

void test_anchor(rg::Workload& workload) {
  rg::RootIndex index;
  rg::build_root_index(*workload.data, index);
  rg::select_microproblems(index, 1U);
  const auto first = std::find(index.selected.begin(), index.selected.end(), 1U);
  const auto cell = static_cast<std::uint32_t>(first - index.selected.begin());
  const ac::PlantedTargets plant(workload, cell, ac::Plant{ac::PlantKind::Positive, 1U, 0xB1A57002ULL});
  const auto keys = ter::a64::build_family_keys(workload);
  if (!keys.ok || plant.expected().size() != 1U) { throw std::runtime_error("bad planted n=72 fixture"); }
  rg::build_root_index(*workload.data, index);
  rg::select_microproblems(index, 5U);  // bounded n=72 test only, includes the anchor
  rg::RootSink proto;
  proto.data = workload.data.get();
  proto.index = &index;
  proto.authority = &workload.authority;
  Reference ref;
  ref.k2 = serial(proto, [&](rg::RootSink& sink) { rg::run_k2(*workload.data, sink); }, ref.witnesses);
  std::vector<Witness> ids;
  const auto oracle = serial(proto, [&](rg::RootSink& sink) {
    rg::run_oracle(*workload.data, index, sink);
  }, ids);
  check(ids == ref.witnesses && std::count(ids.begin(), ids.end(), plant.expected().front()) == 1 &&
            oracle.residue_sum == ref.k2.residue_sum && oracle.structural == ref.k2.structural,
        "n=72 scalar oracle vs K2 including planted positive exactly once");
  ref.full = serial(proto, [&](rg::RootSink& sink) {
    if (aw::run_arwlf(*workload.data, index, keys, aw::Config{}, sink, nullptr) != aw::Status::Completed) {
      throw std::runtime_error("serial ARWLF did not complete");
    }
  }, ids);
  check(ids == ref.witnesses && ref.full.residue == ref.k2.residue && ref.full.residue_sum == ref.k2.residue_sum &&
            ref.full.structural == ref.k2.structural, "n=72 frozen references agree on final outputs");
  compare(proto, keys, ref, "n=72 planted");
}
}  // namespace

int main(int argc, char** argv) try {
  if (argc == 1) {
    test_synthetic();
  } else if (argc == 2) {
    if (!std::filesystem::exists(argv[1])) {
      std::cout << "SKIPPED: n=72 snapshot missing\n";
      return 77;
    }
    auto workload = rg::load_snapshot_workload(argv[1], true);
    if (workload->status != rg::WorkloadStatus::Completed || workload->n != 72U || !workload->authority.ok) {
      throw std::runtime_error("expected a validated n=72 root with authority");
    }
    test_anchor(*workload);
  } else {
    return 2;
  }
  std::cout << "Phase 2 " << (argc == 1 ? "synthetic" : "anchor") << ": " << checks << " checks, "
            << failures << " failures\n";
  return failures == 0U ? 0 : 1;
} catch (const std::exception& e) {
  std::cerr << "FAIL: " << e.what() << '\n';
  return 1;
}
