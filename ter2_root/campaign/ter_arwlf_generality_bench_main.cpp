// JPDC Phase 5 (PHASE_PLANS.txt): synthetic non-TER exact three-list joins.
// One regime per process (phase5::spec fixes it; --smoke selects the small
// scale the CLI test uses).  Methods: ARWLF (Phase 1 driver: Steal, grain 1,
// 8 batches), the IPS2Ra sort-merge and the Abseil hash join, each through
// the unchanged Phase 2 adapters (phase2::run), at 1, 8 P and 24 threads.
// Before any timed run the instance is checked: serial frozen ARWLF (the
// reference) against the join authority's expected digest, every reference
// witness on whole values, every planted combination present, every near
// miss absent, and an independent whole-value spot oracle on 16 Q entries.
// Each configuration then runs a digest pass and a witness pass (both always
// written: every regime has positives); each must equal the reference in all
// 14 digest fields and, in witness mode, in its sorted witness multiset.  Only
// verified complete repeats are written; --resume continues after the last.
#include "ter_phase5_workload.hpp"
#include "ter_phase2_sample.hpp"
#include "ter_bench_host.hpp"
#include "ter_microreport8_kernels.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <numeric>
#include <optional>
#include <random>
#include <semaphore>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
#if defined(_WIN32)
#include <bcrypt.h>
#endif

namespace {
namespace p = ter::phase2;
namespace ph = ter::phase5;
namespace host = ter::bench_host;
namespace rg = ter::root_generalization;
namespace ap = ter::arwlf_parallel;
namespace sr = ter::synthetic_root;
using Witness = ap::Witness;
using Clock = std::chrono::steady_clock;
#if defined(_WIN32)
struct File {
  HANDLE handle = INVALID_HANDLE_VALUE;
  File() = default;
  File(const File&) = delete;
  File& operator=(const File&) = delete;
  ~File() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
};
#endif
constexpr int kSampleMs = 10;
constexpr std::size_t kSpotQ = 16;  // Q entries the whole-value spot oracle covers
constexpr std::array kMethods{p::Backend::Arwlf, p::Backend::Ips2ra, p::Backend::Abseil};

struct Measured {
  p::Result result;
  double ws_before_mib = 0, peak_ws_sampled_mib = 0, wall_ms = 0;
  int cpu_start = -1, cpu_end = -1;
  double process_peak_ws_mib = 0;
};

// Formatting, sampling, parsing and resume follow the Phase 2 harness.

[[nodiscard]] double ms_between(const Clock::time_point a, const Clock::time_point b) noexcept {
  return std::chrono::duration<double, std::milli>(b - a).count();
}

[[nodiscard]] double ms(const std::uint64_t ns) noexcept { return static_cast<double>(ns) / 1e6; }

[[nodiscard]] std::string fixed(const double value, const int digits) {
  char text[64];
  const auto r = std::to_chars(text, text + sizeof(text), value, std::chars_format::fixed, digits);
  if (r.ec != std::errc{}) throw std::runtime_error("measurement formatting failed");
  return {text, r.ptr};
}

// Shortest round-trip form (17 significant digits, trailing zeros dropped), so
// small figures such as 2^-10 are not printed as 0.0.
[[nodiscard]] std::string real(const double value) {
  std::ostringstream out;
  out << std::setprecision(std::numeric_limits<double>::max_digits10) << value;
  return out.str();
}

[[nodiscard]] std::string hex(const std::uint64_t value) {
  char text[18] = {'0', 'x'};
  const auto r = std::to_chars(text + 2, text + sizeof(text), value, 16);
  return {text, r.ptr};  // exactly 16 available digits for uint64_t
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
// plain identifiers and labels; quotes and backslashes are escaped.
class Json {
 public:
  Json& str(std::string_view key, std::string_view value) {
    begin_field(key);
    text_ += '"';
    for (const char c : value) {
      if (c == '"' || c == '\\') text_ += '\\';
      text_ += c;
    }
    text_ += '"';
    return *this;
  }
  Json& u64(std::string_view key, std::uint64_t value) { return raw(key, std::to_string(value)); }
  Json& i64(std::string_view key, std::int64_t value) { return raw(key, std::to_string(value)); }
  Json& num(std::string_view key, double value, int digits) { return raw(key, fixed(value, digits)); }
  Json& flag(std::string_view key, bool value) { return raw(key, value ? "true" : "false"); }
  Json& raw(std::string_view key, std::string_view value) {
    begin_field(key);
    text_ += value;
    return *this;
  }
  [[nodiscard]] std::string_view fields() const { return text_; }
  [[nodiscard]] std::string done() {
    text_ += '}';
    return std::move(text_);
  }

 private:
  void begin_field(std::string_view key) {
    text_ += text_.empty() ? "{\"" : ",\"";
    text_ += key;
    text_ += "\":";
  }
  std::string text_;
};

template <typename T, typename F>
[[nodiscard]] std::string array(const std::vector<T>& items, const F& format) {
  std::string out = "[";
  for (std::size_t i = 0U; i < items.size(); ++i) {
    if (i) out += ',';
    out += format(items[i]);
  }
  out += ']';
  return out;
}

// Runs `body` (which times itself) while a sampler thread tracks the working
// set and AC power every kSampleMs; the sampler starts before and is joined
// after the timed region.  A mains drop shorter than one sample can still be
// missed; the guard log records AC independently.
template <typename F>
void sampled(Measured& m, std::uint32_t memory_mib, const F& body) {
  // Use live private commit before each pass. Retained allocator pages,
  // completed rows and the reference can all change the remaining budget.
  std::size_t room = std::size_t{memory_mib} << 20U;
#if defined(_WIN32)
  PROCESS_MEMORY_COUNTERS_EX memory{};
  if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory)))
    throw std::runtime_error("cannot query process memory");
  if (memory.PrivateUsage >= room || memory.PeakWorkingSetSize > room)
    throw std::length_error("no worker memory available");
  room -= memory.PrivateUsage;
  m.ws_before_mib = static_cast<double>(memory.WorkingSetSize) / 1048576.0;
#endif
  std::binary_semaphore done{0};
  double peak = m.ws_before_mib;
  if (host::ac_line_status() != 1) throw std::runtime_error("AC lost");
  bool samples_ok = true;
  // The endpoints are sampled by the caller. Wake immediately on completion
  // instead of charging up to one more sample period to every pass.
  std::thread sampler([&done, &peak, &samples_ok] {
    while (!done.try_acquire_for(std::chrono::milliseconds(kSampleMs))) {
      const auto ws = host::process_memory().working_set_mib;
      if (ws <= 0 || host::ac_line_status() != 1) {
        samples_ok = false;
        return;
      }
      peak = std::max(peak, ws);
    }
  });
  try {
    body(room);
  } catch (...) {
    done.release();
    sampler.join();
    throw;
  }
  done.release();
  sampler.join();
  const auto end = host::process_memory();
  m.peak_ws_sampled_mib = std::max(peak, end.working_set_mib);
  m.process_peak_ws_mib = end.peak_working_set_mib;
  if (!samples_ok || host::ac_line_status() != 1 || end.working_set_mib <= 0 ||
      m.process_peak_ws_mib < m.peak_ws_sampled_mib || m.process_peak_ws_mib > memory_mib)
    throw std::runtime_error("AC or memory constraint failed");
}

struct Args {
  std::string out, run;
  ph::Regime regime = ph::Regime::Sparse;
  bool regime_set = false;
  std::vector<std::uint32_t> threads{1, 8, 24};
  std::uint32_t repeats = 3;
  std::optional<std::uint64_t> shuffle;
  std::uint32_t memory_mib = 16384;
  bool smoke = false, resume = false;
};

template <class T>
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
    if (key == "--regime") {
      a.regime = ph::parse_regime(val);
      a.regime_set = true;
    } else if (key == "--out") a.out = val;
    else if (key == "--run") a.run = val;
    else if (key == "--repeats") a.repeats = number<std::uint32_t>(val);
    else if (key == "--shuffle") a.shuffle = number<std::uint64_t>(val);
    else if (key == "--memory-limit-mib") a.memory_mib = number<std::uint32_t>(val);
    else if (arg == "--smoke") a.smoke = true;
    else if (arg == "--resume") a.resume = true;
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
  if (!a.regime_set || a.out.empty() || a.run.empty() || !a.repeats || !a.memory_mib ||
      a.run.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-.") != std::string::npos)
    throw std::invalid_argument("expected regime, output, run ID and positive limits");
  if (a.memory_mib > (std::numeric_limits<std::size_t>::max() >> 20U))
    throw std::invalid_argument("memory limit does not fit in bytes");
  const auto parent = std::filesystem::path(a.out).parent_path();
  if (!a.resume && !parent.empty() && !std::filesystem::is_directory(parent))
    throw std::runtime_error("output directory does not exist");
  if (std::filesystem::exists(a.out) != a.resume)
    throw std::invalid_argument(a.resume ? "--resume needs the existing output" : "output exists; pass --resume to continue it");
  return a;
}

#if defined(_WIN32)
std::string file_sha256(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::invalid_argument("cannot open executable");
  std::array<unsigned char, 64U * 1024U> chunk;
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
    throw std::runtime_error("executable hash failed");
  std::ostringstream out;
  for (const auto b : bytes) out << std::hex << std::setfill('0') << std::setw(2) << static_cast<unsigned>(b);
  return out.str();
}
#endif

struct Input {
  const p::mr8::Dataset& data;
  const rg::RootIndex& index;
  const p::a64::FamilyKeys& keys;
  const rg::RootSink& proto;
};

// Serial frozen ARWLF: a counting pass, then (if it counted witnesses) a
// collecting pass into exactly reserved storage, as in the Phase 2 harness.
p::Result reference(const Input& in) {
  p::Result ref;
  auto sink = in.proto;
  const auto pass = [&] {
    sink.reset();
    if (ter::arwlf::run_arwlf(in.data, in.index, in.keys, {}, sink, nullptr) != ter::arwlf::Status::Completed)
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

// The first eight planted Q entries (known positives) and pseudo-random
// others, distinct and ascending.
std::vector<ter::EntryId> spot_ids(const ph::Instance& instance) {
  const std::size_t q = instance.root.lists[0].size();
  const std::size_t want = std::min(kSpotQ, q);
  std::vector<ter::EntryId> ids;
  ids.reserve(want);
  for (std::size_t k = 0; k < instance.planted.size() && ids.size() < want / 2U; ++k) {
    ids.push_back(instance.planted[k].first[0]);
  }
  std::uint64_t state = instance.spec.seed ^ 0x5B07ULL;
  while (ids.size() < want) {
    const auto id = static_cast<ter::EntryId>(rg::mix64(state) % q);
    if (std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(id);
    state += 0x9E3779B97F4A7C15ULL;
  }
  std::sort(ids.begin(), ids.end());
  return ids;
}

// Equal whole values are in one family and one projected group. Only
// groups larger than the best run so far can improve the maximum.
std::uint64_t max_multiplicity(const p::a64::FamilyKeys& keys, const std::size_t list,
                               const std::array<std::vector<ter::translated_tag::ResidualGroup>, rg::kFamilies>& groups) {
  std::size_t best = 0;
  std::vector<std::uint64_t> scratch;
  for (std::uint32_t f = 0; f < rg::kFamilies; ++f) {
    for (const auto& g : groups[f]) {
      if (g.count <= best) continue;
      scratch.clear();
      scratch.reserve(g.count);
      for (std::size_t i = 0; i < g.count; ++i) scratch.push_back(p::packed_key(keys, list, f, g.begin + i));
      std::sort(scratch.begin(), scratch.end());
      std::size_t run = 0;
      for (std::size_t i = 0; i < scratch.size(); ++i) {
        run = i && scratch[i - 1] == scratch[i] ? run + 1 : 1;
        best = std::max(best, run);
      }
    }
  }
  return best;
}

struct Checked {
  std::uint64_t planted = 0, spot = 0, spot_q = 0;
};

// Acceptance of the reference before any timed run.  Throws on any failure.
Checked check_reference(const ph::Instance& instance, const p::Result& ref) {
  const auto& lists = instance.root.lists;
  const auto& w = ref.witnesses;
  if (!p::equal(ref.digest, ph::expected_digest(w))) throw std::runtime_error("reference digest is not the join authority's");
  for (std::size_t i = 0; i < w.size(); ++i) {
    if (w[i][0] >= lists[0].size() || w[i][1] >= lists[1].size() || w[i][2] >= lists[2].size())
      throw std::runtime_error("reference witness out of range");
    const auto sum = sr::add(lists[0][w[i][0]], lists[1][w[i][1]], instance.root.bits);
    const auto& y = lists[2][w[i][2]];
    if (sum.lo != y.lo || sum.hi != y.hi || (i != 0 && !(w[i - 1] < w[i])))
      throw std::runtime_error("reference witness not exact on whole values, or repeated");
  }
  Checked out;
  for (const auto& pl : instance.planted) {
    for (std::uint32_t i = 0; i < pl.count[0]; ++i)
      for (std::uint32_t j = 0; j < pl.count[1]; ++j)
        for (std::uint32_t k = 0; k < pl.count[2]; ++k) {
          if (!std::binary_search(w.begin(), w.end(), Witness{pl.first[0] + i, pl.first[1] + j, pl.first[2] + k}))
            throw std::runtime_error("planted triple missing from the reference");
          ++out.planted;
        }
  }
  for (const auto& miss : instance.near_misses) {
    if (std::binary_search(w.begin(), w.end(), miss)) throw std::runtime_error("near miss reported");
  }
  const auto ids = spot_ids(instance);
  const auto truth = ph::oracle(instance.root, ids);
  auto next = truth.begin();
  for (const auto a : ids) {
    const auto first = std::lower_bound(w.begin(), w.end(), Witness{a, 0, 0});
    const auto last = std::lower_bound(first, w.end(), Witness{a + 1U, 0, 0});
    if (last - first > truth.end() - next || !std::equal(first, last, next))
      throw std::runtime_error("spot oracle disagrees with the reference");
    next += last - first;
  }
  if (next != truth.end()) throw std::runtime_error("spot oracle found missing witnesses");
  out.spot = truth.size();
  out.spot_q = ids.size();
  return out;
}

struct Config {
  p::Backend method;
  p::Options options;
};

Measured measure(const Input& in, Config& config, bool witness, std::uint32_t memory_mib) {
  Measured m;
  sampled(m, memory_mib, [&](std::size_t room) {
    config.options.memory_limit_bytes = room;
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

void pass_fields(Json& j, const Config& cfg, bool witness, std::uint32_t launched, int cpu_start, int cpu_end) {
  const auto n = cfg.options.threads;
  const bool arwlf = cfg.method == p::Backend::Arwlf;
  const std::string name = p::label(cfg.method);
  j.str("config", name + ":" + std::to_string(n) + (n == 24 ? ":all" : ":p"))
      .str("backend", name).str("mode", witness ? "witness" : "digest")
      .str("reference", "frozen_arwlf").str("status", "Completed").flag("exact", true)
      .str("schedule", arwlf ? ap::schedule_label(p::kArwlfSchedule) : "dynamic_batches")
      .u64("grain", arwlf ? p::kArwlfGrain : 1U).u64("steal_batches", arwlf ? p::kArwlfStealBatches : 0U)
      .u64("steal_claim_rule", arwlf ? ap::kStealClaimRule : 0U)
      .u64("threads", n).u64("launched", launched).str("cpus", n == 24 ? "all" : "p")
      .i64("cpu_start", cpu_start).i64("cpu_end", cpu_end);
}

void result_fields(Json& j, const p::Result& r, bool witness) {
  j.u64("residue_exact", r.digest.residue).u64("structural", r.digest.structural).u64("triples", r.digest.triples)
      .str("residue_sum", hex(r.digest.residue_sum)).str("triple_sum", hex(r.digest.triple_sum))
      .raw("digest", digest_json(r.digest))
      .raw("witness_count", witness ? std::to_string(r.witnesses.size()) : "null")
      .raw("witnesses", "null");  // verified in memory against the reference, never written
}

struct ResumeSession {
  std::uint32_t first = 0;
  std::array<std::uint64_t, 5> setup{};
};

// Only the timings, per-worker counters and timestamps may vary between
// sessions. Consume them in writer order, so duplicates and missing fields
// cannot be mistaken for a valid repeat. This is not a general JSON reader.
void check_row(std::string_view line, std::string_view base, const Config& cfg,
               const p::Result& ref, std::uint32_t rep, std::size_t pos, bool witness, std::uint64_t pairs,
               ResumeSession& session, std::uint32_t memory_mib) {
  const auto reject = [] { throw std::invalid_argument("resume identity, order or result mismatch"); };
  const auto take = [&](std::string_view text) {
    if (!line.starts_with(text)) reject();
    line.remove_prefix(text.size());
  };
  // Parse the writer's fixed precision directly as integer units. In
  // particular, worker counts must never round through a double.
  const auto value = [&](unsigned precision = 0U) {
    std::uint64_t whole = 0;
    const auto parsed = std::from_chars(line.data(), line.data() + line.size(), whole);
    if (parsed.ec != std::errc{} || (line.front() == '0' && parsed.ptr != line.data() + 1)) reject();
    line.remove_prefix(static_cast<std::size_t>(parsed.ptr - line.data()));
    if (precision) {
      take(".");
      for (unsigned i = 0; i < precision; ++i) {
        if (line.empty() || line.front() < '0' || line.front() > '9') reject();
        const auto digit = static_cast<unsigned>(line.front() - '0');
        if (whole > (std::numeric_limits<std::uint64_t>::max() - digit) / 10U) reject();
        whole = 10U * whole + digit;
        line.remove_prefix(1);
      }
    }
    return whole;
  };
  const auto field = [&](std::string_view key, unsigned precision = 0U) {
    take(",\""); take(key); take("\":");
    return value(precision);
  };
  take(base.substr(0, base.find(",\"setup_generate_ms\":")));
  const std::array setup{field("setup_generate_ms", 3), field("setup_stats_ms", 3), field("reference_ms", 3),
                         field("reference_peak_ws_sampled_mib", 3), field("checks_ms", 3)};
  take(base.substr(base.find(",\"order\":")));
  const auto first = field("session_first_repeat");
  if (!pos && !witness && first == rep) {
    session = {rep, setup};
  } else if (first != session.first || setup != session.setup) {
    reject();  // all records in one process share the same setup measurements
  }
  if (field("repeat") != rep || field("position") != pos) reject();
  take(",\"utc\":\"");
  const auto digits = [&](std::size_t count) {
    if (line.size() < count) reject();
    const auto v = number<unsigned>(line.substr(0, count));
    line.remove_prefix(count);
    return v;
  };
  const auto year = digits(4); take("-");
  const auto month = digits(2); take("-");
  const auto day = digits(2); take("T");
  const auto hour = digits(2); take(":");
  const auto minute = digits(2); take(":");
  const auto second = digits(2); take("Z");
  const std::chrono::year_month_day date{std::chrono::year{static_cast<int>(year)}, std::chrono::month{month},
                                          std::chrono::day{day}};
  if (!year || !date.ok() || hour >= 24 || minute >= 60 || second > 60) reject();
  take("\",");
  Json pass;
  pass.i64("ac_start", 1).i64("ac_end", 1);
  pass_fields(pass, cfg, witness, cfg.options.threads, 13, 13);
  take(pass.fields().substr(1));
  const auto wall = field("wall_ms", 6);
  if (field("plan_ms", 6) > wall || field("run_ms", 6) > wall || field("merge_ms", 6) > wall) reject();
  const auto busy = field("sum_thread_ms", 6);
  const auto slowest = field("slowest_thread_ms", 6);
  const auto mean = field("mean_thread_ms", 6);
  const auto n = cfg.options.threads;
  if (mean != busy / n && mean != busy / n + (busy % n != 0U ? 1U : 0U)) reject();
  constexpr auto cells = rg::kFamilies * rg::kFamilies;
  if (field("cells") != cells || field("units") != cells || field("logical_pairs") != pairs) reject();
  const auto calls = field("calls");
  const auto steals = field("steals");
  const auto replays = field("witness_calls");
  const auto growths = field("witness_buffer_growths");
  const auto replay_build = field("sum_witness_build_ms", 6);
  const auto replay_time = field("sum_witness_ms", 6);
  const auto builds = field("sum_build_ms", 6);
  if (!calls || calls > cells || steals > calls || replays > calls || growths > replays ||
      witness != (replays != 0) || (!witness && replay_time) ||
      replay_build > builds || replay_build > replay_time || replay_time > busy || builds > busy ||
      slowest > wall) reject();
  const bool arwlf = cfg.method == p::Backend::Arwlf;
  std::uint64_t rows = 0;
  if (arwlf) {
    rows = field("rows");
    if (field("main_rows") > rows) reject();
    field("predicted_rows");
    field("filter_survivors");
    const auto projected = field("projected_hits");
    const auto fast = field("fast_hits");
    if (fast > projected || ref.digest.triples > fast || field("full_hits") != ref.digest.triples) reject();
  } else {
    take(",\"rows\":null,\"main_rows\":null,\"predicted_rows\":null,\"filter_survivors\":null,"
         "\"projected_hits\":null,\"fast_hits\":null,\"full_hits\":null");
  }
  const auto cpus = array(cfg.options.cpus, [](int cpu) { return std::to_string(cpu); });
  take(",\"thread_cpu\":" + cpus + ",\"thread_cpu_start\":" + cpus + ",\"thread_cpu_end\":" + cpus);
  const auto workers = [&](std::string_view key, std::uint64_t left, unsigned precision = 0U) {
    take(",\""); take(key); take("\":[");
    std::uint64_t largest = 0;
    for (std::uint32_t i = 0; i < cfg.options.threads; ++i) {
      if (i) take(",");
      if (!arwlf && key == "thread_rows") {
        take("null");
      } else {
        const auto part = value(precision);
        if (part > left) reject();
        left -= part;
        largest = std::max(largest, part);
      }
    }
    take("]");
    if (left) reject();
    return largest;
  };
  if (workers("thread_wall_ms", busy, 6) != slowest) reject();
  workers("thread_build_ms", builds, 6);
  workers("thread_calls", calls);
  workers("thread_steals", steals);
  workers("thread_cells", cells);
  workers("thread_pairs", pairs);
  workers("thread_rows", rows);
  const auto before = field("ws_before_mib", 3);
  const auto peak = field("peak_ws_sampled_mib", 3);
  if (!before || peak < before || field("ws_sample_ms") != kSampleMs) reject();
  const auto process_peak = field("process_peak_ws_mib", 3);
  if (process_peak < peak || !setup[3] || process_peak < setup[3] || process_peak > 1000ULL * memory_mib) reject();
  take(",");
  Json result;
  result_fields(result, ref, witness);
  take(result.fields().substr(1));
  if (line != "}") reject();
}

// The Windows command line bounds --run. Even with 24 workers a row
// fits comfortably. Check the tail first so an already complete or torn
// campaign never incurs instance generation and both reference passes.
constexpr std::size_t kMaxRow = 65536;
std::streamoff resume_size(std::ifstream& in, const Args& a, std::size_t configurations) {
  in.open(a.out, std::ios::binary | std::ios::ate);
  const std::streamoff size = in.tellg();
  if (size <= 0) throw std::invalid_argument("empty or unreadable output");
  std::array<char, kMaxRow> tail;
  const auto count = std::min<std::streamoff>(size, kMaxRow);
  in.seekg(size - count);
  if (!in.read(tail.data(), count)) throw std::runtime_error("cannot read resume tail");
  std::string_view last(tail.data(), static_cast<std::size_t>(count));
  if (last.back() != '\n') throw std::invalid_argument("partial resume row");
  last.remove_suffix(1);
  const auto newline = last.rfind('\n');
  if (newline == last.npos) throw std::invalid_argument("partial repeat or oversized row");
  last.remove_prefix(newline + 1);
  constexpr std::string_view tag = ",\"repeat\":";
  const auto at = last.find(tag);
  if (at == last.npos) throw std::invalid_argument("missing repeat");
  last.remove_prefix(at + tag.size());
  const auto end = last.find(',');
  // Closing row first: a file cut inside its final repeat is partial, not complete.
  if (end == last.npos || !last.substr(end).starts_with(",\"position\":" + std::to_string(configurations - 1) + ",") ||
      last.find(",\"mode\":\"witness\",") == last.npos) throw std::invalid_argument("partial repeat");
  if (number<std::uint32_t>(last.substr(0, end)) >= a.repeats - 1U)
    throw std::invalid_argument("all repeats already complete");
  in.seekg(0);
  return size;
}

// Read only this executable's canonical JSONL. Validate the run identity,
// actual shuffled schedule and result, not just the number of rows. Advance
// the same RNG that will generate the remaining repeats.
template <typename NextOrder>
std::uint32_t completed_repeats(std::ifstream& in, std::streamoff size, const Args& a,
                                const std::vector<Config>& configs,
                                const std::vector<std::size_t>& order, const NextOrder& next_order,
                                std::string_view base, const p::Result& ref, std::uint64_t pairs) {
  std::array<char, kMaxRow> buffer;
  std::streamoff consumed = 0;
  std::uint32_t rep = 0;
  ResumeSession session;
  while (consumed < size) {
    if (rep >= a.repeats) throw std::invalid_argument("too many repeats");
    next_order();
    for (std::size_t pos = 0; pos < order.size(); ++pos) {
      const auto& cfg = configs[order[pos]];
      for (const bool witness : {false, true}) {
        if (!in.getline(buffer.data(), buffer.size()) || in.eof())
          throw std::invalid_argument("partial or oversized resume row");
        consumed += in.gcount();  // includes the delimiter in binary mode
        std::string_view line(buffer.data(), static_cast<std::size_t>(in.gcount() - 1));
        if (line.ends_with('\r')) line.remove_suffix(1);
        check_row(line, base, cfg, ref, rep, pos, witness, pairs, session, a.memory_mib);
      }
    }
    ++rep;
  }
  if (consumed != size || rep >= a.repeats) throw std::invalid_argument("invalid resume length");
  return rep;
}

void record(Json& j, const Measured& m, const Config& cfg, const bool witness, const p::Result& ref,
            const std::uint64_t expected_pairs) {
  const auto& r = m.result;
  const auto& t = r.telemetry;
  const auto& th = t.threads;
  const auto n = cfg.options.threads;
  if (m.cpu_start != 13 || m.cpu_end != 13 || t.launched != n || th.size() != n)
    throw std::runtime_error("pin or team mismatch");
  std::uint64_t busy = 0, slowest = 0, builds = 0, calls = 0, replays = 0, replay_ns = 0;
  std::uint64_t pairs = 0, rows = 0, cells = 0, steals = 0, replay_build = 0, growths = 0, ids = 0;
  std::uint64_t main_rows = 0, survivors = 0, projected = 0, fast = 0, full = 0;  // ARWLF counting calls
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
    main_rows += x.main_rows;
    survivors += x.filter_survivors;
    projected += x.projected_hits;
    fast += x.fast_hits;
    full += x.full_hits;
  }
  if (!p::equal(r.digest, ref.digest) || cells != t.cells || cells != rg::kFamilies * rg::kFamilies ||
      t.units != cells || !calls || calls > cells || steals > calls || replays > calls || growths > replays ||
      witness != (replays != 0) ||
      ids != r.witnesses.size() || pairs != expected_pairs ||
      (witness ? r.witnesses != ref.witnesses : (!r.witnesses.empty() || replay_ns || replay_build)))
    throw std::runtime_error("exactness or accounting failure");
  const bool arwlf = cfg.method == p::Backend::Arwlf;
  if (arwlf && (!t.avx2 || full != r.digest.triples || main_rows > rows || full > fast || fast > projected))
    throw std::runtime_error("ARWLF sweep or hit count mismatch");
  const auto counter = [arwlf](const std::uint64_t value) { return arwlf ? std::to_string(value) : std::string("null"); };
  pass_fields(j, cfg, witness, t.launched, m.cpu_start, m.cpu_end);
  j.num("wall_ms", m.wall_ms, 6).num("plan_ms", ms(t.plan_ns), 6)
      .num("run_ms", ms(t.run_ns), 6).num("merge_ms", ms(t.merge_ns), 6)
      .num("sum_thread_ms", ms(busy), 6).num("slowest_thread_ms", ms(slowest), 6)
      .num("mean_thread_ms", ms(busy) / n, 6)
      .u64("cells", cells).u64("units", t.units).u64("logical_pairs", pairs)
      .u64("calls", calls).u64("steals", steals).u64("witness_calls", replays)
      .u64("witness_buffer_growths", growths).num("sum_witness_build_ms", ms(replay_build), 6)
      .num("sum_witness_ms", ms(replay_ns), 6).num("sum_build_ms", ms(builds), 6)
      .raw("rows", counter(rows)).raw("main_rows", counter(main_rows))
      .raw("predicted_rows", arwlf ? fixed(t.predicted_rows, 0) : "null")
      .raw("filter_survivors", counter(survivors)).raw("projected_hits", counter(projected))
      .raw("fast_hits", counter(fast)).raw("full_hits", counter(full))
      .raw("thread_cpu", array(th, [](const auto& x) { return std::to_string(x.cpu_requested); }))
      .raw("thread_cpu_start", array(th, [](const auto& x) { return std::to_string(x.cpu_start); }))
      .raw("thread_cpu_end", array(th, [](const auto& x) { return std::to_string(x.cpu_end); }))
      .raw("thread_wall_ms", array(th, [](const auto& x) { return fixed(ms(x.wall_ns), 6); }))
      .raw("thread_build_ms", array(th, [](const auto& x) { return fixed(ms(x.build_ns), 6); }))
      .raw("thread_calls", array(th, [](const auto& x) { return std::to_string(x.calls); }))
      .raw("thread_steals", array(th, [](const auto& x) { return std::to_string(x.steals); }))
      .raw("thread_cells", array(th, [](const auto& x) { return std::to_string(x.cells); }))
      .raw("thread_pairs", array(th, [](const auto& x) { return std::to_string(x.logical_pairs); }))
      .raw("thread_rows", array(th, [arwlf](const auto& x) {
        return arwlf ? std::to_string(x.rows) : std::string("null");
      }))
      .num("ws_before_mib", m.ws_before_mib, 3).num("peak_ws_sampled_mib", m.peak_ws_sampled_mib, 3)
      .u64("ws_sample_ms", kSampleMs).num("process_peak_ws_mib", m.process_peak_ws_mib, 3);
  result_fields(j, r, witness);
}

// Exit 5: not the reference host (the convention of ter_hash_join_bench).
int campaign(const Args& a) {
  if (std::string_view(TER_PHASE5_BUILD) != "Release" || host::ac_line_status() != 1 ||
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
    for (const auto method : kMethods) configs.push_back({method, {n, cpus}});
  }
  const int pinned = host::pin_to_p_core(host::efficiency_classes());
  if (pinned != 13) {
    std::cerr << "HostNotApplicable: main thread not pinned to CPU 13\n";
    return 5;
  }
  if (host::process_memory().working_set_mib >= a.memory_mib) return 2;
#if defined(_WIN32)
  // Hard ceiling: committed memory past --memory-limit-mib fails to allocate
  // (the run then fails closed) instead of paging and distorting timings.
  host::MemoryJob job;
  if (!job.create(std::size_t{a.memory_mib} << 20U, false) || !job.assign(GetCurrentProcess())) {
    std::cerr << "HostNotApplicable: cannot set the process memory ceiling\n";
    return 5;
  }
  char exe_path[MAX_PATH]{};
  const DWORD exe_len = GetModuleFileNameA(nullptr, exe_path, MAX_PATH);
  if (exe_len == 0 || exe_len >= MAX_PATH) throw std::runtime_error("cannot locate the executable");
  const auto exe_sha = file_sha256(exe_path);
  File out;
  if (a.resume) {
    // Deny writes and replacement from validation through the last append.
    out.handle = CreateFileA(a.out.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out.handle == INVALID_HANDLE_VALUE) throw std::invalid_argument("cannot lock output to resume");
  }
#else
  const std::string exe_sha = "unavailable";
#endif
  std::ifstream previous;
  const auto size = a.resume ? resume_size(previous, a, configs.size()) : 0;
  const auto spec = ph::spec(a.regime, a.smoke ? ph::Scale::Smoke : ph::Scale::Paper);
  const auto start = Clock::now();
  ph::Instance instance = ph::generate(spec);
  const auto generated = Clock::now();
  const auto& data = *instance.root.data;
  auto& index = instance.root.index;
  const auto& keys = instance.root.keys;
  const auto stats = ap::family_stats(keys);
  const auto prepared = Clock::now();
  const auto& lists = instance.root.lists;
  const std::uint64_t pairs = std::uint64_t{lists[0].size()} * lists[1].size();
  if (host::process_memory().working_set_mib >= a.memory_mib) return 2;
  rg::RootSink proto = sr::make_sink(instance.root);
  proto.authority = &instance.authority;
  const Input in{data, index, keys, proto};
  const std::array multiplicity{max_multiplicity(keys, 0, index.q_groups), max_multiplicity(keys, 1, index.x_groups),
                                max_multiplicity(keys, 2, index.y_groups)};
  // Only K2 needs the group directories and the copies of the Y values.
  // Release the storage that scales with input size. Keep the fixed bitmaps
  // and their borrowed views intact: dropping them here slows IPS2Ra setup.
  static_assert(std::find(kMethods.begin(), kMethods.end(), p::Backend::K2) == kMethods.end());
  for (auto& target : instance.root.data->targets) {
    std::vector<std::uint32_t>().swap(target.values);
    std::vector<std::uint32_t>().swap(target.distinct);
  }
  index.q_groups = {};
  index.x_groups = {};
  index.y_groups = {};
  index.q_group_of = {};
  index.x_group_of = {};
  index.y_block_rank = {};
  const auto ref_start = Clock::now();
  Measured refs;
  sampled(refs, a.memory_mib, [&](std::size_t) { refs.result = reference(in); });
  const auto referenced = Clock::now();
  const auto& full = refs.result;
  const auto checked = check_reference(instance, full);
  const auto checks_done = Clock::now();

  std::array<std::uint64_t, 3> family_min{}, family_max{};
  const std::array<const std::array<std::vector<p::mr8::Posting>, rg::kFamilies>*, 3> families{
      &data.q_family, &data.x_family, &data.y_family};
  std::uint64_t digit_bytes = 0;
  for (std::size_t l = 0; l < 3; ++l) {
    family_min[l] = std::numeric_limits<std::uint64_t>::max();
    for (const auto& f : *families[l]) {
      family_min[l] = std::min<std::uint64_t>(family_min[l], f.size());
      family_max[l] = std::max<std::uint64_t>(family_max[l], f.size());
    }
    digit_bytes += instance.authority.digits[l].size();
  }
  // Leaf density, the quantity ARWLF's 16-lane rows depend on: physical 16 x 16
  // packets per logical pair (the frozen dispatcher admits ARWLF at <= 1/16).
  std::uint64_t y_leaves = 0;
  double x_overflow = 0;
  for (std::uint32_t f = 0; f < rg::kFamilies; ++f) {
    y_leaves += stats.y_leaves[f];
    x_overflow += stats.x_overflow[f] / rg::kFamilies;
  }
  const double packets_per_pair = ter::arwlf::selected_packets(keys, index) / static_cast<double>(pairs);
  const auto outputs = full.digest.triples;
  Json base;
  base.str("run_id", a.run).str("phase", "5").str("regime", ph::label(spec.regime)).str("scale", ph::label(spec.scale))
      .str("instance_rule", "splitmix64_phase5_v1").str("instance_seed", hex(spec.seed))
      .str("instance_hash", hex(instance.hash)).u64("Q", spec.bits).u64("W", keys.residual_bits)
      .u64("hi_bits", keys.hi_bits).u64("q_size", lists[0].size()).u64("x_size", lists[1].size())
      .u64("y_size", lists[2].size()).str("value_law", spec.cluster_bits ? "top_cluster" : "uniform")
      .u64("cluster_bits", spec.cluster_bits).flag("duplicates", spec.duplicates)
      .flag("planted_multiplicity", spec.planted_multiplicity).u64("planted_triples", instance.planted.size())
      .u64("planted_witnesses", checked.planted).u64("near_misses", instance.near_misses.size())
      .u64("q_family_min", family_min[0]).u64("q_family_max", family_max[0])
      .u64("x_family_min", family_min[1]).u64("x_family_max", family_max[1])
      .u64("y_family_min", family_min[2]).u64("y_family_max", family_max[2])
      .u64("q_max_multiplicity", multiplicity[0]).u64("x_max_multiplicity", multiplicity[1])
      .u64("y_max_multiplicity", multiplicity[2])
      .raw("arwlf_packets_per_pair", real(packets_per_pair)).u64("y_nonempty_leaves", y_leaves)
      .raw("x_mean_overflow_blocks", real(x_overflow))
      .raw("expected_random_outputs", real(ph::expected_random_outputs(spec))).u64("outputs", outputs)
      .u64("logical_pairs_total", pairs)
      .raw("outputs_per_pair", real(static_cast<double>(outputs) / static_cast<double>(pairs)))
      .raw("outputs_per_triple", real(static_cast<double>(outputs) / static_cast<double>(pairs) /
                                      static_cast<double>(lists[2].size())))
      .str("spot_oracle_rule", "whole_value_lower_bound_v1").u64("spot_oracle_q", checked.spot_q)
      .u64("spot_oracle_witnesses", checked.spot)
      .u64("authority_bytes", instance.authority.bytes).u64("authority_digit_bytes", digit_bytes)
      .u64("reference_witness_bytes", full.witnesses.size() * sizeof(Witness))
      .str("git_commit", TER_CONFIGURE_TIME_COMMIT).i64("git_dirty_at_configure", TER_CONFIGURE_TIME_DIRTY)
      .str("executable_sha256", exe_sha).str("compiler", compiler()).str("build", TER_PHASE5_BUILD).str("abseil", TER_ABSL_REV)
#ifdef TER_NATIVE_OPT_ENABLED
      .flag("native_opt", true)
#else
      .flag("native_opt", false)
#endif
      .str("ips2ra", TER_IPS_REV).str("ips2ra_patch", TER_IPS_PATCH).str("onetbb", TER_TBB_REV)
      .u64("p_processors", classes.performance.size()).u64("e_processors", classes.efficiency.size())
      .i64("main_thread_cpu", pinned).num("physical_ram_mib", physical_ram_mib(), 0)
      .u64("memory_limit_mib", a.memory_mib).num("setup_generate_ms", ms_between(start, generated), 3)
      .num("setup_stats_ms", ms_between(generated, prepared), 3)
      .num("reference_ms", ms_between(ref_start, referenced), 3)
      .num("reference_peak_ws_sampled_mib", refs.peak_ws_sampled_mib, 3)
      .num("checks_ms", ms_between(referenced, checks_done), 3)
      .str("order", a.shuffle ? "shuffled" : "given")
      .raw("order_seed", a.shuffle ? std::to_string(*a.shuffle) : "-1");

  // No timed method borrows the original whole-value lists.
  instance.root.lists = {};
  for (auto& cfg : configs) cfg.options.stats = &stats;

  std::mt19937_64 rng(a.shuffle.value_or(0));
  std::vector<std::size_t> order(configs.size());
  const auto next_order = [&] {
    std::iota(order.begin(), order.end(), std::size_t{0});
    if (a.shuffle) {
      for (auto i = order.size(); i > 1; --i) std::swap(order[i - 1], order[rng() % i]);
    }
  };
  std::string thread_set;
  for (const auto n : a.threads) thread_set += (thread_set.empty() ? "" : ",") + std::to_string(n);
  // Every regime plants witnesses, so each configuration runs and writes a
  // digest pass and a verified witness pass (Phase 2's --witness is implied).
  base.str("thread_set", thread_set).u64("repeats_planned", a.repeats);
  std::uint32_t first = 0;
  if (a.resume) {
    first = completed_repeats(previous, size, a, configs, order, next_order, base.fields(), full, pairs);
    previous.close();
  }
  base.u64("session_first_repeat", first);
  std::vector<std::array<std::vector<double>, 2>> times(configs.size());
  std::string pending;
  for (std::uint32_t rep = first; rep < a.repeats; ++rep) {
    next_order();
    pending.clear();
    for (std::size_t pos = 0; pos < order.size(); ++pos) {
      auto& cfg = configs[order[pos]];
      for (const bool witness : {false, true}) {
        const auto m = measure(in, cfg, witness, a.memory_mib);
        auto row = base;
        row.u64("repeat", rep).u64("position", pos).str("utc", utc_now()).i64("ac_start", 1).i64("ac_end", 1);
        record(row, m, cfg, witness, full, pairs);
        pending += row.fields();
        pending += "}\n";
        if (!a.smoke) times[order[pos]][witness ? 1U : 0U].push_back(m.wall_ms);
      }
    }
    // New files appear only after the first complete verified repeat.
#if defined(_WIN32)
    if (out.handle == INVALID_HANDLE_VALUE) {
      out.handle = CreateFileA(a.out.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
      if (out.handle == INVALID_HANDLE_VALUE) throw std::runtime_error("cannot open JSONL");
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
        std::cout << ph::label(spec.regime) << ' ' << p::label(configs[i].method) << " T=" << configs[i].options.threads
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
