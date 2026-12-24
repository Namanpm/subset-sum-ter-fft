#pragma once

// Phase 2b (PHASE_PLANS.txt): DuckDB, a published parallel engine tuned by its
// own authors, runs the exact root join on the Phase 2 sample.  Three programs:
//   ter_duckdb_export      snapshot -> CSV tables + manifest.txt (untimed)
//   ter_duckdb_root_bench  launches the installed duckdb.exe, times load and
//                          query separately, keeps every output triple
//   ter_duckdb_root_check  re-reads the export against the snapshot, replays
//                          the triples through the frozen RootSink and
//                          compares all 14 digest fields and the sorted witness
//                          multiset with frozen ARWLF (K2 cross-check)
//
// Join contract, taken from the frozen code (ter_a64_chqr.cpp build_family_keys,
// ter_hash_join_root.cpp, ter_root_queue_kernels.cpp RootSink::emit_triple):
//   per entry: f = key_lo & 63, k = (key_lo >> 6) mod 2^W, h = key_hi,
//              W = min(Q, 64) - 6, H = Q - min(Q, 64);
//   per selected microproblem (s, t): u = (s + t) & 63, kappa = (s + t) >> 6;
//   (a, b, c) in Q_s x X_t x Y_u matches iff, with S = k_a + k_b + kappa,
//     S mod 2^W == k_c  and  (h_a + h_b + floor(S / 2^W)) mod 2^H == h_c,
//   i.e. q_A + q_B == tau - q_C (mod 2^Q) inside the microproblem.
//   Every matching posting triple is emitted once per original EntryId:
//   nothing is deduplicated.  The authority stages (low-32 quotient, residue,
//   structural) stay in the frozen sink, applied by the checker.
//
// Exported form (format v2): one packed key p = k + h * 2^W per posting, with
// W + H = Q - 6 <= 63.  The two conditions above are together exactly
//   (p_a + p_b + kappa) mod 2^(W+H) == p_c:
// the carry out of the W low bits lands in the high part, and the reduction
// drops the carry out of the H high bits.  p_a + p_b + kappa < 2^64, so DuckDB
// evaluates it in UBIGINT without overflow (DuckDB raises an error, never
// wraps, on integer overflow).

#include "ter_arwlf_campaign.hpp"
#include "ter_phase2_sample.hpp"

#include <array>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace ter::duckdb_root {

namespace rg = ter::root_generalization;
namespace a64 = ter::a64;

inline constexpr const char* kFormat = "ter_duckdb_root_v2";
// The pinned inputs of ter_arwlf_parallel_baselines_bench (smoke / paper).
inline constexpr const char* kSmokeSha256 = "fafbcf18a4af67a307089e3d38a99b77d4437aad4c2dcdc31113054fb20d0914";
inline constexpr const char* kPaperSha256 = "63fc31e837f8d8d9b0385ad111e69c4902198e46fd9e5f4beadd41f4af3ac161";
inline constexpr std::uint32_t kSmokeCells = 24U;  // the Phase 2 --smoke selection
// --plant (smoke only): one positive triple planted by the campaign's
// PlantedTargets into the first selected cell that has work.  The seed is the
// one ter_arwlf_parallel_baselines_tests uses for its n=72 planted positive.
inline constexpr std::uint64_t kPlantSeed = 0xB1A57002ULL;
// The export's tables, in manifest order; each is <name>.csv.
inline constexpr std::array<const char*, 4> kTables{"cells", "q", "x", "y"};

struct Workload {
  std::unique_ptr<rg::Workload> work;
  // Declared after `work`, so it is destroyed first and restores the workload.
  std::unique_ptr<ter::arwlf_campaign::PlantedTargets> plant;
  std::uint32_t plant_cell = 0U;  // flat s * 64 + t; meaningful only when `plant`
  a64::FamilyKeys keys;
  rg::RootIndex index;
  std::vector<std::uint32_t> cells;  // flat s * 64 + t, Phase 2 sample order
  std::string sha256;
  bool smoke = false;
};

// Loads the pinned snapshot (the n=72 anchor when smoke, else the n=108 paper
// root), checks its SHA-256 under a read-sharing handle, builds the frozen full
// keys and selects cells: the Phase 2 smoke prefix (exactly 24) when smoke,
// else phase2::select_strata(sample, cells) with cells in {8, 16, 32, 64}, the
// selection the Phase 2 harness uses for the same --cells.  With `plant`
// (smoke only) one positive triple is planted before the keys and index are
// built, so every later stage sees the planted entry.  Throws
// std::invalid_argument when refused, std::runtime_error when the load fails.
[[nodiscard]] std::unique_ptr<Workload> load(const std::string& snapshot, bool smoke, std::uint32_t cells,
                                             bool plant = false);
// "smoke", "stratified_64" or "stratified_<k>_of_64": the Phase 2 harness's labels.
[[nodiscard]] std::string sample_kind(bool smoke, std::uint32_t cells);

// p = k + h * 2^W (see above).
[[nodiscard]] inline std::uint64_t packed(const a64::FamilyKeys& keys, const std::size_t list,
                                          const std::uint32_t family, const std::size_t i) noexcept {
  return keys.key[list][family][i] | (std::uint64_t{keys.hi[list][family][i]} << keys.residual_bits);
}

[[nodiscard]] std::string sha256_file(const std::string& path);
[[nodiscard]] std::string sha256_bytes(std::string_view bytes);

// manifest.txt: one key=value per line, written last by the exporter.
using Manifest = std::map<std::string, std::string>;
[[nodiscard]] Manifest read_manifest(const std::string& dir);
[[nodiscard]] const std::string& need(const Manifest& manifest, const std::string& key);
[[nodiscard]] std::vector<std::uint32_t> parse_ids(const std::string& list);  // "1,2,3"
[[nodiscard]] std::string join_ids(const std::vector<std::uint32_t>& ids);    // "1,2,3"

// The dataset identity: SHA-256 over the four table hashes and the planting
// state, so planted and unplanted exports of the same cells never share it.
[[nodiscard]] std::string dataset_id(const std::array<std::string, 4>& table_sha256, bool planted);
// Hashes every table file of the export and requires each to equal its
// manifest <table>_sha256, and the manifest dataset_sha256 to equal
// dataset_id(...).  Returns that id.  Throws std::invalid_argument otherwise.
[[nodiscard]] std::string verify_export(const std::string& dir, const Manifest& manifest);
[[nodiscard]] bool planted(const Manifest& manifest);

// SQL of the exact join over tables cells(cell, s, t, u, kappa) and
// q/x/y(fam, id, p), giving (a, b, c) = (Q id, X id, Y id), every match once.
// Throws std::invalid_argument unless W + H <= 63.
[[nodiscard]] std::string join_sql(std::uint32_t w_bits, std::uint32_t h_bits);
// The exact timed statement, including its terminator, for EXPLAIN and campaign identity.
[[nodiscard]] std::string query_sql(std::uint32_t w_bits, std::uint32_t h_bits);
// CREATE TABLE statements reading the four CSV files of `dir`.
[[nodiscard]] std::string load_sql(const std::filesystem::path& dir);
// A single-quoted SQL string literal of the absolute, '/'-separated path.
[[nodiscard]] std::string sql_path(const std::filesystem::path& path);

#if defined(_WIN32)
// The DuckDB CLI: `given` (which must be named duckdb.exe, so bench_guard.ps1
// recognizes the process), else PATH, else the single WinGet DuckDB.cli
// package, else the WinGet Links folder.  Throws std::invalid_argument.
[[nodiscard]] std::filesystem::path find_duckdb(const std::string& given);

struct Launch {
  std::uint32_t exit_code = 0U;
  double process_ms = 0.0;        // wall time from resume to exit
  double cpu_ms = 0.0;            // user + kernel time of the process, all threads
  double peak_sampled_mib = 0.0;  // working set sampled every 10 ms
  double peak_mib = 0.0;          // PeakWorkingSetSize at exit
  double peak_commit_mib = 0.0;   // PeakPagefileUsage at exit
  bool ac_steady = true;          // AC on in every sample
};

// Runs `exe args` with stdin from `input` (NUL when empty) and stdout+stderr to
// the new file `log`.  Before the child runs it is placed in a job that caps
// its committed memory at `cap_bytes` (0: no cap) and kills it when the job
// handle closes (so it cannot outlive this process), its process affinity is
// set to `mask` (0: unchanged), power throttling is disabled and its priority
// class is HIGH.  Throws std::runtime_error when the child cannot be set up.
[[nodiscard]] Launch launch(const std::filesystem::path& exe, const std::wstring& args,
                            const std::filesystem::path& input, const std::filesystem::path& log,
                            std::uintptr_t mask, std::size_t cap_bytes);
#endif

// Same Fisher-Yates stream for the runner, resume and the checker.
[[nodiscard]] std::vector<std::uint32_t> repeat_order(std::vector<std::uint32_t> threads, std::mt19937_64& rng,
                                                     bool shuffle);

// Run identity of one runner row, for the checker's completeness test.
struct RunKey {
  std::uint32_t repeat = 0U;
  std::uint32_t threads = 0U;
  friend bool operator<(const RunKey& a, const RunKey& b) noexcept {
    return a.repeat != b.repeat ? a.repeat < b.repeat : a.threads < b.threads;
  }
  friend bool operator==(const RunKey& a, const RunKey& b) noexcept = default;
};
// Requires `rows` to be exactly {0..repeats-1} x thread_set, each once.
// Throws std::invalid_argument naming the first missing or repeated run.
void require_complete(std::vector<RunKey> rows, const std::vector<std::uint32_t>& thread_set,
                      std::uint32_t repeats);

// The whole string as a decimal integer; throws std::invalid_argument.
template <class T>
[[nodiscard]] T number(const std::string& text) {
  T value{};
  const char* const end = text.data() + text.size();
  const auto parsed = std::from_chars(text.data(), end, value);
  if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != end) {
    throw std::invalid_argument("invalid number '" + text + "'");
  }
  return value;
}

[[nodiscard]] bool digest_equal(const rg::OutputDigest& a, const rg::OutputDigest& b) noexcept;
// Names of the differing fields, empty when equal.
[[nodiscard]] std::vector<std::string> digest_diff(const rg::OutputDigest& a, const rg::OutputDigest& b);
[[nodiscard]] std::string digest_json(const rg::OutputDigest& d);

[[nodiscard]] std::string hex(std::uint64_t value);
[[nodiscard]] std::string fixed(double value, int digits);
[[nodiscard]] std::string utc_now();
[[nodiscard]] std::string compiler();
[[nodiscard]] double physical_ram_mib() noexcept;
// SHA-256 of the running executable ("unavailable" off Windows).
[[nodiscard]] std::string executable_sha256();

// One JSON object, fields in insertion order (the Phase 2 harness's writer).
class Json {
 public:
  Json& str(const std::string& key, const std::string& value);
  Json& u64(const std::string& key, std::uint64_t value) { return raw(key, std::to_string(value)); }
  Json& i64(const std::string& key, std::int64_t value) { return raw(key, std::to_string(value)); }
  Json& num(const std::string& key, double value, int digits) { return raw(key, fixed(value, digits)); }
  Json& flag(const std::string& key, bool value) { return raw(key, value ? "true" : "false"); }
  Json& raw(const std::string& key, const std::string& value);
  [[nodiscard]] std::string done() const { return text_ + "}"; }

 private:
  std::string text_;
};

// Top-level field of one JSONL line written by Json: a string (unescaped) or a
// bare number/literal.  Empty when absent.
[[nodiscard]] std::optional<std::string> field(const std::string& line, const std::string& key);

}  // namespace ter::duckdb_root
