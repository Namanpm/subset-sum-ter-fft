#pragma once

#include "ter_arwlf_parallel.hpp"

#include <limits>

namespace ter::phase2 {
namespace rg = ter::root_generalization;
namespace mr8 = ter::microreport8;
namespace a64 = ter::a64;
namespace ap = ter::arwlf_parallel;

enum class Backend { Arwlf, K2, Hash, Abseil, Ips2ra };
inline constexpr std::array backends{Backend::Arwlf, Backend::K2, Backend::Hash, Backend::Abseil, Backend::Ips2ra};

// ARWLF runs the fixed Phase 3 schedule (PHASE_PLANS.txt). Set explicitly so
// the recorded labels cannot drift from the driver's defaults.
inline constexpr ap::Schedule kArwlfSchedule = ap::Schedule::Steal;
inline constexpr std::uint32_t kArwlfGrain = 1U;
inline constexpr std::uint32_t kArwlfStealBatches = 8U;

struct Options {
  std::uint32_t threads = 1;
  std::vector<int> cpus;  // empty for unpinned differential tests
  std::size_t memory_limit_bytes = std::numeric_limits<std::size_t>::max();
  const ap::FamilyStats* stats = nullptr;
};

struct Result {
  rg::OutputDigest digest;
  std::vector<ap::Witness> witnesses;
  ap::Telemetry telemetry;
};

const char* label(Backend backend) noexcept;
bool equal(const rg::OutputDigest& a, const rg::OutputDigest& b) noexcept;
// Inputs belong to the same immutable, validated workload. No output escapes on failure.
Result run(Backend backend, const mr8::Dataset& data, const rg::RootIndex& index,
           const a64::FamilyKeys& keys, const rg::RootSink& proto, const Options& options, bool witness);

// Internal adapters. The family split removes 6 bits, leaving at most 63.
// Keep the high quotient bits and carry in this single unsigned domain.
inline std::uint64_t packed_key(const a64::FamilyKeys& keys, std::size_t list, std::uint32_t family, std::size_t i) {
  return keys.key[list][family][i] | (std::uint64_t{keys.hi[list][family][i]} << keys.residual_bits);
}
struct SortEntry { std::uint64_t key; EntryId id; };
struct Sorted { std::array<std::vector<SortEntry>, 64> x, y; };
bool pin(int cpu) noexcept;
void prepare_sorted(const mr8::Dataset&, const rg::RootIndex&, const a64::FamilyKeys&,
                    const Options&, Sorted&, std::vector<ap::ThreadTelemetry>&);
void merge_cell(const mr8::Dataset&, const a64::FamilyKeys&, const Sorted&, std::uint32_t s,
                std::uint32_t t, rg::RootSink&);
void abseil_cell(const mr8::Dataset&, const a64::FamilyKeys&, std::uint32_t s, std::uint32_t t,
                 rg::RootSink&, std::uint64_t& build_ns);
}  // namespace ter::phase2
