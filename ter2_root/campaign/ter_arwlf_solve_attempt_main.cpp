// One Full TER attempt's root stage on a frozen root backend, verified
// (ARWLF_FULL_SOLVE.md).  Appends one JSON line per run to --out.
//
//   ter_arwlf_solve_attempt --snapshot=PATH --out=FILE.jsonl
//                           [--backend=dispatch|arwlf|k2_wide|k2] [--pin=p-core|none] [--allow-debug]
//   ter_arwlf_solve_attempt --snapshot=PATH --out=FILE.jsonl --backend=arwlf_parallel --threads=N
//                           [--pin=p-core|none] [--allow-debug]
//
// arwlf_parallel (Phase 4a) runs the root with the parallel ARWLF driver on N
// workers, with the Phase 3 schedule: Steal, grain 1, steal_batches 8.  With
// --pin=p-core worker i is pinned to the i-th processor of the P-then-E order
// (cpu_classes: favored P-cores first, then E-cores), the Phase 2/3 order;
// with --pin=none no worker is pinned.  --threads is required with
// arwlf_parallel and refused otherwise.  Every record carries the root pass's
// 14-field digest; arwlf_parallel records also carry the driver's status, the
// schedule, the requested processors, per-thread placement and "placed"
// (every started worker began and ended on its requested processor).
//
// Exit codes: 0 the outcome was recorded (Found, NoWitnessThisAttempt,
// NotApplicable or ResourceLimit), 2 refused, 3 invalid snapshot, 4 invariant
// violation (recorded), 5 pinning failure (a worker pin failure is recorded
// first), 6 error.

#include "ter_arwlf.hpp"
#include "ter_arwlf_parallel.hpp"
#include "ter_arwlf_solve.hpp"
#include "ter_bench_host.hpp"
#include "ter_microreport8_kernels.hpp"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

namespace ap = ter::arwlf_parallel;
namespace as = ter::arwlf_solve;
namespace aw = ter::arwlf;
namespace rg = ter::root_generalization;
namespace mr8 = ter::microreport8;
namespace wr = ter::arwlf_whole_root;
namespace host = ter::bench_host;

[[nodiscard]] const char* status_name(const ter::Status status) noexcept {
  switch (status) {
    case ter::Status::Completed: return "Completed";
    case ter::Status::Found: return "Found";
    case ter::Status::NoWitnessThisAttempt: return "NoWitnessThisAttempt";
    case ter::Status::AttemptLimitReached: return "AttemptLimitReached";
    case ter::Status::InvalidConfiguration: return "InvalidConfiguration";
    case ter::Status::InvalidShape: return "InvalidShape";
    case ter::Status::GenerationIncomplete: return "GenerationIncomplete";
    case ter::Status::ResourceLimit: return "ResourceLimit";
    case ter::Status::Cancelled: return "Cancelled";
    case ter::Status::InvariantViolation: return "InvariantViolation";
    case ter::Status::NotApplicable: return "NotApplicable";
    case ter::Status::UnsupportedWidth: return "UnsupportedWidth";
  }
  return "Unknown";
}

[[nodiscard]] const char* build_type() noexcept {
#if defined(NDEBUG)
  return "Release";
#else
  return "Debug";
#endif
}

[[nodiscard]] std::string fixed(const double value, const int digits) {
  std::ostringstream out;
  out << std::fixed << std::setprecision(digits) << value;
  return out.str();
}

[[nodiscard]] std::string json_quoted(const std::string& value) {
  std::string out;
  out.reserve(value.size() + 2U);
  out.push_back('"');
  for (const char c : value) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
    }
    out.push_back(static_cast<unsigned char>(c) < 0x20U ? ' ' : c);
  }
  out.push_back('"');
  return out;
}

[[nodiscard]] std::string utc_now() {
  const std::time_t now = std::time(nullptr);
  std::tm tm{};
#if defined(_WIN32)
  gmtime_s(&tm, &now);
#else
  gmtime_r(&now, &tm);
#endif
  std::ostringstream out;
  out << std::put_time(&tm, "%Y-%m-%dT%H:%M:%SZ");
  return out.str();
}

// A verified parent is binary: one character per coordinate.
[[nodiscard]] std::string digits(const ter::ReferenceTernaryVector& parent) {
  std::string out;
  out.reserve(parent.size());
  for (const std::int8_t d : parent) {
    out.push_back(d > 0 ? '1' : d < 0 ? '-' : '0');
  }
  return out;
}

[[nodiscard]] std::string hex(const std::uint64_t value) {
  std::ostringstream out;
  out << "\"0x" << std::hex << value << '"';
  return out.str();
}

[[nodiscard]] std::string digest_json(const rg::OutputDigest& d) {
  static_assert(sizeof(rg::OutputDigest) == 14U * sizeof(std::uint64_t), "OutputDigest changed");
  std::ostringstream out;
  out << "{\"pair_hits\":" << d.pair_hits << ",\"group_emissions\":" << d.group_emissions << ",\"triples\":" << d.triples
      << ",\"full_q\":" << d.full_q << ",\"residue\":" << d.residue << ",\"structural\":" << d.structural
      << ",\"residue_sum\":" << hex(d.residue_sum) << ",\"pair_sum\":" << hex(d.pair_sum)
      << ",\"group_sum\":" << hex(d.group_sum) << ",\"triple_sum\":" << hex(d.triple_sum)
      << ",\"triple_xor\":" << hex(d.triple_xor) << ",\"triple_sum2\":" << hex(d.triple_sum2)
      << ",\"residual_mismatches\":" << d.residual_mismatches << ",\"directory_misses\":" << d.directory_misses << '}';
  return out.str();
}

// The arwlf_parallel fields, each preceded by a comma.  Per-thread arrays hold
// the started workers only.
[[nodiscard]] std::string parallel_json(const ap::Options& options, const as::ParallelRecord& record) {
  const ap::Telemetry& t = record.telemetry;
  const auto ms = [](const std::uint64_t ns) { return fixed(static_cast<double>(ns) / 1e6, 3); };
  std::uint64_t steals = 0U;
  std::uint64_t witness_calls = 0U;
  std::string cpu_start = "[";
  std::string cpu_end = "[";
  std::string cells = "[";
  std::string wall = "[";
  bool placed = !options.cpus.empty() && record.status == ap::Status::Completed && t.launched > 0U;
  for (std::uint32_t i = 0U; i < t.launched; ++i) {
    const ap::ThreadTelemetry& th = t.threads[i];
    const char* const sep = i == 0U ? "" : ",";
    cpu_start += sep;
    cpu_start += std::to_string(th.cpu_start);
    cpu_end += sep;
    cpu_end += std::to_string(th.cpu_end);
    cells += sep;
    cells += std::to_string(th.cells);
    wall += sep;
    wall += ms(th.wall_ns);
    steals += th.steals;
    witness_calls += th.witness_calls;
    placed = placed && th.cpu_start == th.cpu_requested && th.cpu_end == th.cpu_requested;
  }
  std::string cpus = "[";
  for (std::size_t i = 0U; i < options.cpus.size(); ++i) {
    if (i != 0U) {
      cpus.push_back(',');
    }
    cpus += std::to_string(options.cpus[i]);
  }
  std::ostringstream out;
  out << ",\"parallel_status\":" << json_quoted(ap::status_label(record.status)) << ",\"threads\":" << options.threads
      << ",\"schedule\":" << json_quoted(ap::schedule_label(options.schedule)) << ",\"grain\":" << options.grain
      << ",\"steal_batches\":" << options.steal_batches << ",\"steal_claim_rule\":" << ap::kStealClaimRule
      << ",\"cpus\":" << cpus << "],\"launched\":" << t.launched << ",\"units\":" << t.units
      << ",\"plan_ms\":" << ms(t.plan_ns) << ",\"run_ms\":" << ms(t.run_ns) << ",\"merge_ms\":" << ms(t.merge_ns)
      << ",\"steals\":" << steals << ",\"witness_calls\":" << witness_calls << ",\"thread_cpu_start\":" << cpu_start
      << "],\"thread_cpu_end\":" << cpu_end << "],\"thread_cells\":" << cells << "],\"thread_wall_ms\":" << wall
      << "],\"placed\":" << (placed ? "true" : "false");
  return out.str();
}

}  // namespace

int main(int argc, char** argv) {
  std::string snapshot;
  std::string out_path;
  std::string backend_text = "dispatch";
  std::string pin = "p-core";
  std::optional<std::string_view> threads_text;
  bool allow_debug = false;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    const auto take = [&](const std::string_view prefix, std::string& value) {
      if (arg.rfind(prefix, 0) != 0) {
        return false;
      }
      value = std::string(arg.substr(prefix.size()));
      return true;
    };
    if (take("--snapshot=", snapshot) || take("--out=", out_path) || take("--backend=", backend_text) ||
        take("--pin=", pin)) {
      continue;
    }
    constexpr std::string_view prefix = "--threads=";
    if (arg.starts_with(prefix)) {
      if (threads_text) {
        std::cerr << "duplicate --threads\n";
        return 2;
      }
      threads_text = arg.substr(prefix.size());
      continue;
    }
    if (arg == "--allow-debug") {
      allow_debug = true;
      continue;
    }
    std::cerr << "unknown argument: " << arg << '\n';
    return 2;
  }
  const bool parallel = backend_text == "arwlf_parallel";
  const auto backend = parallel ? std::optional<wr::Backend>{} : wr::parse_backend(backend_text);
  std::uint32_t threads = 0U;
  if (threads_text) {
    const char* const end = threads_text->data() + threads_text->size();
    const auto [ptr, ec] = std::from_chars(threads_text->data(), end, threads);
    if (ec != std::errc{} || ptr != end) {
      threads = 0U;
    }
  }
  const bool threads_ok = parallel ? threads >= 1U && threads <= ap::kMaxThreads : !threads_text;
  if (snapshot.empty() || out_path.empty() || (!parallel && !backend) || !threads_ok ||
      (pin != "p-core" && pin != "none")) {
    std::cerr << "usage: ter_arwlf_solve_attempt --snapshot=PATH --out=FILE.jsonl "
                 "[--backend=dispatch|arwlf|k2_wide|k2 | --backend=arwlf_parallel --threads=1.."
              << ap::kMaxThreads << "] [--pin=p-core|none] [--allow-debug]\n";
    return 2;
  }
  std::error_code ec;
  if (snapshot == out_path || std::filesystem::equivalent(snapshot, out_path, ec)) {
    std::cerr << "--out must not refer to the snapshot\n";
    return 2;
  }
  if (std::string_view(build_type()) != "Release" && !allow_debug) {
    std::cout << "# refused: not a Release build (timings would be meaningless)\n";
    return 2;
  }
  if (host::ac_line_status() == 0) {
    std::cout << "# refused: on battery\n";
    return 2;
  }
  if (!aw::avx2::translation_unit_is_avx2() || !mr8::detect_isa().usable) {
    std::cout << "# refused: the AVX2 ARWLF path is unavailable on this build or CPU\n";
    return 2;
  }
  // The Phase 3 schedule; workers take the first `threads` processors of the
  // P-then-E order.
  ap::Options options;
  if (parallel) {
    options.threads = threads;
    options.schedule = ap::Schedule::Steal;
    options.grain = 1U;
    options.steal_batches = 8U;
    if (pin == "p-core") {
      auto order = host::preference_order(host::efficiency_classes(), host::scheduling_classes());
      if (order.size() < threads) {
        std::cout << "# refused: " << threads << " workers but " << order.size() << " classified processors\n";
        return 2;
      }
      order.resize(threads);
      options.cpus.swap(order);
    }
  }
  int pinned = -1;
  if (pin == "p-core") {
    pinned = host::pin_to_p_core(host::efficiency_classes());
    if (pinned < 0) {
      std::cout << "# refused: P-core pinning failed\n";
      return 5;
    }
  }
  try {
    // An inaccessible destination must not cost an entire timed attempt.
    std::ofstream out(out_path, std::ios::app);
    if (!out) {
      std::cout << "# error: cannot append to " << out_path << '\n';
      return 6;
    }
    const int cpu_start = host::current_cpu();
    as::ParallelRecord record;
    const as::AttemptOutcome o =
        parallel ? as::solve_attempt_parallel(snapshot, options, record) : as::solve_attempt(snapshot, *backend);
    const int cpu_end = host::current_cpu();
    const host::Memory memory = host::process_memory();
    std::ostringstream line;
    line << "{\"snapshot\":" << json_quoted(snapshot) << ",\"status\":" << json_quoted(status_name(o.status))
         << ",\"message\":" << json_quoted(o.message) << ",\"n\":" << o.n << ",\"seed\":" << o.seed
         << ",\"attempt\":" << o.attempt << ",\"attempt_seed\":" << o.attempt_seed
         << ",\"backend\":" << json_quoted(o.backend) << ",\"dispatch_ran\":" << json_quoted(o.dispatch_ran)
         << ",\"load_ms\":" << fixed(o.load_ms, 1) << ",\"keys_ms\":" << fixed(o.keys_ms, 1)
         << ",\"root_ms\":" << fixed(o.root_ms, 1) << ",\"rebuild_ms\":" << fixed(o.rebuild_ms, 1)
         << ",\"verify_ms\":" << fixed(o.verify_ms, 3) << ",\"residue_exact\":" << o.digest.residue
         << ",\"structural_triples\":" << o.structural_triples << ",\"unique_parents\":" << o.parents.size()
         << ",\"planted_found\":" << (o.planted_found ? "true" : "false") << ",\"parents\":[";
    for (std::size_t i = 0U; i < o.parents.size(); ++i) {
      line << (i == 0U ? "" : ",") << '"' << digits(o.parents[i]) << '"';
    }
    line << "],\"pin\":" << json_quoted(pin) << ",\"pinned_cpu\":" << pinned << ",\"cpu_start\":" << cpu_start
         << ",\"cpu_end\":" << cpu_end << ",\"working_set_mib\":" << fixed(memory.working_set_mib, 1)
         << ",\"peak_working_set_mib\":" << fixed(memory.peak_working_set_mib, 1)
         << ",\"build\":" << json_quoted(build_type()) << ",\"git_commit\":" << json_quoted(TER_CONFIGURE_TIME_COMMIT)
         << ",\"git_dirty_at_configure\":" << TER_CONFIGURE_TIME_DIRTY << ",\"utc\":" << json_quoted(utc_now())
         << ",\"digest\":" << digest_json(o.digest) << (parallel ? parallel_json(options, record) : std::string{}) << "}";
    out << line.view() << '\n';
    out.close();
    if (!out) {
      std::cout << "# error: cannot append to " << out_path << '\n';
      return 6;
    }
    std::cout << "# n=" << o.n << " seed=0x" << std::hex << o.seed << std::dec << " attempt=" << o.attempt
              << " backend=" << o.backend << (parallel ? " threads=" + std::to_string(threads) : std::string{})
              << (o.dispatch_ran.empty() ? "" : " (ran " + o.dispatch_ran + ")")
              << " : " << status_name(o.status) << ", root " << fixed(o.root_ms / 1000.0, 2) << " s, "
              << o.structural_triples << " accepted triples, " << o.parents.size() << " verified parents"
              << (o.planted_found ? " (includes the planted solution)" : "")
              << (o.message.empty() ? "" : " -- " + o.message) << std::endl;
    if (parallel && record.status == ap::Status::PinFailed) {
      return 5;
    }
    if (o.status == ter::Status::InvariantViolation) {
      return 4;
    }
    if (o.status == ter::Status::InvalidConfiguration) {
      return 3;
    }
    return 0;
  } catch (const std::exception& error) {
    std::cout << "# error: " << error.what() << '\n';
    return 6;
  }
}
