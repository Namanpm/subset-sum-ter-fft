#include "ter_parallel_baselines.hpp"
#include "ter_synthetic_root.hpp"

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <limits>
#include <vector>

namespace {
namespace p = ter::phase2;
namespace sr = ter::synthetic_root;

// Compare both order and posting identity independently of the join. The
// largest family exceeds IPS2Ra's parallel threshold even for 24 workers.
// The 47-bit case forces parallelGetLevels (shared most significant byte).
void check_sorted(const std::uint32_t bits, const std::size_t size, const std::uint32_t threads) {
  sr::Synthetic root;
  root.bits = bits;
  sr::Rng rng{0xA31509U};
  for (std::size_t l = 1U; l <= 2U; ++l) {
    for (std::size_t i = 0U; i < size; ++i) {
      auto v = sr::mask_value({rng.next() & ~std::uint64_t{63}, rng.next()}, bits);
      if (i % 7U == 0U) {
        v = {0U, 0U};  // equal keys, distinct original EntryIds
      }
      root.lists[l].push_back(v);
    }
    root.lists[l].push_back({1U, 0U});  // family 1 is outside the selection
  }
  sr::finish(root);
  root.index.selected.fill(0U);
  root.index.selected[0] = 1U;
  root.index.selected_count = 1U;
  p::Options options;
  options.threads = threads;
  p::Sorted sorted;
  std::vector<p::ap::ThreadTelemetry> workers(threads);
  if (size == 16385U) {
    // There is room for both sorted arrays, but no donor buffer.
    options.memory_limit_bytes = 2U * size * sizeof(p::SortEntry);
    try {
      p::prepare_sorted(*root.data, root.index, root.keys, options, sorted, workers);
      throw std::runtime_error("missing IPS2Ra scratch limit");
    } catch (const std::length_error&) {
      options.memory_limit_bytes = std::numeric_limits<std::size_t>::max();
    }
  }
  if (size == 1U) {
    options.cpus.assign(threads, -1);
    bool refused = false;
    try {
      p::prepare_sorted(*root.data, root.index, root.keys, options, sorted, workers);
    } catch (const std::runtime_error&) {
      refused = true;
    }
    if (!refused) {
      throw std::runtime_error("IPS2Ra started with failed pin");
    }
    options.cpus.clear();
  }
  p::prepare_sorted(*root.data, root.index, root.keys, options, sorted, workers);
  if (workers[0].index_bytes_sum != 2U * size * sizeof(p::SortEntry)) {
    throw std::runtime_error("IPS2Ra posting storage accounting");
  }
  for (std::size_t l = 1U; l <= 2U; ++l) {
    const auto& families = l == 1U ? sorted.x : sorted.y;
    if (!families[1].empty() || families[0].size() != size) {
      throw std::runtime_error("wrong IPS2Ra selection or size");
    }
    std::vector<bool> seen(size);
    std::uint64_t previous = 0U;
    for (const auto& [key, id] : families[0]) {
      if (id >= size || seen[id] || key < previous) {
        throw std::runtime_error("IPS2Ra lost a posting or returned unsorted keys");
      }
      const sr::Value v = root.lists[l][id];
      if (key != ((v.lo >> 6U) | (v.hi << 58U))) {
        throw std::runtime_error("IPS2Ra posting/key mismatch");
      }
      seen[id] = true;
      previous = key;
    }
  }
}
// Upstream ef34076 parallelGetLevels returned "already sorted" when every
// worker's stripe was sorted, without comparing neighbouring stripes. Keys
// below 2^41 share their top byte, so the parallel level scan runs. Stripe k
// (the donor splits n into ceil(n / threads) stripes) holds ascending keys with
// a high part that falls from stripe to stripe: every stripe is sorted, the
// array is not. Posting order follows the low 19 bits, which ascend with i.
void check_striped(const std::uint32_t threads) {
  constexpr std::size_t size = 16385U;
  const std::size_t stripe = (size + threads - 1U) / threads;
  sr::Synthetic root;
  root.bits = 47U;
  for (std::size_t l = 1U; l <= 2U; ++l) {
    for (std::size_t i = 0U; i < size; ++i) {
      const std::uint64_t key = i + (std::uint64_t{threads - 1U - i / stripe} << 30U);
      root.lists[l].push_back({key << 6U, 0U});
    }
  }
  sr::finish(root);
  root.index.selected.fill(0U);
  root.index.selected[0] = 1U;
  root.index.selected_count = 1U;
  p::Options options;
  options.threads = threads;
  p::Sorted sorted;
  std::vector<p::ap::ThreadTelemetry> workers(threads);
  p::prepare_sorted(*root.data, root.index, root.keys, options, sorted, workers);  // throws if unordered
  for (const auto* family : {&sorted.x[0], &sorted.y[0]}) {
    if (family->size() != size || !std::is_sorted(family->begin(), family->end(),
        [](const p::SortEntry& a, const p::SortEntry& b) { return a.key < b.key; })) {
      throw std::runtime_error("IPS2Ra stripe-sorted input returned unsorted");
    }
  }
}
}  // namespace

int main() {
  try {
    for (const auto threads : {4U, 8U, 24U}) check_striped(threads);
    for (const auto threads : {1U, 4U}) {
      for (const auto bits : {47U, 69U}) {
        for (const auto size : {0U, 1U, 256U, 257U, 16385U}) {
          check_sorted(bits, size, threads);
        }
      }
    }
    for (const auto threads : {8U, 24U}) {
      for (const auto bits : {47U, 69U}) check_sorted(bits, 16385U, threads);
    }
    std::cout << "IPS2Ra order and posting identity: 24 cases and 3 stripe-boundary cases passed\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
