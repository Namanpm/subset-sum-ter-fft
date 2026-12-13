#include "ter_parallel_baselines.hpp"

// In Release, raw_hash_set.h returns before its debug-only checks
// (e.g. lines 1488, 4018 of 20250127.1). MSVC diagnoses their instantiations.
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4702)
#endif
#include <absl/container/flat_hash_map.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif
#include <chrono>

namespace ter::phase2 {
void abseil_cell(const mr8::Dataset& data, const a64::FamilyKeys& keys, const std::uint32_t s,
                 const std::uint32_t t, rg::RootSink& sink, std::uint64_t& build_ns) {
  const auto u = (s + t) & 63U;
  const auto& q = data.q_family[s];
  const auto& x = data.x_family[t];
  const auto& y = data.y_family[u];
  if (q.empty() || x.empty() || y.empty()) return;
  const auto start = std::chrono::steady_clock::now();
  // One head per complete key. Every Y posting survives, including equal keys.
  absl::flat_hash_map<std::uint64_t, std::size_t> head;
  head.reserve(y.size());
  std::vector<std::size_t> next(y.size());
  for (std::size_t i = 0; i < y.size(); ++i) {
    auto it = head.try_emplace(packed_key(keys, 2, u, i), y.size()).first;
    next[i] = it->second;
    it->second = i;
  }
  build_ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - start).count());
  const auto mask = (std::uint64_t{1} << (keys.full_bits - 6U)) - 1U;
  for (std::size_t i = 0; i < q.size(); ++i) {
    const auto a = packed_key(keys, 0, s, i) + ((s + t) >> 6U);
    for (std::size_t j = 0; j < x.size(); ++j) {
      const auto it = head.find((a + packed_key(keys, 1, t, j)) & mask);
      if (it == head.end()) continue;
      for (auto k = it->second; k != y.size(); k = next[k])
        sink.emit_triple(q[i].id, x[j].id, y[k].id);
    }
  }
}
}  // namespace ter::phase2
