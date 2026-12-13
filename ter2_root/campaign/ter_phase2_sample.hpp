#pragma once
#include "ter_parallel_baselines.hpp"

namespace ter::phase2 {
using Sample = std::array<std::uint32_t, 64>;
inline constexpr std::uint64_t sample_seed = 0x20261213ULL;
Sample sample();
void apply_sample(rg::RootIndex& index, const Sample& cells);
std::vector<int> pins(const ap::CpuClasses& classes, std::uint32_t threads);
}  // namespace ter::phase2
