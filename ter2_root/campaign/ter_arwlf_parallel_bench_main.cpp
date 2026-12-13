// Parallel ARWLF benchmark (PHASE_PLANS.txt, Phase 1b): the frozen serial
// run_arwlf against the parallel driver on one authentic root, same process,
// same snapshot, same build.
//
//   ter_arwlf_parallel_bench --snapshot=PATH --out=FILE.jsonl --run=ID
//       --config=serial --config=SPEC [--config=SPEC ...] [--repeats=R] [--witness]
//       [--shuffle=SEED] [--memory-limit-mib=M] [--allow-debug]
//   SPEC = SCHEDULE:THREADS:CPUS[:GRAIN[:STEAL_BATCHES]]
//          SCHEDULE steal|static|dynamic; CPUS p (P-cores) | e (E-cores) |
//          all (P-cores, then E-cores) | none (unpinned); THREADS takes the
//          first processors of the set in preference order (favored cores
//          first; bench_host::preference_order); GRAIN 1 (default) ..
//          64; STEAL_BATCHES 8 (default).
//
// Setup (load, plant, keys, index, family statistics) is untimed and recorded.
// The root carries one planted final output (positive construction, M = 1,
// seed 0xB1A57001, on the campaign's anchor microproblem; ARWLF_WHOLE_ROOT.md).
// `serial` must be the first config: one frozen run_arwlf call over the whole
// root on one pinned P-core, the speedup denominator and the exactness
// reference.  Each repeat runs serial first, then the other configs in the
// given order or, with --shuffle=SEED, in a permutation drawn for each repeat
// from mt19937_64(SEED) (Fisher-Yates; each draw's modulo bias is at most
// k / 2^64 for k configs), so no config always follows the same one.  Serial stays first: it
// is the exactness reference and the repeat's speedup denominator.  Records
// carry the order mode, the seed and the config's position in its repeat.
//
// Modes.  "digest": no witness buffer, so the parallel driver never replays.
// "witness" (--witness, a separate record right after each digest record):
// the caller's sink collects witnesses, so the driver's replay and merge are
// inside the timed call.  The two are never mixed in one number.
//
// Timed region.  serial: sink.reset() + run_arwlf (the regime campaign's).
// Parallel: the run_arwlf_parallel call, which includes its preflight, plan,
// thread start and join, and merge; its telemetry splits plan / run / merge
// and reports every thread.  Statistics are computed once in setup and passed
// in (Options::stats).  Memory: a sampler thread reads the process working set
// every kSampleMs while a run is in flight (peak_ws_sampled_mib); the
// process-wide peak (monotone over the process) is recorded too.
//
// Every record is checked before it is written: digest == the reference
// (all 14 fields); witness mode: witnesses == the serial witness list and the
// planted output found exactly once.  Exit codes: 0 done, 2 refused, 3 load
// failure, 4 exactness failure (row written), 5 pinning failure, 6 error.

#include "ter_arwlf.hpp"
#include "ter_arwlf_campaign.hpp"
#include "ter_arwlf_parallel.hpp"
#include "ter_bench_host.hpp"
#include "ter_microreport8_kernels.hpp"
#include "ter_root_generalization_workload.hpp"
#include "ter_root_queue_kernels.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

namespace aw = ter::arwlf;
namespace ac = ter::arwlf_campaign;
namespace ap = ter::arwlf_parallel;
namespace a64 = ter::a64;
namespace rg = ter::root_generalization;
namespace mr8 = ter::microreport8;
namespace host = ter::bench_host;

using Clock = std::chrono::steady_clock;
using Witness = ap::Witness;

constexpr std::uint64_t kPlantSeed = 0xB1A57001ULL;  // ARWLF_WHOLE_ROOT.md
constexpr int kSampleMs = 10;

[[nodiscard]] double ms_between(const Clock::time_point a, const Clock::time_point b) noexcept {
  return std::chrono::duration<double, std::milli>(b - a).count();
}

[[nodiscard]] double ms(const std::uint64_t ns) noexcept { return static_cast<double>(ns) / 1e6; }

[[nodiscard]] std::string fixed(const double value, const int digits) {
  std::ostringstream out;
  out << std::fixed << std::setprecision(digits) << value;
  return out.str();
}

[[nodiscard]] std::string hex(const std::uint64_t value) {
  std::ostringstream out;
  out << "0x" << std::hex << value;
  return out.str();
}

[[nodiscard]] std::string compiler() {
#if defined(_MSC_FULL_VER)
  return "MSVC " + std::to_string(_MSC_FULL_VER);
#elif defined(__clang__)
  return std::string("Clang ") + __clang_version__;
#elif defined(__GNUC__)
  return std::string("GCC ") + __VERSION__;
#else
  return "unknown";
#endif
}

[[nodiscard]] const char* build_type() noexcept {
#if defined(NDEBUG)
  return "Release";
#else
  return "Debug";
#endif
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

[[nodiscard]] double physical_ram_mib() noexcept {
#if defined(_WIN32)
  MEMORYSTATUSEX status{};
  status.dwLength = sizeof(status);
  return GlobalMemoryStatusEx(&status) != 0 ? static_cast<double>(status.ullTotalPhys) / (1024.0 * 1024.0) : 0.0;
#else
  return 0.0;
#endif
}

// One JSON object, fields in insertion order.  Keys and string values are
// plain identifiers, paths and labels; quotes and backslashes are escaped.
class Json {
 public:
  Json& str(const std::string& key, const std::string& value) {
    std::string escaped;
    for (const char c : value) {
      if (c == '"' || c == '\\') {
        escaped.push_back('\\');
      }
      escaped.push_back(c);
    }
    return raw(key, "\"" + escaped + "\"");
  }
  Json& u64(const std::string& key, const std::uint64_t value) { return raw(key, std::to_string(value)); }
  Json& i64(const std::string& key, const std::int64_t value) { return raw(key, std::to_string(value)); }
  Json& num(const std::string& key, const double value, const int digits) { return raw(key, fixed(value, digits)); }
  Json& flag(const std::string& key, const bool value) { return raw(key, value ? "true" : "false"); }
  Json& raw(const std::string& key, const std::string& value) {
    text_ += (text_.empty() ? "{" : ",") + ("\"" + key + "\":") + value;
    return *this;
  }
  [[nodiscard]] std::string done() const { return text_ + "}"; }

 private:
  std::string text_;
};

template <typename T, typename F>
[[nodiscard]] std::string array(const std::vector<T>& items, const F& format) {
  std::string out = "[";
  for (std::size_t i = 0U; i < items.size(); ++i) {
    out += (i == 0U ? "" : ",") + format(items[i]);
  }
  return out + "]";
}

[[nodiscard]] std::string witness_list(const std::vector<Witness>& witnesses) {
  return array(witnesses, [](const Witness& w) {
    return "[" + std::to_string(w[0]) + "," + std::to_string(w[1]) + "," + std::to_string(w[2]) + "]";
  });
}

[[nodiscard]] bool same_digest(const rg::OutputDigest& a, const rg::OutputDigest& b) noexcept {
  static_assert(sizeof(rg::OutputDigest) == 14U * sizeof(std::uint64_t), "OutputDigest changed");
  return std::memcmp(&a, &b, sizeof(rg::OutputDigest)) == 0;
}

// ---------------------------------------------------------------------------
// Configs.
// ---------------------------------------------------------------------------
struct Spec {
  std::string label;
  bool serial = false;
  ap::Schedule schedule = ap::Schedule::Steal;
  std::uint32_t threads = 1;
  std::string cpus = "none";
  std::uint32_t grain = 1;
  std::uint32_t steal_batches = 8;
};

[[nodiscard]] std::optional<std::uint32_t> to_u32(const std::string& text) {
  if (text.empty() || text.size() > 9U || text.find_first_not_of("0123456789") != std::string::npos) {
    return std::nullopt;
  }
  return static_cast<std::uint32_t>(std::stoul(text));
}

[[nodiscard]] std::optional<Spec> parse_spec(const std::string& text) {
  Spec spec;
  spec.label = text;
  if (text == "serial") {
    spec.serial = true;
    return spec;
  }
  std::vector<std::string> part;
  std::stringstream in(text);
  for (std::string item; std::getline(in, item, ':');) {
    part.push_back(item);
  }
  if (part.size() < 3U || part.size() > 5U) {
    return std::nullopt;
  }
  if (part[0] == "steal") {
    spec.schedule = ap::Schedule::Steal;
  } else if (part[0] == "static") {
    spec.schedule = ap::Schedule::Static;
  } else if (part[0] == "dynamic") {
    spec.schedule = ap::Schedule::Dynamic;
  } else {
    return std::nullopt;
  }
  const auto threads = to_u32(part[1]);
  const auto grain = part.size() > 3U ? to_u32(part[3]) : std::optional<std::uint32_t>{1U};
  const auto batches = part.size() > 4U ? to_u32(part[4]) : std::optional<std::uint32_t>{8U};
  if (!threads || !grain || !batches ||
      (part[2] != "p" && part[2] != "e" && part[2] != "all" && part[2] != "none")) {
    return std::nullopt;
  }
  spec.threads = *threads;
  spec.cpus = part[2];
  spec.grain = *grain;
  spec.steal_batches = *batches;
  return spec;
}

struct Args {
  std::string snapshot;
  std::string out;
  std::string run;
  std::vector<Spec> specs;
  std::uint32_t repeats = 1;
  bool witness = false;
  std::optional<std::uint32_t> shuffle;  // seed of the per-repeat config order
  double memory_limit_mib = 16384.0;
  bool allow_debug = false;
};

[[nodiscard]] bool parse(const int argc, char** argv, Args& args) {
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    const auto value = [&](const std::string& prefix) -> std::optional<std::string> {
      return arg.rfind(prefix, 0) == 0 ? std::optional<std::string>(arg.substr(prefix.size())) : std::nullopt;
    };
    if (const auto v = value("--snapshot=")) {
      args.snapshot = *v;
    } else if (const auto o = value("--out=")) {
      args.out = *o;
    } else if (const auto r = value("--run=")) {
      args.run = *r;
    } else if (const auto c = value("--config=")) {
      const auto spec = parse_spec(*c);
      if (!spec) {
        std::cerr << "bad config: " << *c << '\n';
        return false;
      }
      args.specs.push_back(*spec);
    } else if (const auto n = value("--repeats=")) {
      const auto repeats = to_u32(*n);
      if (!repeats || *repeats == 0U) {
        return false;
      }
      args.repeats = *repeats;
    } else if (const auto s = value("--shuffle=")) {
      args.shuffle = to_u32(*s);
      if (!args.shuffle) {
        return false;
      }
    } else if (const auto m = value("--memory-limit-mib=")) {
      args.memory_limit_mib = std::stod(*m);
    } else if (arg == "--witness") {
      args.witness = true;
    } else if (arg == "--allow-debug") {
      args.allow_debug = true;
    } else {
      std::cerr << "unknown argument: " << arg << '\n';
      return false;
    }
  }
  return !args.snapshot.empty() && !args.out.empty() && !args.run.empty() &&
         args.run.find('"') == std::string::npos && !args.specs.empty() && args.specs.front().serial;
}

// ---------------------------------------------------------------------------
// One measured run.
// ---------------------------------------------------------------------------
struct Measured {
  double wall_ms = 0.0;
  double peak_ws_sampled_mib = 0.0;
  double ws_before_mib = 0.0;
  int cpu_start = -1;
  int cpu_end = -1;
  bool completed = false;
  std::string status;
  rg::OutputDigest digest;
  std::vector<Witness> witnesses;  // sorted
  ap::Telemetry parallel;
  aw::Telemetry serial;
};

// Runs `body` (which times itself) while a sampler thread tracks the working
// set; the sampler starts before and is joined after the timed region.
template <typename F>
void sampled(Measured& m, const F& body) {
  m.ws_before_mib = host::process_memory().working_set_mib;
  std::atomic<bool> done{false};
  double peak = m.ws_before_mib;
  std::thread sampler([&done, &peak] {
    while (!done.load(std::memory_order_acquire)) {
      peak = std::max(peak, host::process_memory().working_set_mib);
      std::this_thread::sleep_for(std::chrono::milliseconds(kSampleMs));
    }
  });
  try {
    body();
  } catch (...) {
    done.store(true, std::memory_order_release);
    sampler.join();
    throw;
  }
  done.store(true, std::memory_order_release);
  sampler.join();
  m.peak_ws_sampled_mib = std::max(peak, host::process_memory().working_set_mib);
}

Measured run_serial(const mr8::Dataset& data, const rg::RootIndex& index, const a64::FamilyKeys& keys,
                    const rg::RootSink& proto, const bool witness) {
  Measured m;
  rg::RootSink sink = proto;
  sink.witnesses = witness ? &m.witnesses : nullptr;
  if (witness) {
    m.witnesses.reserve(4096U);  // the frozen path appends in place; no growth expected
  }
  sampled(m, [&] {
    m.cpu_start = host::current_cpu();
    const auto start = Clock::now();
    sink.reset();
    const aw::Status status = aw::run_arwlf(data, index, keys, aw::Config{}, sink, &m.serial);
    const auto end = Clock::now();
    m.cpu_end = host::current_cpu();
    m.wall_ms = ms_between(start, end);
    m.completed = status == aw::Status::Completed;
    m.status = aw::status_label(status);
  });
  m.digest = sink.digest;
  std::sort(m.witnesses.begin(), m.witnesses.end());  // untimed; the frozen list is in emission order
  return m;
}

Measured run_parallel(const mr8::Dataset& data, const rg::RootIndex& index, const a64::FamilyKeys& keys,
                      const rg::RootSink& proto, const ap::Options& options, const bool witness) {
  Measured m;
  rg::RootSink sink = proto;
  sink.witnesses = witness ? &m.witnesses : nullptr;
  sampled(m, [&] {
    m.cpu_start = host::current_cpu();
    const auto start = Clock::now();
    sink.reset();
    const ap::Status status = ap::run_arwlf_parallel(data, index, keys, aw::Config{}, options, sink, &m.parallel);
    const auto end = Clock::now();
    m.cpu_end = host::current_cpu();
    m.wall_ms = ms_between(start, end);
    m.completed = status == ap::Status::Completed;
    m.status = ap::status_label(status);
  });
  m.digest = sink.digest;
  return m;
}

int run(const Args& args, const int pinned) {
  // --- untimed setup ---------------------------------------------------------
  auto start = Clock::now();
  auto workload = rg::load_snapshot_workload(args.snapshot, /*with_authority=*/true);
  const double load_ms = ms_between(start, Clock::now());
  std::cout << "# snapshot " << args.snapshot << " : " << rg::status_label(workload->status) << " ("
            << fixed(load_ms / 1000.0, 1) << " s)\n";
  if (workload->status != rg::WorkloadStatus::Completed || !workload->authority.ok) {
    return 3;
  }
  mr8::Dataset& data = *workload->data;
  std::uint32_t anchor = ac::kCells;
  {
    rg::RootIndex probe;
    rg::build_root_index(data, probe);
    rg::select_microproblems(probe, 1U);  // the campaign's anchor microproblem
    for (std::uint32_t cell = 0U; cell < ac::kCells; ++cell) {
      anchor = probe.selected[cell] != 0U ? cell : anchor;
    }
  }
  start = Clock::now();
  const ac::PlantedTargets planted(*workload, anchor, ac::Plant{ac::PlantKind::Positive, 1U, kPlantSeed});
  const double plant_ms = ms_between(start, Clock::now());
  const Witness expected = planted.expected().at(0);
  start = Clock::now();
  const a64::FamilyKeys keys = a64::build_family_keys(*workload);
  const double keys_ms = ms_between(start, Clock::now());
  if (!keys.ok) {
    std::cout << "# NotApplicable: full keys unavailable\n";
    return 3;
  }
  start = Clock::now();
  rg::RootIndex index;
  rg::build_root_index(data, index);  // selects all 4096 microproblems
  const double index_ms = ms_between(start, Clock::now());
  start = Clock::now();
  const ap::FamilyStats stats = ap::family_stats(keys);
  const double stats_ms = ms_between(start, Clock::now());

  rg::RootSink proto;
  proto.data = &data;
  proto.index = &index;
  proto.authority = &workload->authority;
  proto.reset();

  const ap::CpuClasses classes = ap::cpu_classes();
  std::vector<int> all = classes.performance;
  all.insert(all.end(), classes.efficiency.begin(), classes.efficiency.end());
  const auto cpus_of = [&](const Spec& spec) -> std::optional<std::vector<int>> {
    if (spec.cpus == "none") {
      return std::vector<int>{};
    }
    const std::vector<int>& set = spec.cpus == "p" ? classes.performance : spec.cpus == "e" ? classes.efficiency : all;
    if (set.size() < spec.threads) {
      return std::nullopt;
    }
    return std::vector<int>(set.begin(), set.begin() + static_cast<std::ptrdiff_t>(spec.threads));
  };
  for (const Spec& spec : args.specs) {
    if (!spec.serial && !cpus_of(spec)) {
      std::cout << "# refused: " << spec.label << " asks for more processors than the set holds\n";
      return 2;
    }
  }

  const std::string root = std::filesystem::path(args.snapshot).stem().string();
  const double ram_mib = physical_ram_mib();
  std::cout << "# root " << root << " n=" << workload->n << " Q=" << keys.full_bits << " anchor cell " << anchor
            << " planted (" << expected[0] << ", " << expected[1] << ", " << expected[2] << "); "
            << classes.performance.size() << " P + " << classes.efficiency.size() << " E processors; RAM "
            << fixed(ram_mib / 1024.0, 1) << " GiB; run " << args.run << '\n';

  std::ofstream out(args.out, std::ios::app);
  if (!out) {
    throw std::runtime_error("cannot open " + args.out);
  }
  const host::Memory setup_memory = host::process_memory();
  if (setup_memory.working_set_mib > args.memory_limit_mib) {
    std::cout << "# RESOURCE_LIMIT: working set " << fixed(setup_memory.working_set_mib, 1) << " MiB after setup\n";
    return 2;
  }

  // --- measured runs -----------------------------------------------------------
  std::optional<rg::OutputDigest> reference;
  std::optional<std::vector<Witness>> reference_witnesses;
  std::mt19937_64 order_rng(args.shuffle.value_or(0U));
  std::vector<std::size_t> order(args.specs.size());
  for (std::uint32_t repeat = 0U; repeat < args.repeats; ++repeat) {
    double serial_ms[2] = {0.0, 0.0};  // digest, witness: this repeat's denominator
    // Position 0 is serial (parse() checks); --shuffle permutes positions 1..k-1.
    std::iota(order.begin(), order.end(), std::size_t{0});
    if (args.shuffle) {
      for (std::size_t i = order.size() - 1U; i > 1U; --i) {
        const std::size_t j = 1U + static_cast<std::size_t>(order_rng() % i);  // uniform in [1, i]
        std::swap(order[i], order[j]);
      }
    }
    std::cout << "# r" << repeat << " order:";
    for (const std::size_t k : order) {
      std::cout << ' ' << args.specs[k].label;
    }
    std::cout << '\n';
    for (std::size_t position = 0U; position < order.size(); ++position) {
      const Spec& spec = args.specs[order[position]];
      for (const bool witness : {false, true}) {
        if (witness && !args.witness) {
          continue;
        }
        const int ac_start = host::ac_line_status();
        if (ac_start == 0) {
          std::cout << "# refused: on battery\n";
          return 2;
        }
        ap::Options options;
        if (!spec.serial) {
          options.threads = spec.threads;
          options.schedule = spec.schedule;
          options.grain = spec.grain;
          options.steal_batches = spec.steal_batches;
          options.cpus = *cpus_of(spec);
          options.stats = &stats;
        }
        const Measured m = spec.serial ? run_serial(data, index, keys, proto, witness)
                                       : run_parallel(data, index, keys, proto, options, witness);
        const int ac_end = host::ac_line_status();
        const host::Memory memory = host::process_memory();
        const std::size_t mode = witness ? 1U : 0U;

        // Exactness against the frozen serial reference.
        bool exact = m.completed;
        if (!reference) {
          reference = m.digest;  // the first record is serial digest mode (parse() checks)
        }
        exact = exact && same_digest(m.digest, *reference) && m.digest.directory_misses == 0U &&
                m.digest.residual_mismatches == 0U;
        bool planted_ok = true;
        if (witness) {
          std::vector<Witness> found;
          for (const Witness& w : m.witnesses) {
            if (w[2] >= planted.first_planted()) {
              found.push_back(w);
            }
          }
          planted_ok = found == std::vector<Witness>{expected} && m.witnesses.size() == m.digest.residue;
          if (!reference_witnesses) {
            reference_witnesses = m.witnesses;  // serial witness mode
          }
          exact = exact && planted_ok && m.witnesses == *reference_witnesses;
        }
        if (spec.serial) {
          serial_ms[mode] = m.wall_ms;
        }

        Json j;
        j.str("run_id", args.run)
            .str("config", spec.label)
            .str("mode", witness ? "witness" : "digest")
            .u64("repeat", repeat)
            .str("status", m.status)
            .flag("exact", exact)
            .str("root", root)
            .u64("n", workload->n)
            .str("root_seed", hex(workload->seed))
            .u64("Q", keys.full_bits)
            .u64("W", keys.residual_bits)
            .str("git_commit", TER_CONFIGURE_TIME_COMMIT)
            .i64("git_dirty_at_configure", TER_CONFIGURE_TIME_DIRTY)
            .str("compiler", compiler())
            .str("build", build_type())
            .str("utc", utc_now())
            .u64("anchor_cell", anchor)
            .str("plant_seed", hex(kPlantSeed))
            .num("setup_load_ms", load_ms, 1)
            .num("setup_plant_ms", plant_ms, 1)
            .num("setup_keys_ms", keys_ms, 1)
            .num("setup_index_ms", index_ms, 1)
            .num("setup_stats_ms", stats_ms, 1)
            .u64("p_processors", classes.performance.size())
            .u64("e_processors", classes.efficiency.size())
            .num("physical_ram_mib", ram_mib, 0)
            .str("schedule", spec.serial ? "frozen_serial" : ap::schedule_label(spec.schedule))
            .u64("threads", spec.serial ? 1U : spec.threads)
            .str("cpus", spec.serial ? "p1" : spec.cpus)
            .u64("grain", spec.serial ? 0U : spec.grain)
            .u64("steal_batches", spec.serial ? 0U : spec.steal_batches)
            .u64("steal_claim_rule", spec.serial ? 0U : ap::kStealClaimRule)
            .str("order", args.shuffle ? "shuffled" : "given")
            .i64("order_seed", args.shuffle ? static_cast<std::int64_t>(*args.shuffle) : -1)
            .u64("position", position)
            .i64("main_thread_cpu", pinned)
            .i64("cpu_start", m.cpu_start)
            .i64("cpu_end", m.cpu_end)
            .i64("ac_start", ac_start)
            .i64("ac_end", ac_end)
            .num("wall_ms", m.wall_ms, 3)
            .num("serial_ms", serial_ms[mode], 3)
            .num("speedup", serial_ms[mode] > 0.0 && m.wall_ms > 0.0 ? serial_ms[mode] / m.wall_ms : 0.0, 3)
            .u64("residue_exact", m.digest.residue)
            .u64("structural", m.digest.structural)
            .u64("triples", m.digest.triples)
            .str("residue_sum", hex(m.digest.residue_sum))
            .str("triple_sum", hex(m.digest.triple_sum))
            .flag("planted_ok", planted_ok)
            .raw("witnesses", witness ? witness_list(m.witnesses) : "null")
            .num("ws_before_mib", m.ws_before_mib, 1)
            .num("peak_ws_sampled_mib", m.peak_ws_sampled_mib, 1)
            .u64("ws_sample_ms", static_cast<std::uint64_t>(kSampleMs))
            .num("process_peak_ws_mib", memory.peak_working_set_mib, 1);
        if (spec.serial) {
          const aw::Telemetry& t = m.serial;
          j.u64("rows", t.rows)
              .u64("main_rows", t.main_rows)
              .u64("filter_survivors", t.filter_survivors)
              .num("build_ms", ms(t.build_ns), 3)
              .u64("index_bytes", t.index_bytes);
        } else {
          const ap::Telemetry& t = m.parallel;
          std::uint64_t rows = 0U;
          std::uint64_t main_rows = 0U;
          std::uint64_t calls = 0U;
          std::uint64_t steals = 0U;
          std::uint64_t builds = 0U;
          std::uint64_t y_builds = 0U;
          std::uint64_t build_ns = 0U;
          std::uint64_t busy_ns = 0U;
          std::uint64_t slowest_ns = 0U;
          std::uint64_t index_bytes_sum = 0U;
          std::uint64_t index_bytes_max = 0U;
          std::uint64_t witness_calls = 0U;
          std::uint64_t witness_pieces = 0U;
          std::uint64_t witness_ns = 0U;
          for (const ap::ThreadTelemetry& th : t.threads) {
            rows += th.rows;
            main_rows += th.main_rows;
            calls += th.calls;
            steals += th.steals;
            builds += th.family_builds;
            y_builds += th.y_builds;
            build_ns += th.build_ns;
            busy_ns += th.wall_ns;
            slowest_ns = std::max(slowest_ns, th.wall_ns);
            index_bytes_sum += th.index_bytes_sum;
            index_bytes_max = std::max(index_bytes_max, th.index_bytes_max);
            witness_calls += th.witness_calls;
            witness_pieces += th.witness_pieces;
            witness_ns += th.witness_ns;
          }
          const std::vector<ap::ThreadTelemetry>& th = t.threads;
          j.u64("launched", t.launched)
              .u64("units", t.units)
              .u64("cells", t.cells)
              .num("plan_ms", ms(t.plan_ns), 3)
              .num("run_ms", ms(t.run_ns), 3)
              .num("merge_ms", ms(t.merge_ns), 3)
              .num("slowest_thread_ms", ms(slowest_ns), 3)
              .num("mean_thread_ms", t.launched != 0U ? ms(busy_ns) / t.launched : 0.0, 3)
              .num("sum_build_ms", ms(build_ns), 3)
              .num("sum_thread_ms", ms(busy_ns), 3)
              .u64("rows", rows)
              .u64("main_rows", main_rows)
              .num("predicted_rows", t.predicted_rows, 0)
              .u64("calls", calls)
              .u64("steals", steals)
              .u64("family_builds", builds)
              .u64("y_builds", y_builds)
              .u64("index_bytes_sum", index_bytes_sum)
              .u64("index_bytes_max", index_bytes_max)
              .u64("witness_calls", witness_calls)
              .u64("witness_pieces", witness_pieces)
              .num("sum_witness_ms", ms(witness_ns), 3)
              .raw("thread_cpu", array(th, [](const ap::ThreadTelemetry& x) { return std::to_string(x.cpu_requested); }))
              .raw("thread_cpu_end", array(th, [](const ap::ThreadTelemetry& x) { return std::to_string(x.cpu_end); }))
              .raw("thread_wall_ms", array(th, [](const ap::ThreadTelemetry& x) { return fixed(ms(x.wall_ns), 3); }))
              .raw("thread_build_ms", array(th, [](const ap::ThreadTelemetry& x) { return fixed(ms(x.build_ns), 3); }))
              .raw("thread_calls", array(th, [](const ap::ThreadTelemetry& x) { return std::to_string(x.calls); }))
              .raw("thread_steals", array(th, [](const ap::ThreadTelemetry& x) { return std::to_string(x.steals); }))
              .raw("thread_rows", array(th, [](const ap::ThreadTelemetry& x) { return std::to_string(x.rows); }));
        }
        out << j.done() << '\n';
        out.flush();
        if (!out) {
          throw std::runtime_error("cannot append to " + args.out);
        }
        std::cout << "# r" << repeat << " " << spec.label << " " << (witness ? "witness" : "digest") << ": "
                  << fixed(m.wall_ms / 1000.0, 3) << " s"
                  << (serial_ms[mode] > 0.0 && !spec.serial ? "  x" + fixed(serial_ms[mode] / m.wall_ms, 2) : "")
                  << ", peak WS " << fixed(m.peak_ws_sampled_mib, 0) << " MiB" << (exact ? "" : "  EXACTNESS FAILURE")
                  << '\n';
        if (!exact) {
          return 4;
        }
      }
    }
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  Args args;
  bool parsed = false;
  try {
    parsed = parse(argc, argv, args);
  } catch (const std::exception&) {  // a malformed number
    parsed = false;
  }
  if (!parsed) {
    std::cerr << "usage: ter_arwlf_parallel_bench --snapshot=PATH --out=FILE.jsonl --run=ID --config=serial "
                 "--config=SCHEDULE:THREADS:CPUS[:GRAIN[:STEAL_BATCHES]] ... [--repeats=R] [--witness] "
                 "[--shuffle=SEED] [--memory-limit-mib=M] [--allow-debug]\n";
    return 2;
  }
  if (std::string(build_type()) != "Release" && !args.allow_debug) {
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
  // Opts the process out of power throttling and pins the main thread (which
  // runs the serial reference) to one P-core; parallel workers pin themselves.
  const int pinned = host::pin_to_p_core(host::efficiency_classes());
  if (pinned < 0) {
    std::cout << "# refused: P-core pinning failed\n";
    return 5;
  }
  try {
    return run(args, pinned);
  } catch (const std::exception& error) {
    std::cout << "# error: " << error.what() << '\n';
    return 6;
  }
}
