#include "ter_duckdb_root.hpp"
#include "ter_bench_host.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <set>
#include <sstream>
#include <stop_token>
#include <thread>
#include <utility>
#if defined(_WIN32)
#include <bcrypt.h>
#endif

namespace ter::duckdb_root {

namespace {
#if defined(_WIN32)
// Owns one handle; CreateFile reports failure as INVALID_HANDLE_VALUE, other
// calls as null, so both count as empty.
struct Handle {
  HANDLE h = nullptr;
  explicit Handle(HANDLE value) noexcept : h(value) {}
  Handle(const Handle&) = delete;
  Handle& operator=(const Handle&) = delete;
  ~Handle() {
    if (ok()) { CloseHandle(h); }
  }
  [[nodiscard]] bool ok() const noexcept { return h != nullptr && h != INVALID_HANDLE_VALUE; }
};
#endif
}  // namespace

std::unique_ptr<Workload> load(const std::string& snapshot, const bool smoke, const std::uint32_t cells,
                               const bool plant) {
  if (smoke ? cells != kSmokeCells : (cells != 8U && cells != 16U && cells != 32U && cells != 64U)) {
    throw std::invalid_argument("cells must be 8, 16, 32 or 64, and exactly 24 with --smoke");
  }
  if (plant && !smoke) { throw std::invalid_argument("--plant is for the n=72 smoke root only"); }
#if defined(_WIN32)
  // Hold a read-sharing handle across the hash and the frozen loader's own open.
  const Handle hold{CreateFileA(snapshot.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr)};
  if (!hold.ok()) { throw std::invalid_argument("cannot open snapshot"); }
#endif
  auto w = std::make_unique<Workload>();
  w->smoke = smoke;
  w->sha256 = sha256_file(snapshot);
  if (w->sha256 != (smoke ? kSmokeSha256 : kPaperSha256)) {
    throw std::invalid_argument("unexpected snapshot SHA256 " + w->sha256);
  }
  w->work = rg::load_snapshot_workload(snapshot, true);
  if (!w->work || w->work->status != rg::WorkloadStatus::Completed || !w->work->authority.ok ||
      w->work->data == nullptr || w->work->n != (smoke ? 72U : 108U)) {
    throw std::runtime_error("snapshot load failed");
  }
  const phase2::Sample sample = phase2::sample();
  if (smoke) {
    w->cells.assign(sample.begin(), sample.begin() + static_cast<std::ptrdiff_t>(cells));
  } else {
    w->cells = phase2::select_strata(sample, cells);
  }
  if (plant) {
    const auto& data = *w->work->data;
    const auto has_work = [&](const std::uint32_t cell) {
      return !data.q_family[cell / rg::kFamilies].empty() && !data.x_family[cell % rg::kFamilies].empty();
    };
    const auto it = std::find_if(w->cells.begin(), w->cells.end(), has_work);
    if (it == w->cells.end()) { throw std::runtime_error("no selected cell has work to plant into"); }
    w->plant_cell = *it;
    w->plant = std::make_unique<ter::arwlf_campaign::PlantedTargets>(
        *w->work, w->plant_cell,
        ter::arwlf_campaign::Plant{ter::arwlf_campaign::PlantKind::Positive, 1U, kPlantSeed});
  }
  w->keys = a64::build_family_keys(*w->work);
  if (!w->keys.ok) { throw std::runtime_error("frozen full keys unavailable"); }
  rg::build_root_index(*w->work->data, w->index);
  phase2::apply_sample(w->index, sample);
  w->index.selected.fill(0U);
  for (const std::uint32_t id : w->cells) { w->index.selected[id] = 1U; }
  w->index.selected_count = static_cast<std::uint32_t>(w->cells.size());
  return w;
}

std::string sample_kind(const bool smoke, const std::uint32_t cells) {
  if (smoke) { return "smoke"; }
  return cells == 64U ? "stratified_64" : "stratified_" + std::to_string(cells) + "_of_64";
}

#if defined(_WIN32)
namespace {
// One BCrypt SHA-256 computation.
class Sha256 {
 public:
  Sha256() {
    if (BCryptOpenAlgorithmProvider(&alg_, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0 ||
        BCryptCreateHash(alg_, &hash_, nullptr, 0, nullptr, 0, 0) != 0) {
      release();
      throw std::runtime_error("SHA256 unavailable");
    }
  }
  Sha256(const Sha256&) = delete;
  Sha256& operator=(const Sha256&) = delete;
  ~Sha256() { release(); }
  void add(const void* data, const std::size_t size) {
    // BCryptHashData takes a ULONG length: feed at most 1 GiB per call.
    const auto* p = static_cast<const unsigned char*>(data);
    for (std::size_t left = size; left != 0U;) {
      const std::size_t part = std::min<std::size_t>(left, std::size_t{1} << 30U);
      if (BCryptHashData(hash_, const_cast<unsigned char*>(p), static_cast<ULONG>(part), 0) != 0) {
        throw std::runtime_error("SHA256 update failed");
      }
      p += part;
      left -= part;
    }
  }
  std::string finish() {
    std::array<unsigned char, 32> bytes{};
    if (BCryptFinishHash(hash_, bytes.data(), 32, 0) != 0) { throw std::runtime_error("SHA256 finish failed"); }
    std::ostringstream out;
    for (const unsigned char b : bytes) { out << std::hex << std::setfill('0') << std::setw(2) << static_cast<unsigned>(b); }
    return out.str();
  }

 private:
  void release() noexcept {
    if (hash_ != nullptr) { BCryptDestroyHash(hash_); }
    if (alg_ != nullptr) { BCryptCloseAlgorithmProvider(alg_, 0); }
    hash_ = nullptr;
    alg_ = nullptr;
  }
  BCRYPT_ALG_HANDLE alg_ = nullptr;
  BCRYPT_HASH_HANDLE hash_ = nullptr;
};
}  // namespace
#endif

std::string sha256_file(const std::string& path) {
#if defined(_WIN32)
  std::ifstream in(path, std::ios::binary);
  if (!in) { throw std::invalid_argument("cannot open " + path); }
  Sha256 sha;
  std::vector<char> chunk(std::size_t{1} << 20U);
  while (in) {
    in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    sha.add(chunk.data(), static_cast<std::size_t>(in.gcount()));
  }
  if (!in.eof() || in.bad()) { throw std::runtime_error("SHA256 read failed for " + path); }
  return sha.finish();
#else
  static_cast<void>(path);
  throw std::runtime_error("Phase 2b requires Windows");
#endif
}

std::string sha256_bytes(const std::string_view bytes) {
#if defined(_WIN32)
  Sha256 sha;
  sha.add(bytes.data(), bytes.size());
  return sha.finish();
#else
  static_cast<void>(bytes);
  throw std::runtime_error("Phase 2b requires Windows");
#endif
}

std::string executable_sha256() {
#if defined(_WIN32)
  std::array<char, MAX_PATH> path{};
  const DWORD len = GetModuleFileNameA(nullptr, path.data(), MAX_PATH);
  if (len == 0U || len >= MAX_PATH) { throw std::runtime_error("cannot locate the executable"); }
  return sha256_file(std::string(path.data(), len));
#else
  return "unavailable";
#endif
}

Manifest read_manifest(const std::string& dir) {
  std::ifstream in(dir + "/manifest.txt", std::ios::binary);
  if (!in) { throw std::invalid_argument("no manifest.txt in " + dir + " (incomplete export?)"); }
  Manifest manifest;
  for (std::string line; std::getline(in, line);) {
    const auto eq = line.find('=');
    if (eq == 0U || eq == std::string::npos || !manifest.emplace(line.substr(0, eq), line.substr(eq + 1U)).second) {
      throw std::invalid_argument("malformed manifest line '" + line + "'");
    }
  }
  if (in.bad()) { throw std::runtime_error("manifest read failed"); }
  if (need(manifest, "format") != kFormat) { throw std::invalid_argument("unknown export format"); }
  return manifest;
}

const std::string& need(const Manifest& manifest, const std::string& key) {
  const auto it = manifest.find(key);
  if (it == manifest.end()) { throw std::invalid_argument("manifest lacks " + key); }
  return it->second;
}

std::vector<std::uint32_t> parse_ids(const std::string& list) {
  std::vector<std::uint32_t> ids;
  std::size_t begin = 0U;
  while (begin <= list.size()) {
    const auto comma = std::min(list.find(',', begin), list.size());
    ids.push_back(number<std::uint32_t>(list.substr(begin, comma - begin)));
    begin = comma + 1U;
  }
  return ids;
}

std::string join_ids(const std::vector<std::uint32_t>& ids) {
  std::string out;
  for (std::size_t i = 0U; i < ids.size(); ++i) { out += (i == 0U ? "" : ",") + std::to_string(ids[i]); }
  return out;
}

bool digest_equal(const rg::OutputDigest& a, const rg::OutputDigest& b) noexcept {
  static_assert(sizeof(rg::OutputDigest) == 14U * sizeof(std::uint64_t), "14 plain counters, no padding");
  return std::memcmp(&a, &b, sizeof(a)) == 0;
}

std::vector<std::string> digest_diff(const rg::OutputDigest& a, const rg::OutputDigest& b) {
  const std::array<std::pair<const char*, std::uint64_t rg::OutputDigest::*>, 14> fields{{
      {"pair_hits", &rg::OutputDigest::pair_hits},
      {"group_emissions", &rg::OutputDigest::group_emissions},
      {"triples", &rg::OutputDigest::triples},
      {"full_q", &rg::OutputDigest::full_q},
      {"residue", &rg::OutputDigest::residue},
      {"structural", &rg::OutputDigest::structural},
      {"residue_sum", &rg::OutputDigest::residue_sum},
      {"pair_sum", &rg::OutputDigest::pair_sum},
      {"group_sum", &rg::OutputDigest::group_sum},
      {"triple_sum", &rg::OutputDigest::triple_sum},
      {"triple_xor", &rg::OutputDigest::triple_xor},
      {"triple_sum2", &rg::OutputDigest::triple_sum2},
      {"residual_mismatches", &rg::OutputDigest::residual_mismatches},
      {"directory_misses", &rg::OutputDigest::directory_misses},
  }};
  std::vector<std::string> out;
  for (const auto& [name, member] : fields) {
    if (a.*member != b.*member) { out.emplace_back(name); }
  }
  return out;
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

std::string hex(const std::uint64_t value) {
  std::ostringstream out;
  out << "0x" << std::hex << value;
  return out.str();
}

std::string fixed(const double value, const int digits) {
  std::ostringstream out;
  out << std::fixed << std::setprecision(digits) << value;
  return out.str();
}

std::string utc_now() {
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

std::string compiler() {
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

double physical_ram_mib() noexcept {
#if defined(_WIN32)
  MEMORYSTATUSEX status{};
  status.dwLength = sizeof(status);
  return GlobalMemoryStatusEx(&status) != 0 ? static_cast<double>(status.ullTotalPhys) / (1024.0 * 1024.0) : 0.0;
#else
  return 0.0;
#endif
}

Json& Json::str(const std::string& key, const std::string& value) {
  std::string escaped;
  for (const char c : value) {
    if (c == '"' || c == '\\') { escaped.push_back('\\'); }
    escaped.push_back(c);
  }
  return raw(key, "\"" + escaped + "\"");
}

Json& Json::raw(const std::string& key, const std::string& value) {
  text_ += (text_.empty() ? "{" : ",") + ("\"" + key + "\":") + value;
  return *this;
}

std::optional<std::string> field(const std::string& line, const std::string& key) {
  // Top level only: nested objects ("digest") come after every field read here,
  // and the first match is the top-level one because Json writes keys in order.
  const std::string needle = "\"" + key + "\":";
  const auto at = line.find(needle);
  if (at == std::string::npos) { return std::nullopt; }
  std::size_t i = at + needle.size();
  std::string value;
  if (i < line.size() && line[i] == '"') {
    for (++i; i < line.size() && line[i] != '"'; ++i) {
      if (line[i] == '\\' && i + 1U < line.size()) { ++i; }
      value.push_back(line[i]);
    }
    if (i >= line.size()) { throw std::invalid_argument("unterminated string for " + key); }
    return value;
  }
  while (i < line.size() && line[i] != ',' && line[i] != '}') { value.push_back(line[i++]); }
  return value;
}

std::string dataset_id(const std::array<std::string, 4>& table_sha256, const bool planted) {
  std::string text;
  for (std::size_t i = 0U; i < kTables.size(); ++i) { text += std::string(kTables[i]) + "=" + table_sha256[i] + "\n"; }
  text += planted ? "plant=1\n" : "plant=0\n";
  return sha256_bytes(text);
}

bool planted(const Manifest& manifest) { return need(manifest, "plant") == "1"; }

std::string verify_export(const std::string& dir, const Manifest& manifest) {
  std::array<std::string, 4> hashes;
  for (std::size_t i = 0U; i < kTables.size(); ++i) {
    hashes[i] = sha256_file(dir + "/" + kTables[i] + ".csv");
    if (hashes[i] != need(manifest, std::string(kTables[i]) + "_sha256")) {
      throw std::invalid_argument(std::string(kTables[i]) + ".csv differs from its manifest hash");
    }
  }
  const std::string id = dataset_id(hashes, planted(manifest));
  if (id != need(manifest, "dataset_sha256")) { throw std::invalid_argument("manifest dataset_sha256 mismatch"); }
  return id;
}

std::string join_sql(const std::uint32_t w_bits, const std::uint32_t h_bits) {
  if (w_bits > 63U || h_bits > 63U - w_bits) { throw std::invalid_argument("W + H must not exceed 63"); }
  const auto mask = (std::uint64_t{1} << (w_bits + h_bits)) - 1U;
  // Project the complete probe key before joining Y. Flattening this join lets DuckDB
  // join Y by family alone and evaluate the packed equality on every candidate triple.
  return "SELECT pairs.a, pairs.b, y.id AS c\n"
         "FROM (\n"
         "  SELECT q.id AS a, x.id AS b, c.u,\n"
         "         (q.p + x.p + c.kappa) & " + std::to_string(mask) + "::UBIGINT AS target_p\n"
         "  FROM cells c\n"
         "  JOIN q ON q.fam = c.s\n"
         "  JOIN x ON x.fam = c.t\n"
         ") pairs\n"
         "JOIN y ON y.fam = pairs.u AND y.p = pairs.target_p";
}

std::string query_sql(const std::uint32_t w_bits, const std::uint32_t h_bits) {
  return "CREATE TABLE out AS\n" + join_sql(w_bits, h_bits) + ";";
}

std::string sql_path(const std::filesystem::path& path) {
  std::string out = "'";
  for (const char c : std::filesystem::absolute(path).generic_string()) {
    if (c == '\'') { out.push_back('\''); }
    out.push_back(c);
  }
  return out + "'";
}

std::string load_sql(const std::filesystem::path& dir) {
  const std::string list = ", header = true, columns = {'fam': 'UTINYINT', 'id': 'UINTEGER', 'p': 'UBIGINT'});\n";
  return "CREATE TABLE cells AS SELECT * FROM read_csv(" + sql_path(dir / "cells.csv") +
         ", header = true, columns = {'cell': 'USMALLINT', 's': 'UTINYINT', 't': 'UTINYINT', 'u': 'UTINYINT', "
         "'kappa': 'UTINYINT'});\n"
         "CREATE TABLE q AS SELECT * FROM read_csv(" + sql_path(dir / "q.csv") + list +
         "CREATE TABLE x AS SELECT * FROM read_csv(" + sql_path(dir / "x.csv") + list +
         "CREATE TABLE y AS SELECT * FROM read_csv(" + sql_path(dir / "y.csv") + list;
}

std::vector<std::uint32_t> repeat_order(std::vector<std::uint32_t> threads, std::mt19937_64& rng, const bool shuffle) {
  if (shuffle) {
    for (auto i = threads.size(); i > 1U; --i) { std::swap(threads[i - 1U], threads[rng() % i]); }
  }
  return threads;
}

void require_complete(std::vector<RunKey> rows, const std::vector<std::uint32_t>& thread_set,
                      const std::uint32_t repeats) {
  const std::set<std::uint32_t> threads(thread_set.begin(), thread_set.end());
  if (threads.size() != thread_set.size() || threads.empty() || repeats == 0U) {
    throw std::invalid_argument("empty or repeated thread set");
  }
  const auto name = [](const char* what, const RunKey& k) {
    return std::invalid_argument(std::string(what) + " run: repeat " + std::to_string(k.repeat) + " threads " +
                                 std::to_string(k.threads));
  };
  std::sort(rows.begin(), rows.end());
  if (const auto twice = std::adjacent_find(rows.begin(), rows.end()); twice != rows.end()) {
    throw name("repeated", *twice);
  }
  for (const RunKey& k : rows) {
    if (k.repeat >= repeats || threads.count(k.threads) == 0U) { throw name("unexpected", k); }
  }
  for (std::uint32_t r = 0U; r < repeats; ++r) {
    for (const std::uint32_t n : threads) {
      if (!std::binary_search(rows.begin(), rows.end(), RunKey{r, n})) { throw name("missing", RunKey{r, n}); }
    }
  }
}

#if defined(_WIN32)
namespace {
std::wstring env(const wchar_t* name) {
  const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
  if (size == 0U) { return {}; }
  std::wstring value(size, L'\0');
  const DWORD got = GetEnvironmentVariableW(name, value.data(), size);
  value.resize(got < size ? got : 0U);
  return value;
}

bool named_duckdb(const std::filesystem::path& path) {
  std::wstring name = path.filename().wstring();
  std::transform(name.begin(), name.end(), name.begin(), [](const wchar_t c) {
    return c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c - L'A' + L'a') : c;
  });
  return name == L"duckdb.exe";
}

double mib(const SIZE_T bytes) noexcept { return static_cast<double>(bytes) / (1024.0 * 1024.0); }
}  // namespace

std::filesystem::path find_duckdb(const std::string& given) {
  namespace fs = std::filesystem;
  if (!given.empty()) {
    if (!fs::is_regular_file(given)) { throw std::invalid_argument("--duckdb is not a file"); }
    if (!named_duckdb(given)) { throw std::invalid_argument("--duckdb must be named duckdb.exe (bench_guard.ps1)"); }
    return fs::absolute(given);
  }
  std::array<wchar_t, MAX_PATH> found{};
  const DWORD len = SearchPathW(nullptr, L"duckdb.exe", nullptr, MAX_PATH, found.data(), nullptr);
  if (len > 0U && len < MAX_PATH) { return fs::path(std::wstring(found.data(), len)); }
  const std::wstring local = env(L"LOCALAPPDATA");
  if (!local.empty()) {
    const fs::path winget = fs::path(local) / L"Microsoft" / L"WinGet";
    std::vector<fs::path> packages;
    if (fs::is_directory(winget / L"Packages")) {
      for (const auto& entry : fs::directory_iterator(winget / L"Packages")) {
        const fs::path exe = entry.path() / L"duckdb.exe";
        if (entry.is_directory() && entry.path().filename().wstring().rfind(L"DuckDB.cli_", 0) == 0 &&
            fs::is_regular_file(exe)) {
          packages.push_back(exe);
        }
      }
    }
    if (packages.size() > 1U) { throw std::invalid_argument("several WinGet DuckDB packages; pass --duckdb=PATH"); }
    if (packages.size() == 1U) { return packages.front(); }
    if (fs::is_regular_file(winget / L"Links" / L"duckdb.exe")) { return winget / L"Links" / L"duckdb.exe"; }
  }
  throw std::invalid_argument("duckdb.exe not found; pass --duckdb=PATH");
}

Launch launch(const std::filesystem::path& exe, const std::wstring& args, const std::filesystem::path& input,
              const std::filesystem::path& log, const std::uintptr_t mask, const std::size_t cap_bytes) {
  SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  const Handle in{CreateFileW(input.empty() ? L"NUL" : input.c_str(), GENERIC_READ, FILE_SHARE_READ, &inherit,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
  const Handle out{CreateFileW(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, CREATE_NEW,
                               FILE_ATTRIBUTE_NORMAL, nullptr)};
  if (!in.ok() || !out.ok()) { throw std::runtime_error("cannot open child stdin/log"); }
  // The job outlives the child's run; closing it (normally after the child has
  // exited, or when this process dies) kills anything still in it.
  bench_host::MemoryJob job;
  if (!job.create(cap_bytes == 0U ? ~std::size_t{0} >> 1U : cap_bytes, true)) {
    throw std::runtime_error("cannot create the DuckDB job object");
  }
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = in.h;
  si.hStdOutput = out.h;
  si.hStdError = out.h;
  PROCESS_INFORMATION pi{};
  std::wstring command = L"\"" + exe.wstring() + L"\"" + args;
  if (CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                     CREATE_SUSPENDED | CREATE_NO_WINDOW | HIGH_PRIORITY_CLASS, nullptr, nullptr, &si, &pi) == 0) {
    throw std::runtime_error("cannot start " + exe.string());
  }
  const Handle process{pi.hProcess};
  const Handle thread{pi.hThread};
  const auto kill = [&](const char* why) {
    TerminateProcess(process.h, 1U);
    WaitForSingleObject(process.h, INFINITE);
    throw std::runtime_error(why);
  };
  if (!job.assign(process.h)) { kill("cannot place DuckDB in its job"); }
  PROCESS_POWER_THROTTLING_STATE power{};
  power.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
  power.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
  power.StateMask = 0U;
  if (SetProcessInformation(process.h, ProcessPowerThrottling, &power, sizeof(power)) == 0) {
    kill("cannot disable power throttling for DuckDB");
  }
  if (mask != 0U && SetProcessAffinityMask(process.h, static_cast<DWORD_PTR>(mask)) == 0) {
    kill("cannot set DuckDB affinity");
  }

  Launch result;
  std::atomic<double> peak{0.0};
  std::atomic<bool> ac{true};
  {
    // Declared after `process`, so it is joined before the handle closes.
    const std::jthread sampler([&peak, &ac, h = process.h](const std::stop_token stop) {
      while (!stop.stop_requested()) {
        PROCESS_MEMORY_COUNTERS c{};
        if (GetProcessMemoryInfo(h, &c, sizeof(c)) != 0) {
          const double now = mib(c.WorkingSetSize);
          if (now > peak.load(std::memory_order_relaxed)) { peak.store(now, std::memory_order_relaxed); }
        }
        if (bench_host::ac_line_status() != 1) { ac.store(false, std::memory_order_relaxed); }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
    });
    const auto start = std::chrono::steady_clock::now();
    if (ResumeThread(thread.h) == static_cast<DWORD>(-1)) { kill("cannot resume DuckDB"); }
    WaitForSingleObject(process.h, INFINITE);
    result.process_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  }
  PROCESS_MEMORY_COUNTERS c{};
  if (GetProcessMemoryInfo(process.h, &c, sizeof(c)) == 0) { throw std::runtime_error("no DuckDB memory counters"); }
  result.peak_mib = mib(c.PeakWorkingSetSize);
  result.peak_commit_mib = mib(c.PeakPagefileUsage);
  result.peak_sampled_mib = std::max(peak.load(), mib(c.WorkingSetSize));
  FILETIME created{}, exited{}, kernel{}, user{};
  if (GetProcessTimes(process.h, &created, &exited, &kernel, &user) == 0) {
    throw std::runtime_error("no DuckDB process times");
  }
  const auto ticks = [](const FILETIME& f) {
    return (static_cast<std::uint64_t>(f.dwHighDateTime) << 32U) | f.dwLowDateTime;
  };
  result.cpu_ms = static_cast<double>(ticks(kernel) + ticks(user)) / 1e4;  // 100 ns ticks
  result.ac_steady = ac.load() && bench_host::ac_line_status() == 1;
  DWORD code = 0U;
  if (GetExitCodeProcess(process.h, &code) == 0) { throw std::runtime_error("no DuckDB exit code"); }
  result.exit_code = code;
  return result;
}
#endif

}  // namespace ter::duckdb_root
