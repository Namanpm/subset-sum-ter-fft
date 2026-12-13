// Phase 2. --smoke accepts only the n=72 anchor and 24 cells.
// The paper mode accepts only the exact preregistered n=108 snapshot.
#include "ter_phase2_sample.hpp"
#include "ter_bench_host.hpp"
#include "ter_microreport8_kernels.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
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
#include <string_view>
#include <thread>
#include <utility>
#if defined(_WIN32)
#include <bcrypt.h>
#endif

namespace {
namespace p = ter::phase2;
namespace host = ter::bench_host;
namespace rg = ter::root_generalization;
namespace ap = ter::arwlf_parallel;
using Witness = ap::Witness;
using Clock = std::chrono::steady_clock;
#if defined(_WIN32)
struct File {
  HANDLE handle = INVALID_HANDLE_VALUE;
  ~File() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
};
#endif
constexpr int kSampleMs = 10;
struct Measured {
  p::Result result;
  double ws_before_mib = 0, peak_ws_sampled_mib = 0, wall_ms = 0;
  int cpu_start = -1, cpu_end = -1;
};

// Formatting and working-set sampling from the Phase 1b harness.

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

struct Args {
  std::string snapshot, out, run;
  std::vector<std::uint32_t> threads{1, 8, 24};
  std::uint32_t repeats = 3;
  std::optional<std::uint64_t> shuffle;
  std::uint32_t memory_mib = 16384;
  bool witness = false, smoke = false;
};

template<class T>
T number(std::string_view s) {
  T value{};
  const auto end = s.data() + s.size();
  const auto r = std::from_chars(s.data(), end, value);
  if (r.ec != std::errc{} || r.ptr != end) throw std::invalid_argument("invalid number");
  return value;
}

Args parse(int argc, char** argv) {
  Args a;
  std::vector<std::string> seen;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    const auto eq = arg.find('=');
    const auto key = arg.substr(0, eq);
    const auto val = eq == std::string::npos ? std::string{} : arg.substr(eq + 1);
    if (std::find(seen.begin(), seen.end(), key) != seen.end()) throw std::invalid_argument("duplicate option");
    seen.push_back(key);
    if (key == "--snapshot") a.snapshot = val;
    else if (key == "--out") a.out = val;
    else if (key == "--run") a.run = val;
    else if (key == "--repeats") a.repeats = number<std::uint32_t>(val);
    else if (key == "--shuffle") a.shuffle = number<std::uint64_t>(val);
    else if (key == "--memory-limit-mib") a.memory_mib = number<std::uint32_t>(val);
    else if (key == "--sample-seed" && val == hex(p::sample_seed)) continue;
    else if (arg == "--witness") a.witness = true;
    else if (arg == "--smoke") a.smoke = true;
    else if (key == "--threads") {
      a.threads.clear();
      std::istringstream in(val);
      if (val.empty() || val.back() == ',') throw std::invalid_argument("bad threads");
      for (std::string part; std::getline(in, part, ',');) {
        const auto n = number<std::uint32_t>(part);
        if (n != 1U && n != 8U && n != 24U) throw std::invalid_argument("threads must be 1, 8 or 24");
        if (std::find(a.threads.begin(), a.threads.end(), n) != a.threads.end())
          throw std::invalid_argument("duplicate threads");
        a.threads.push_back(n);
      }
    } else throw std::invalid_argument("invalid option " + arg);
  }
  if (a.snapshot.empty() || a.out.empty() || a.run.empty() || !a.repeats || !a.memory_mib ||
      a.run.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-.") != std::string::npos ||
      std::filesystem::exists(a.out)) throw std::invalid_argument("expected snapshot, new output, run ID and positive limits");
  return a;
}

std::string snapshot_hash(const std::string& path) {
#if defined(_WIN32)
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::invalid_argument("cannot open snapshot");
  std::vector<unsigned char> chunk(1U << 20U);
  struct Cleanup {
    BCRYPT_ALG_HANDLE alg{};
    BCRYPT_HASH_HANDLE hash{};
    ~Cleanup() {
      if (hash) BCryptDestroyHash(hash);
      if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    }
  } cleanup;
  auto& handle = cleanup.hash;
  if (BCryptOpenAlgorithmProvider(&cleanup.alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0 ||
      BCryptCreateHash(cleanup.alg, &handle, nullptr, 0, nullptr, 0, 0) != 0)
    throw std::runtime_error("SHA256 unavailable");
  while (in) {
    in.read(reinterpret_cast<char*>(chunk.data()), static_cast<std::streamsize>(chunk.size()));
    if (in.gcount() && BCryptHashData(handle, chunk.data(), static_cast<ULONG>(in.gcount()), 0) != 0)
      throw std::runtime_error("SHA256 update failed");
  }
  std::array<unsigned char, 32> bytes{};
  if (!in.eof() || in.bad() || BCryptFinishHash(handle, bytes.data(), 32, 0) != 0)
    throw std::runtime_error("snapshot hash failed");
  std::ostringstream out;
  for (const auto b : bytes) out << std::hex << std::setfill('0') << std::setw(2) << static_cast<unsigned>(b);
  return out.str();
#else
  (void)path;
  throw std::runtime_error("requires Windows CPU sets and SHA256");
#endif
}

struct Input {
  const p::mr8::Dataset& data;
  const rg::RootIndex& index;
  const p::a64::FamilyKeys& keys;
  const rg::RootSink& proto;
};

p::Result reference(const Input& in, bool k2) {
  p::Result ref;
  auto sink = in.proto;
  const auto pass = [&] {
    sink.reset();
    if (k2) rg::run_k2(in.data, sink);
    else if (ter::arwlf::run_arwlf(in.data, in.index, in.keys, {}, sink, nullptr) != ter::arwlf::Status::Completed)
      throw std::runtime_error("ARWLF reference unavailable");
  };
  pass();
  ref.digest = sink.digest;
  if (ref.digest.residue) {
    ref.witnesses.reserve(static_cast<std::size_t>(ref.digest.residue));
    sink.witnesses = &ref.witnesses;
    pass();
    std::sort(ref.witnesses.begin(), ref.witnesses.end());
  }
  if (ref.digest.directory_misses || ref.digest.residual_mismatches ||
      ref.digest.residue != ref.witnesses.size() || !p::equal(ref.digest, sink.digest))
    throw std::runtime_error("reference failure");
  return ref;
}

struct Config {
  p::Backend method;
  p::Options options;
};

Measured measure(const Input& in, const Config& config, bool witness) {
  Measured m;
  sampled(m, [&] {
    m.cpu_start = host::current_cpu();
    const auto start = Clock::now();
    m.result = p::run(config.method, in.data, in.index, in.keys, in.proto, config.options, witness);
    m.wall_ms = ms_between(start, Clock::now());
    m.cpu_end = host::current_cpu();
  });
  return m;
}

std::string digest_json(const rg::OutputDigest& d) {
  return Json{}.u64("pair_hits", d.pair_hits).u64("group_emissions", d.group_emissions)
      .u64("triples", d.triples).u64("full_q", d.full_q).u64("residue", d.residue)
      .u64("structural", d.structural).str("residue_sum", hex(d.residue_sum))
      .str("pair_sum", hex(d.pair_sum)).str("group_sum", hex(d.group_sum))
      .str("triple_sum", hex(d.triple_sum)).str("triple_xor", hex(d.triple_xor))
      .str("triple_sum2", hex(d.triple_sum2)).u64("residual_mismatches", d.residual_mismatches)
      .u64("directory_misses", d.directory_misses).done();
}

void record(Json& j, const Measured& m, const Config& cfg, const bool witness,
            const p::Result& ref, const std::uint64_t expected_pairs, const std::size_t expected_cells) {
  const auto& r = m.result;
  const auto& t = r.telemetry;
  const auto& th = t.threads;
  const auto n = cfg.options.threads;
  if (m.cpu_start != 13 || m.cpu_end != 13 || t.launched != n || th.size() != n)
    throw std::runtime_error("pin or team mismatch");
  std::uint64_t busy = 0, slowest = 0, builds = 0, calls = 0, replays = 0, replay_ns = 0;
  std::uint64_t pairs = 0, rows = 0, cells = 0, steals = 0, replay_build = 0, growths = 0, ids = 0;
  for (std::size_t i = 0; i < n; ++i) {
    const auto& x = th[i];
    if (x.cpu_start != cfg.options.cpus[i] || x.cpu_end != x.cpu_start || x.cpu_requested != x.cpu_start)
      throw std::runtime_error("worker pin mismatch");
    busy += x.wall_ns;
    slowest = std::max(slowest, x.wall_ns);
    builds += x.build_ns;
    calls += x.calls;
    steals += x.steals;
    replays += x.witness_calls;
    replay_ns += x.witness_ns;
    replay_build += x.witness_build_ns;
    growths += x.witness_buffer_growths;
    pairs += x.logical_pairs;
    rows += x.rows;
    cells += x.cells;
    ids += x.witnesses;
  }
  if (!p::equal(r.digest, ref.digest) || cells != t.cells || cells != expected_cells ||
      ids != r.witnesses.size() || pairs != expected_pairs ||
      (witness ? r.witnesses != ref.witnesses : (!r.witnesses.empty() || replays || replay_ns)))
    throw std::runtime_error("exactness or accounting failure");
  const bool arwlf = cfg.method == p::Backend::Arwlf;
  const std::string name = p::label(cfg.method);
  j.str("config", name + ":" + std::to_string(n) + (n == 24 ? ":all" : ":p"))
      .str("backend", name).str("mode", witness ? "witness" : "digest")
      .str("reference", cfg.method == p::Backend::K2 ? "frozen_k2" : "frozen_arwlf")
      .str("status", "Completed").flag("exact", true)
      .str("schedule", arwlf ? ap::schedule_label(p::kArwlfSchedule) : "dynamic_batches")
      .u64("grain", arwlf ? p::kArwlfGrain : 1U).u64("steal_batches", arwlf ? p::kArwlfStealBatches : 0U)
      .u64("steal_claim_rule", arwlf ? ap::kStealClaimRule : 0U)
      .u64("threads", n).u64("launched", t.launched).str("cpus", n == 24 ? "all" : "p")
      .i64("cpu_start", m.cpu_start).i64("cpu_end", m.cpu_end)
      .num("wall_ms", m.wall_ms, 6).num("plan_ms", ms(t.plan_ns), 6)
      .num("run_ms", ms(t.run_ns), 6).num("merge_ms", ms(t.merge_ns), 6)
      .num("sum_thread_ms", ms(busy), 6).num("slowest_thread_ms", ms(slowest), 6)
      .num("mean_thread_ms", ms(busy) / n, 6)
      .u64("cells", cells).u64("units", t.units).u64("logical_pairs", pairs)
      .u64("calls", calls).u64("steals", steals).u64("witness_calls", replays)
      .u64("witness_buffer_growths", growths).num("sum_witness_build_ms", ms(replay_build), 6)
      .num("sum_witness_ms", ms(replay_ns), 6)
      .raw("sum_build_ms", cfg.method == p::Backend::Hash ? "null" : fixed(ms(builds), 6))
      .raw("rows", arwlf ? std::to_string(rows) : "null")
      .raw("predicted_rows", arwlf ? fixed(t.predicted_rows, 0) : "null")
      .raw("thread_cpu", array(th, [](const auto& x) { return std::to_string(x.cpu_requested); }))
      .raw("thread_cpu_start", array(th, [](const auto& x) { return std::to_string(x.cpu_start); }))
      .raw("thread_cpu_end", array(th, [](const auto& x) { return std::to_string(x.cpu_end); }))
      .raw("thread_wall_ms", array(th, [](const auto& x) { return fixed(ms(x.wall_ns), 6); }))
      .raw("thread_build_ms", array(th, [&](const auto& x) {
        return cfg.method == p::Backend::Hash ? std::string("null") : fixed(ms(x.build_ns), 6);
      }))
      .raw("thread_calls", array(th, [](const auto& x) { return std::to_string(x.calls); }))
      .raw("thread_steals", array(th, [](const auto& x) { return std::to_string(x.steals); }))
      .raw("thread_cells", array(th, [](const auto& x) { return std::to_string(x.cells); }))
      .raw("thread_pairs", array(th, [](const auto& x) { return std::to_string(x.logical_pairs); }))
      .raw("thread_rows", array(th, [arwlf](const auto& x) {
        return arwlf ? std::to_string(x.rows) : std::string("null");
      }))
      .num("ws_before_mib", m.ws_before_mib, 3).num("peak_ws_sampled_mib", m.peak_ws_sampled_mib, 3)
      .u64("ws_sample_ms", kSampleMs).num("process_peak_ws_mib", host::peak_working_set_mib(), 3)
      .u64("residue_exact", r.digest.residue).u64("structural", r.digest.structural).u64("triples", r.digest.triples)
      .str("residue_sum", hex(r.digest.residue_sum)).str("triple_sum", hex(r.digest.triple_sum))
      .raw("digest", digest_json(r.digest)).raw("witnesses", witness ? witness_list(r.witnesses) : "null");
}

// Exit 5: not the reference host (the convention of ter_hash_join_bench).
int campaign(const Args& a) {
  if (std::string_view(TER_PHASE2_BUILD) != "Release" || host::ac_line_status() != 1 ||
      !ter::arwlf::avx2::translation_unit_is_avx2() || !p::mr8::detect_isa().usable) {
    std::cerr << "HostNotApplicable: Release, AC and usable AVX2 required\n";
    return 5;
  }
  const auto classes = ap::cpu_classes();
  std::vector<Config> configs;
  for (const auto n : a.threads) {
    std::vector<int> cpus;
    try {
      cpus = p::pins(classes, n);  // parse admits only 1, 8 and 24
    } catch (const std::invalid_argument& e) {
      std::cerr << "HostNotApplicable: " << e.what() << '\n';
      return 5;
    }
    for (const auto backend : p::backends) configs.push_back({backend, {n, cpus}});
  }
  const int pinned = host::pin_to_p_core(host::efficiency_classes());
  if (pinned != 13) {
    std::cerr << "HostNotApplicable: main thread not pinned to CPU 13\n";
    return 5;
  }
  if (host::process_memory().working_set_mib >= a.memory_mib) return 2;

  // Pinned to paper/data/snapshot_manifest.json. Reject a renamed or changed input.
  const auto start = Clock::now();
#if defined(_WIN32)
  // Hold a read-sharing handle across the hash and frozen loader's separate opens.
  File snapshot{CreateFileA(a.snapshot.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr)};
  if (snapshot.handle == INVALID_HANDLE_VALUE) return 3;
#endif
  const auto sha = snapshot_hash(a.snapshot);
  const auto expected = a.smoke ? "fafbcf18a4af67a307089e3d38a99b77d4437aad4c2dcdc31113054fb20d0914"
                                : "63fc31e837f8d8d9b0385ad111e69c4902198e46fd9e5f4beadd41f4af3ac161";
  if (sha != expected) throw std::invalid_argument("unexpected snapshot SHA256");
  const auto work = rg::load_snapshot_workload(a.snapshot, true);
  if (work->status != rg::WorkloadStatus::Completed || !work->authority.ok ||
      work->n != (a.smoke ? 72U : 108U)) return 3;
  const auto loaded = Clock::now();
  const auto keys = p::a64::build_family_keys(*work);
  if (!keys.ok) return 3;
  const auto keyed = Clock::now();
  const auto& data = *work->data;
  rg::RootIndex index;
  rg::build_root_index(data, index);
  const auto sample = p::sample();
  p::apply_sample(index, sample);
  const std::vector<std::uint32_t> cells(sample.begin(), a.smoke ? sample.begin() + 24 : sample.end());
  if (a.smoke) {
    for (std::size_t i = cells.size(); i < sample.size(); ++i) index.selected[sample[i]] = 0;
    index.selected_count = static_cast<std::uint32_t>(cells.size());
  }
  const auto indexed = Clock::now();
  const auto stats = ap::family_stats(keys);
  const auto prepared = Clock::now();
  std::uint64_t total = 0, selected = 0, pairs = 0;
  for (std::uint32_t i = 0; i < index.selected.size(); ++i) {
    const auto s = i / 64U, t = i % 64U;
    const auto cost = data.q_family[s].size() * stats.y_leaves[(s + t) & 63U];
    total += cost;
    if (index.selected[i]) {
      selected += cost;
      pairs += data.q_family[s].size() * data.x_family[t].size();
    }
  }
  const auto used = host::process_memory().working_set_mib;
  if (used >= a.memory_mib) return 2;
  for (auto& cfg : configs) {
    cfg.options.stats = &stats;
    cfg.options.memory_limit_bytes = static_cast<std::size_t>((a.memory_mib - used) * 1048576.0);
  }
  rg::RootSink proto;
  proto.data = &data;
  proto.index = &index;
  proto.authority = &work->authority;
  const Input in{data, index, keys, proto};
  const auto ref_start = Clock::now();
  p::Result k2, full;
  Measured refs;
  sampled(refs, [&] {
    k2 = reference(in, true);
    full = reference(in, false);
  });
  if (refs.peak_ws_sampled_mib > a.memory_mib) throw std::length_error("reference memory limit");
  if (k2.witnesses != full.witnesses || k2.digest.residue_sum != full.digest.residue_sum ||
      k2.digest.structural != full.digest.structural) throw std::runtime_error("reference disagreement");
  Json base;
  const auto selection = array(cells, [](auto id) { return std::to_string(id); });
  base.str("run_id", a.run).str("root", a.smoke ? "n72_anchor" : "n108_s0x1001_a0")
      .str("root_seed", hex(work->seed)).u64("n", work->n).u64("Q", keys.full_bits).u64("W", keys.residual_bits)
      .str("snapshot_sha256", sha).str("sample_kind", a.smoke ? "smoke" : "stratified_64")
      .str("sample_seed", hex(p::sample_seed)).str("sample_rule", "splitmix64_block8_v1")
      .raw("sample_cells", selection).str("sample_id", sha + "/" + hex(p::sample_seed) + "/" + selection)
      .num("sample_mean_cost", static_cast<double>(selected) / index.selected_count, 6)
      .num("whole_mean_cost", static_cast<double>(total) / 4096.0, 6)
      .str("git_commit", TER_CONFIGURE_TIME_COMMIT).i64("git_dirty_at_configure", TER_CONFIGURE_TIME_DIRTY)
      .str("compiler", compiler()).str("build", TER_PHASE2_BUILD).str("abseil", TER_ABSL_REV)
#ifdef TER_NATIVE_OPT_ENABLED
      .flag("native_opt", true)
#else
      .flag("native_opt", false)
#endif
      .str("ips2ra", TER_IPS_REV).str("onetbb", TER_TBB_REV)
      .u64("p_processors", classes.performance.size()).u64("e_processors", classes.efficiency.size())
      .i64("main_thread_cpu", pinned).num("physical_ram_mib", physical_ram_mib(), 0)
      .u64("memory_limit_mib", a.memory_mib).num("setup_load_ms", ms_between(start, loaded), 3)
      .num("setup_keys_ms", ms_between(loaded, keyed), 3).num("setup_index_ms", ms_between(keyed, indexed), 3)
      .num("setup_stats_ms", ms_between(indexed, prepared), 3)
      .num("reference_ms", ms_between(ref_start, Clock::now()), 3)
      .num("reference_peak_ws_sampled_mib", refs.peak_ws_sampled_mib, 3)
      .str("order", a.shuffle ? "shuffled" : "given")
      .raw("order_seed", a.shuffle ? std::to_string(*a.shuffle) : "-1");

  std::mt19937_64 rng(a.shuffle.value_or(0));
  std::vector<std::size_t> order(configs.size());
  std::vector<std::array<std::vector<double>, 2>> times(configs.size());
#if defined(_WIN32)
  File out;
#endif
  for (std::uint32_t rep = 0; rep < a.repeats; ++rep) {
    std::iota(order.begin(), order.end(), std::size_t{0});
    if (a.shuffle) {
      for (auto i = order.size(); i > 1; --i) std::swap(order[i - 1], order[rng() % i]);
    }
    std::string pending;
    for (std::size_t pos = 0; pos < order.size(); ++pos) {
      const auto& cfg = configs[order[pos]];
      const auto& ref = cfg.method == p::Backend::K2 ? k2 : full;
      // A zero residue count proves equality to the empty reference multiset.
      // For positives require an independent collection pass even without --witness.
      for (const bool witness : {false, true}) {
        if (witness && !a.witness && ref.witnesses.empty()) continue;
        if (host::ac_line_status() != 1) throw std::runtime_error("AC lost");
        const auto m = measure(in, cfg, witness);
        if (host::ac_line_status() != 1 || m.peak_ws_sampled_mib > a.memory_mib)
          throw std::runtime_error("AC or memory constraint failed");
        auto row = base;
        row.u64("repeat", rep).u64("position", pos).str("utc", utc_now()).i64("ac_start", 1).i64("ac_end", 1);
        record(row, m, cfg, witness, ref, pairs, cells.size());
        if (!witness || a.witness) {
          pending += row.done() + "\n";
          times[order[pos]][witness ? 1U : 0U].push_back(m.wall_ms);
        }
      }
    }
    // Open exclusively only after the first complete repeat has passed.
#if defined(_WIN32)
    if (!rep) {
      out.handle = CreateFileA(a.out.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
      if (out.handle == INVALID_HANDLE_VALUE) throw std::runtime_error("cannot create new JSONL");
    }
    DWORD written = 0;
    if (pending.size() > std::numeric_limits<DWORD>::max() ||
        !WriteFile(out.handle, pending.data(), static_cast<DWORD>(pending.size()), &written, nullptr) ||
        written != pending.size() || !FlushFileBuffers(out.handle)) throw std::runtime_error("cannot write JSONL");
#else
    throw std::runtime_error("Windows required");
#endif
  }
  if (!a.smoke) {
    for (std::size_t i = 0; i < configs.size(); ++i) {
      for (std::size_t mode = 0; mode < 2; ++mode) {
        auto& values = times[i][mode];
        if (values.empty()) continue;
        std::sort(values.begin(), values.end());
        const auto median = std::midpoint(values[(values.size() - 1) / 2], values[values.size() / 2]);
        std::cout << "sample64 " << p::label(configs[i].method) << " T=" << configs[i].options.threads
                  << (mode ? " witness" : " digest") << " wall_ms min/median/max "
                  << values.front() << '/' << median << '/' << values.back() << '\n';
      }
    }
  }
  return 0;
}
}  // namespace

int main(int argc, char** argv) try {
  return campaign(parse(argc, argv));
} catch (const std::invalid_argument& e) {
  std::cerr << "Refused: " << e.what() << '\n';
  return 2;
} catch (const std::exception& e) {
  std::cerr << "Failed: " << e.what() << '\n';
  return 6;
}
