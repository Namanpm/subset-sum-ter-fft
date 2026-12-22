#pragma once
#include "ter_parallel_baselines.hpp"

namespace ter::phase2 {
using Sample = std::array<std::uint32_t, 64>;
inline constexpr std::uint64_t sample_seed = 0x20261213ULL;
Sample sample();
void apply_sample(rg::RootIndex& index, const Sample& cells);
// Declared reduced selection shared by both Phase 2 harnesses (pilots and
// budget-limited runs): k in {8, 16, 32, 64} of the 64 strata, in sample order.
// Stratum i covers s-band i / 8 and t-band i % 8.  With m = k / 8, s-band r
// keeps the t-bands (r + j * 8 / m) mod 8 for j < m, so every s-band and every
// t-band holds exactly m selected strata.  Throws std::invalid_argument for
// other k.
std::vector<std::uint32_t> select_strata(const Sample& cells, std::uint32_t k);
std::vector<int> pins(const ap::CpuClasses& classes, std::uint32_t threads);
}  // namespace ter::phase2
