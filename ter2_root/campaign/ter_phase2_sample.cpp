#include "ter_phase2_sample.hpp"

#include <algorithm>
#include <stdexcept>

namespace ter::phase2 {
Sample sample() {
  Sample cells{};
  std::uint64_t state = sample_seed;
  for (std::uint32_t i = 0; i < cells.size(); ++i) {
    // mix64 includes the SplitMix64 increment. Six bits are uniform on 64 offsets.
    const auto offset = static_cast<std::uint32_t>(rg::mix64(state) & 63U);
    state += 0x9E3779B97F4A7C15ULL;
    const auto s = (i / 8U) * 8U + offset / 8U;
    const auto t = (i % 8U) * 8U + offset % 8U;
    cells[i] = s * rg::kFamilies + t;
  }
  return cells;
}

void apply_sample(rg::RootIndex& index, const Sample& cells) {
  if (cells != sample()) throw std::invalid_argument("wrong Phase 2 sample");
  index.selected.fill(0);
  for (const auto id : cells) index.selected[id] = 1;
  index.selected_count = static_cast<std::uint32_t>(cells.size());
}

std::vector<std::uint32_t> select_strata(const Sample& cells, const std::uint32_t k) {
  if (k != 8U && k != 16U && k != 32U && k != 64U) throw std::invalid_argument("strata count must be 8, 16, 32 or 64");
  const std::uint32_t m = k / 8U;
  std::vector<std::uint32_t> out;
  out.reserve(k);
  for (std::uint32_t i = 0; i < cells.size(); ++i) {
    const std::uint32_t r = i / 8U, c = i % 8U;
    if ((c + 8U - r % 8U) % (8U / m) == 0U) out.push_back(cells[i]);
  }
  return out;
}

std::vector<int> pins(const ap::CpuClasses& classes, const std::uint32_t threads) {
  auto cpus = classes.performance;
  if (cpus.empty() || cpus.front() != 13) throw std::invalid_argument("favored CPU 13 unavailable");
  if (threads == 1U) return {cpus.front()};
  if ((threads != 8U && threads != 24U) || cpus.size() != 8U)
    throw std::invalid_argument("expected 1, 8 P or 24 all");
  if (threads == 24U) cpus.insert(cpus.end(), classes.efficiency.begin(), classes.efficiency.end());
  if (cpus.size() != threads) throw std::invalid_argument("incomplete CPU group");
  return cpus;
}
}  // namespace ter::phase2
