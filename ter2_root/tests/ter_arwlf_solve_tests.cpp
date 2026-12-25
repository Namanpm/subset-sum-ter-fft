// Differential tests of the frozen-backend root stage against the classic
// solver (ARWLF_FULL_SOLVE.md).
//
// Usage: ter_arwlf_solve_tests <scratch directory for temporary snapshots>
//
// Authority: solve_full_ter (design B root) and report_full_ter_root on the
// classic capture of the same attempt.  For every (seed, attempt) scanned at
// n = 72, with DISPATCH and with ARWLF forced:
//   - the outcome agrees (Found <=> Found, NoWitnessThisAttempt <=> same);
//   - the accepted root triples (before dedup) equal the classic report's
//     valid_root_count;
//   - a classic witness is among the verified parents;
//   - with no accepted triple the raw snapshot is not reloaded (rebuild_ms 0).
// A pinned attempt the classic solver Finds (seed 0x7201, attempt 21) keeps the
// positive path exercised.  n = 36 (root Q = 24) must be NotApplicable; a missing or damaged
// snapshot must fail closed.
//
// Phase 4a: solve_attempt_parallel (the parallel ARWLF driver as the root pass)
// on every one of those attempts at 1, 8 and 24 unpinned workers must equal
// forced serial ARWLF exactly: status, message, accepted triples, verified
// parents and all 14 digest fields.  One attempt also runs with 8 workers
// pinned in the P-then-E order (when the host classifies 8 processors) and
// must report every worker on its processor.  Rejected options, n = 36 and a
// missing snapshot must fail closed with the driver's status recorded.

#include "ter_arwlf_solve.hpp"
#include "ter_root_generalization_workload.hpp"
#include "ter_root_snapshot.hpp"

#include "ter/full_ter.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

namespace ap = ter::arwlf_parallel;
namespace as = ter::arwlf_solve;
namespace rg = ter::root_generalization;
namespace rs = ter::root_snapshot;
namespace wr = ter::arwlf_whole_root;

std::uint64_t g_checks = 0U;
std::uint64_t g_failures = 0U;

void check(const bool condition, const std::string& what) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    if (g_failures <= 40U) {
      std::cerr << "FAIL: " << what << '\n';
    }
  }
}

constexpr std::uint64_t kBufferBytes = 4ULL * 1048576ULL;

// Streams attempt `attempt` of (n, seed) to `path`; false if no file was written.
bool capture(const std::uint32_t n, const std::uint64_t seed, const std::uint32_t attempt, const std::string& path) {
  const ter::Instance instance = rg::authentic_instance(n, seed);
  ter::FullTerConfig config = rg::authentic_config(seed);
  config.attempt_limit = attempt + 1U;  // the stream admits attempt k only inside a budget > k
  const rs::CaptureOutcome outcome = rs::capture_to_file(instance, config, attempt, path, kBufferBytes, "test");
  return outcome.written && outcome.stream.status == ter::Status::Completed;
}

std::string label(const std::uint64_t seed, const std::uint32_t attempt) {
  return "seed " + std::to_string(seed) + " attempt " + std::to_string(attempt);
}

bool same_digest(const rg::OutputDigest& a, const rg::OutputDigest& b) {
  static_assert(sizeof(rg::OutputDigest) == 14U * sizeof(std::uint64_t), "OutputDigest changed");
  return std::memcmp(&a, &b, sizeof(rg::OutputDigest)) == 0;
}

ap::Options parallel_options(const std::uint32_t threads) {
  ap::Options options;
  options.threads = threads;
  options.schedule = ap::Schedule::Steal;
  options.grain = 1U;
  options.steal_batches = 8U;
  return options;
}

// The parallel outcome must equal the serial ARWLF outcome in every reported field
// except timings and the backend label.
void check_same_outcome(const as::AttemptOutcome& p, const as::AttemptOutcome& s, const std::string& what) {
  check(p.status == s.status && p.message == s.message, "parallel status and message equal serial ARWLF: " + what);
  check(p.n == s.n && p.seed == s.seed && p.attempt == s.attempt && p.attempt_seed == s.attempt_seed,
        "parallel attempt identity equals serial ARWLF: " + what);
  check(same_digest(p.digest, s.digest), "parallel 14-field digest equals serial ARWLF: " + what);
  check(p.structural_triples == s.structural_triples && p.parents == s.parents && p.planted_found == s.planted_found,
        "parallel accepted triples and verified parents equal serial ARWLF: " + what);
  check(p.backend == "arwlf_parallel", "parallel backend label: " + what);
}

// Workers 0..threads-1 pinned to the first processors of the P-then-E order;
// empty if the host classifies fewer.
std::vector<int> pinned_cpus(const std::uint32_t threads) {
  const ap::CpuClasses classes = ap::cpu_classes();
  std::vector<int> order = classes.performance;
  order.insert(order.end(), classes.efficiency.begin(), classes.efficiency.end());
  if (order.size() < threads) {
    return {};
  }
  order.resize(threads);
  return order;
}

void test_n36_not_applicable(const std::filesystem::path& dir) {
  const std::string path = (dir / "solve_n36.snap").string();
  check(capture(36U, 0x3601U, 0U, path), "n=36 attempt 0 captures");
  const as::AttemptOutcome o = as::solve_attempt(path, wr::Backend::Dispatch);
  check(o.status == ter::Status::NotApplicable, "n=36 (root Q = 24 < 25) is NotApplicable, never a result");
  check(o.parents.empty(), "n=36: no parents reported");
  as::ParallelRecord record;
  const as::AttemptOutcome p = as::solve_attempt_parallel(path, parallel_options(8U), record);
  check(p.status == ter::Status::NotApplicable && p.parents.empty(), "n=36: arwlf_parallel is NotApplicable too");
  check(capture(36U, 0x3601U, 2U, path), "n=36 attempt 2 captures");
  const auto serial = as::solve_attempt(path, wr::Backend::Dispatch);
  const auto parallel = as::solve_attempt_parallel(path, parallel_options(8U), record);
  for (const auto* result : {&serial, &parallel}) {
    check(result->status == ter::Status::NotApplicable && result->attempt == 2U && result->attempt_seed == 0x3603U,
          "NotApplicable retains the validated attempt identity");
  }
  std::filesystem::remove(path);
}

void test_fail_closed(const std::filesystem::path& dir) {
  const as::AttemptOutcome missing = as::solve_attempt((dir / "does_not_exist.snap").string(), wr::Backend::Dispatch);
  check(missing.status == ter::Status::InvalidConfiguration, "a missing snapshot is InvalidConfiguration");
  as::ParallelRecord missing_record;
  missing_record.status = ap::Status::Completed;
  missing_record.telemetry.launched = 1U;
  missing_record.telemetry.threads.resize(1U);
  const as::AttemptOutcome missing_parallel =
      as::solve_attempt_parallel((dir / "does_not_exist.snap").string(), parallel_options(8U), missing_record);
  check(missing_parallel.status == ter::Status::InvalidConfiguration &&
            missing_record.status == ap::Status::InvalidConfiguration && missing_record.telemetry.launched == 0U &&
            missing_record.telemetry.threads.empty(),
        "arwlf_parallel: a missing snapshot is InvalidConfiguration and the driver never ran");

  const std::string path = (dir / "solve_damaged.snap").string();
  check(capture(72U, 0x7201U, 0U, path), "n=72 capture for the damage test");
  const auto unknown = as::solve_attempt(path, static_cast<wr::Backend>(255U));
  check(unknown.status == ter::Status::InvalidConfiguration && unknown.parents.empty() && unknown.root_ms == 0.0,
        "an unknown backend cannot yield a negative result");
  rs::Header header{};
  char original = 0;
  {
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    file.read(reinterpret_cast<char*>(&header), sizeof(header));
    check(file.good() && header.entries[0] > 0U, "damage test: header read");
    file.seekg(static_cast<std::streamoff>(header.offset[0] + 17U));  // a byte of list 0's first record
    file.read(&original, 1);
    const char byte = static_cast<char>(original ^ 0x5A);
    file.seekp(static_cast<std::streamoff>(header.offset[0] + 17U));
    file.write(&byte, 1);
    check(file.good(), "damage test: byte flipped");
  }
  const as::AttemptOutcome damaged = as::solve_attempt(path, wr::Backend::Dispatch);
  check(damaged.status == ter::Status::InvalidConfiguration && damaged.parents.empty(),
        "a snapshot whose list checksum fails is refused (InvalidConfiguration), never solved");
  as::ParallelRecord damaged_record;
  const as::AttemptOutcome damaged_parallel = as::solve_attempt_parallel(path, parallel_options(8U), damaged_record);
  check(damaged_parallel.status == ter::Status::InvalidConfiguration && damaged_parallel.parents.empty(),
        "arwlf_parallel: a damaged snapshot is refused (InvalidConfiguration), never solved");
  // A checksummed header cannot authorize a different attempt seed or a
  // list larger than the file.
  {
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    file.seekp(static_cast<std::streamoff>(header.offset[0] + 17U));
    file.write(&original, 1);
    file.close();
    check(file.good(), "restore record before header checks");
  }
  const auto reject = [&](rs::Header changed, const char* what) {
    changed.header_checksum = 0U;
    changed.header_checksum = rs::fnv1a(reinterpret_cast<const std::uint8_t*>(&changed), sizeof(changed));
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    file.write(reinterpret_cast<const char*>(&changed), sizeof(changed));
    file.close();
    check(file.good() && as::solve_attempt(path, wr::Backend::Arwlf).status == ter::Status::InvalidConfiguration, what);
  };
  ++header.attempt_seed;
  reject(header, "wrong attempt seed with valid header checksum");
  --header.attempt_seed;
  header.entries[0] = std::uint64_t{1} << 62U;
  reject(header, "overflowing list size with valid header checksum");
  std::filesystem::remove(path);
}

// One n=72 attempt, classic against the staged path with DISPATCH and forced
// ARWLF.  Returns whether the classic attempt was Found.
bool differential_attempt(const std::filesystem::path& dir, const ter::Instance& instance,
                          const std::uint64_t seed, const std::uint32_t attempt) {
  // Classic: attempt `attempt` is attempt 0 of the config seeded seed + attempt.
  ter::FullTerConfig config = rg::authentic_config(seed + attempt);
  config.attempt_limit = 1U;
  ter::FullTerRootCapture classic_capture;
  config.root_capture = &classic_capture;
  const ter::FullTerResult classic = ter::solve_full_ter(instance, config);
  check(classic_capture.status == ter::Status::Completed, "classic capture completes: " + label(seed, attempt));
  check(classic.status == ter::Status::Found || classic.status == ter::Status::AttemptLimitReached,
        "classic attempt ends Found or AttemptLimitReached: " + label(seed, attempt));
  config.root_capture = nullptr;
  const ter::FullTerRootReportResult report =
      ter::report_full_ter_root(classic_capture, config, ter::RootOutputPolicy::FullCanonicalOutput);
  check(report.status == ter::Status::Completed, "classic root report completes: " + label(seed, attempt));
  const bool classic_found = classic.status == ter::Status::Found;

  const std::string path = (dir / "solve_n72.snap").string();
  check(capture(72U, seed, attempt, path), "staged capture: " + label(seed, attempt));
  as::AttemptOutcome serial_arwlf;
  for (const wr::Backend backend : {wr::Backend::Dispatch, wr::Backend::Arwlf}) {
    const std::string what = std::string(wr::label(backend)) + ", " + label(seed, attempt);
    as::AttemptOutcome o = as::solve_attempt(path, backend);
    check(o.attempt == attempt && o.attempt_seed == seed + attempt, "attempt identity: " + what);
    check(o.structural_triples == report.valid_root_count,
          "accepted triples == classic valid_root_count (" + std::to_string(o.structural_triples) + " vs " +
              std::to_string(report.valid_root_count) + "): " + what);
    check(o.status == (classic_found ? ter::Status::Found : ter::Status::NoWitnessThisAttempt),
          "outcome agrees with the classic attempt: " + what);
    check(o.structural_triples != 0U || o.rebuild_ms == 0.0,
          "no accepted triple, so the raw snapshot is not reloaded: " + what);
    if (classic_found) {
      check(std::find(o.parents.begin(), o.parents.end(), classic.witness) != o.parents.end(),
            "the classic witness is among the verified parents: " + what);
    }
    if (backend == wr::Backend::Arwlf) {
      serial_arwlf = std::move(o);
    }
  }
  for (const std::uint32_t threads : {1U, 8U, 24U}) {
    const std::string what = "arwlf_parallel " + std::to_string(threads) + " workers, " + label(seed, attempt);
    as::ParallelRecord record;
    const as::AttemptOutcome p = as::solve_attempt_parallel(path, parallel_options(threads), record);
    check(record.status == ap::Status::Completed, "parallel driver completes: " + what);
    check_same_outcome(p, serial_arwlf, what);
  }
  std::filesystem::remove(path);
  if (classic_found) {
    std::cout << "# Found at " << label(seed, attempt) << " (" << report.valid_root_count << " accepted triples)\n";
  }
  return classic_found;
}

// Pinned workers and rejected options on one n=72 attempt.
void test_n72_parallel_pinning_and_options(const std::filesystem::path& dir) {
  const std::string path = (dir / "solve_n72_pinned.snap").string();
  check(capture(72U, 0x7201U, 0U, path), "n=72 capture for the pinning test");
  const as::AttemptOutcome serial = as::solve_attempt(path, wr::Backend::Arwlf);

  const std::vector<int> cpus = pinned_cpus(8U);
  if (cpus.empty()) {
    std::cout << "# pinned case not run: fewer than 8 classified processors\n";
  } else {
    ap::Options options = parallel_options(8U);
    options.cpus = cpus;
    as::ParallelRecord record;
    const as::AttemptOutcome p = as::solve_attempt_parallel(path, options, record);
    check(record.status == ap::Status::Completed, "pinned 8 workers: the driver completes");
    check_same_outcome(p, serial, "pinned 8 workers");
    bool placed = record.telemetry.launched == 8U;
    for (std::uint32_t i = 0U; i < record.telemetry.launched; ++i) {
      const ap::ThreadTelemetry& t = record.telemetry.threads[i];
      placed = placed && t.cpu_requested == cpus[i] && t.cpu_start == cpus[i] && t.cpu_end == cpus[i];
    }
    check(placed, "pinned 8 workers: every worker started and ended on its requested processor");
  }

  // Options the driver rejects: no work runs, nothing is reported as a result.
  for (const std::uint32_t threads : {0U, ap::kMaxThreads + 1U}) {
    as::ParallelRecord record;
    const as::AttemptOutcome p = as::solve_attempt_parallel(path, parallel_options(threads), record);
    check(p.status == ter::Status::InvalidConfiguration && record.status == ap::Status::InvalidConfiguration &&
              p.parents.empty() && p.structural_triples == 0U,
          "arwlf_parallel with " + std::to_string(threads) + " workers is InvalidConfiguration, never a result");
  }
  {
    ap::Options options = parallel_options(4U);
    options.grain = 3U;  // not a power of two
    as::ParallelRecord record;
    const as::AttemptOutcome p = as::solve_attempt_parallel(path, options, record);
    check(p.status == ter::Status::InvalidConfiguration && record.status == ap::Status::InvalidConfiguration,
          "arwlf_parallel with grain 3 is InvalidConfiguration");
  }
  std::filesystem::remove(path);
}

void test_n72_differential(const std::filesystem::path& dir) {
  const std::vector<std::uint64_t> seeds{0x7201U, 0x7203U, 0x7207U, 19797034556212562ULL};
  constexpr std::uint32_t kAttempts = 8U;
  std::uint32_t scanned = 0U;
  std::uint32_t found = 0U;
  for (const std::uint64_t seed : seeds) {
    const ter::Instance instance = rg::authentic_instance(72U, seed);
    for (std::uint32_t attempt = 0U; attempt < kAttempts; ++attempt) {
      ++scanned;
      found += differential_attempt(dir, instance, seed, attempt) ? 1U : 0U;
    }
  }
  std::cout << "# n=72 scan: " << scanned << " attempts, " << found << " Found\n";
  // The scan's attempts are mostly NoWitnessThisAttempt, so the positive path is
  // pinned: seed 0x7201's first Found attempt (21, measured with ter_full_bench
  // --mode=time-to-found) must be Found by the classic solver and by both backends.
  check(differential_attempt(dir, rg::authentic_instance(72U, 0x7201U), 0x7201U, 21U),
        "seed 0x7201 attempt 21 is Found, so the positive path is exercised");
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::cerr << "usage: ter_arwlf_solve_tests <scratch directory>\n";
    return 2;
  }
  const std::filesystem::path dir(argv[1]);
  std::filesystem::create_directories(dir);
  test_n36_not_applicable(dir);
  test_fail_closed(dir);
  test_n72_parallel_pinning_and_options(dir);
  test_n72_differential(dir);
  std::cout << "ter_arwlf_solve_tests: " << g_checks << " checks, " << g_failures << " failures\n";
  return g_failures == 0U ? 0 : 1;
}
