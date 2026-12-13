#include "ter_phase2_sample.hpp"
#include <iostream>
#include <stdexcept>

int main() {
  using namespace ter::phase2;
  // Independent known-answer sequence, one flat id per stratum in row-major order.
  constexpr Sample expected{
      71,74,23,92,164,426,498,510,839,906,727,925,608,814,1010,888,
      1217,1160,1362,1180,1443,1257,1271,1080,1989,1741,1555,1754,1895,1963,1846,1913,
      2177,2441,2263,2142,2208,2094,2421,2361,2759,2831,2711,2904,2853,3050,2613,2684,
      3207,3528,3221,3096,3494,3435,3570,3262,3843,3855,3792,4062,3938,3695,3890,3775};
  if (sample() != expected) return 1;
  rg::RootIndex index;
  index.selected.fill(1);
  apply_sample(index, expected);
  if (index.selected_count != 64) return 2;
  for (std::uint32_t i = 0; i < 64; ++i) {
    const auto cell = expected[i];
    if (!index.active(cell / 64, cell % 64) || (cell / 512) * 8 + (cell % 64) / 8 != i) return 3;
  }
  for (const auto bad : {71U, 75U, 4096U}) {
    Sample changed = expected;
    changed[1] = bad;
    try { apply_sample(index, changed); return 4; } catch (const std::invalid_argument&) {}
  }
  ap::CpuClasses host{{13,12,23,22,11,10,1,0}, {21,20,19,18,17,16,15,14,9,8,7,6,5,4,3,2}};
  if (pins(host, 1) != std::vector<int>{13} || pins(host, 8) != host.performance ||
      pins(host, 24).size() != 24 || pins(host, 24)[8] != 21) return 5;
  for (const auto count : {0U, 2U, 6U, 22U, 25U}) {
    try { (void)pins(host, count); return 6; } catch (const std::invalid_argument&) {}
  }
  host.performance.erase(host.performance.begin());
  for (const auto count : {1U, 8U, 24U}) {
    try { (void)pins(host, count); return 7; } catch (const std::invalid_argument&) {}
  }
  std::cout << "Sample, identity, strata and CPU policy passed\n";
}
