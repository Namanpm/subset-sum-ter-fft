// Phase 2b runner.  Launches the installed DuckDB CLI on one ter_duckdb_export
// directory and writes one JSONL row per (repeat, thread group):
//   ter_duckdb_root_bench --export-dir=DIR --out=OUT.jsonl --run=ID [--duckdb=PATH]
//       [--threads=1,8,24] [--repeats=3] [--shuffle=SEED] [--memory-limit-mib=16384]
//       [--resume]
// Without --duckdb the executable is detected: PATH, then the single WinGet
// package DuckDB.cli_*, then the WinGet Links folder.  Nothing is installed.
//
// Inputs.  Before every run the four tables are hashed and must equal the
// manifest (ter_duckdb_root::verify_export), and DuckDB's loaded row counts
// must equal the manifest's, so a changed or truncated table cannot be timed.
//
// Timing.  DuckDB's own .timer reports each statement.  load_ms is the four
// CSV -> table statements, wall_ms the join alone (CREATE TABLE out AS ...,
// i.e. the triples materialized in DuckDB memory), export_ms the COPY of the
// triples to CSV for the checker, process_ms the whole CLI process and
// process_cpu_ms its user + kernel time over all threads.  The native Phase 2
// backends run the frozen authority stages (low-32 quotient, residue,
// structural) inside their timed calls; DuckDB's wall_ms does not.  The
// checker times that authority replay of DuckDB's triples separately
// (authority_replay_ms), so both the join-only and the complete cost are
// reported ("timing_scope":"join_only").
//
// Exactness.  Rows carry "exact":null and "check":"pending".  A run counts only
// after ter_duckdb_root_check reproduces the frozen ARWLF digest and witness
// multiset from its triples file.  A DuckDB error is recorded as Failed (or
// ResourceLimit for an out-of-memory error) and stops the campaign: choosing a
// smaller declared sample (--cells) is the author's decision.
//
// Placement and limits.  The child runs at HIGH priority, without power
// throttling, with the process affinity of the Phase 2 CPU group (CPU 13; the
// 8 P-cores; all 24); DuckDB's worker threads are not pinned individually.
// It runs in a job that caps its committed memory at --memory-limit-mib (an
// allocation past it fails) and kills it if this runner dies; DuckDB's own
// memory_limit is 80% of that cap (DuckDB's default ratio to physical memory),
// since its buffer manager does not bound every allocation.  Spilling to disk
// is disabled (temp_directory '').  AC power is sampled every 10 ms during each
// run.  Under bench_guard.ps1 the executable must be named duckdb.exe to match
// the guard's benchmark pattern, so --duckdb refuses any other name.
//
// --resume continues an interrupted campaign: the existing rows must come from
// this binary, export, DuckDB build and settings, all Completed and in run
// order; the remaining runs follow in the same shuffled order. Each resume
// gets a fresh directory, even if a previous retry completed no new rows.
#include "ter_duckdb_root.hpp"
#include "ter_bench_host.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <numeric>
#include <random>
#include <string_view>

namespace {
namespace d = ter::duckdb_root;
namespace host = ter::bench_host;
namespace ap = ter::arwlf_parallel;
namespace fs = std::filesystem;

struct Args {
  std::string export_dir, out, run, duckdb;
  std::vector<std::uint32_t> threads{1U, 8U, 24U};
  std::uint32_t repeats = 3U;
  std::optional<std::uint64_t> shuffle;
  std::uint32_t memory_mib = 16384U;
  bool resume = false;
};

Args parse(const int argc, char** const argv) {
  Args a;
  std::vector<std::string> seen;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    const auto eq = arg.find('=');
    const std::string key = arg.substr(0, eq);
    const std::string val = eq == std::string::npos ? std::string{} : arg.substr(eq + 1U);
    if (std::find(seen.begin(), seen.end(), key) != seen.end()) { throw std::invalid_argument("duplicate option " + key); }
    seen.push_back(key);
    if (key == "--export-dir") { a.export_dir = val; }
    else if (key == "--out") { a.out = val; }
    else if (key == "--run") { a.run = val; }
    else if (key == "--duckdb") { a.duckdb = val; }
    else if (key == "--repeats") { a.repeats = d::number<std::uint32_t>(val); }
    else if (key == "--shuffle") { a.shuffle = d::number<std::uint64_t>(val); }
    else if (key == "--memory-limit-mib") { a.memory_mib = d::number<std::uint32_t>(val); }
    else if (arg == "--resume") { a.resume = true; }
    else if (key == "--threads") {
      a.threads.clear();
      if (val.empty() || val.back() == ',') { throw std::invalid_argument("bad --threads"); }
      for (const std::uint32_t n : d::parse_ids(val)) {
        if (n != 1U && n != 8U && n != 24U) { throw std::invalid_argument("threads must be 1, 8 or 24"); }
        if (std::find(a.threads.begin(), a.threads.end(), n) != a.threads.end()) {
          throw std::invalid_argument("duplicate threads");
        }
        a.threads.push_back(n);
      }
    } else { throw std::invalid_argument("invalid option " + arg); }
  }
  if (a.export_dir.empty() || a.out.empty() || a.run.empty() || a.repeats == 0U || a.memory_mib == 0U ||
      a.run.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-.") != std::string::npos) {
    throw std::invalid_argument("expected export dir, output, run ID and positive limits");
  }
  if (a.resume ? !fs::is_directory(a.out + ".work") : fs::exists(a.out) || fs::exists(a.out + ".work")) {
    throw std::invalid_argument(a.resume ? "--resume needs the existing <out>.work"
                                         : "output or <out>.work exists; pass --resume to continue it");
  }
  return a;
}

#if defined(_WIN32)
class Output {
 public:
  explicit Output(const Args& a) {
    if (!a.resume) { return; }
    // Claim the only writer before reading the prefix. An interruption before
    // row zero can leave just the work directory, so allow an empty prefix.
    h_ = CreateFileA(a.out.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                     FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h_ == INVALID_HANDLE_VALUE) { throw std::runtime_error("cannot open JSONL for resume"); }
  }
  Output(const Output&) = delete;
  Output& operator=(const Output&) = delete;
  ~Output() {
    if (h_ != INVALID_HANDLE_VALUE) { CloseHandle(h_); }
  }
  // New campaigns create the file exclusively on the first row.
  void append(const std::string& path, const std::string& line) {
    if (h_ == INVALID_HANDLE_VALUE) {
      h_ = CreateFileA(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW,
                       FILE_ATTRIBUTE_NORMAL, nullptr);
      if (h_ == INVALID_HANDLE_VALUE) { throw std::runtime_error("cannot open JSONL"); }
    }
    const std::string text = line + "\n";
    DWORD written = 0U;
    if (text.size() > 0xFFFFFFFFULL ||
        WriteFile(h_, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) == 0 ||
        written != text.size() || FlushFileBuffers(h_) == 0) {
      throw std::runtime_error("cannot write JSONL");
    }
  }

 private:
  HANDLE h_ = INVALID_HANDLE_VALUE;
};
#endif

std::string script(const fs::path& dir, const fs::path& triples, const std::uint32_t threads,
                   const std::uint32_t duckdb_mib, const std::array<std::uint64_t, 4>& rows, const std::string& query) {
  std::string checks;
  for (std::size_t i = 0; i < rows.size(); ++i) {
    checks += "SELECT CASE WHEN count(*) = " + std::to_string(rows[i]) + " THEN count(*) ELSE error('" +
              d::kTables[i] + " row count mismatch') END FROM " + d::kTables[i] + ";\n";
  }
  return ".bail on\n.headers off\n.mode list\n"
         "SET threads = " + std::to_string(threads) + ";\n"
         "SET memory_limit = '" + std::to_string(duckdb_mib) + "MiB';\n"
         "SET temp_directory = '';\n"
         "SET preserve_insertion_order = false;\n"
         "SET enable_progress_bar = false;\n"
         ".timer on\n.print @load\n" + d::load_sql(dir) +
         ".timer off\n.print @inputs\n" + checks +
         ".print @settings\n"
         "SELECT current_setting('threads'), current_setting('memory_limit'), "
         "current_setting('temp_directory'), current_setting('preserve_insertion_order');\n"
         "SELECT CASE WHEN current_setting('threads') = " + std::to_string(threads) +
         " AND current_setting('temp_directory') = '' AND NOT current_setting('preserve_insertion_order')"
         " THEN true ELSE error('unexpected DuckDB settings') END;\n"
         ".print @plan\nEXPLAIN (FORMAT JSON) " + query + "\n"
         ".print @query\n.timer on\n" + query + "\n"
         ".print @export\nCOPY out TO " + d::sql_path(triples) + " (FORMAT csv, HEADER false);\n"
         ".timer off\n.print @count\nSELECT count(*) FROM out;\n.print @end\n";
}

struct Times {
  double load_ms = 0.0, query_ms = 0.0, export_ms = 0.0;
  std::uint64_t triples = 0;
};

// Reads DuckDB's .timer lines per marked section; any surprise is an error.
Times parse_log(const fs::path& log) {
  std::ifstream in(log, std::ios::binary);
  std::string section, line;
  std::array<std::vector<double>, 3> real;  // @load, @query, @export
  std::optional<std::uint64_t> triples;
  bool ended = false;
  const std::string timer = "Run Time (s): real ";
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') { line.pop_back(); }
    if (!line.empty() && line.front() == '@') {
      section = line;
      ended = ended || line == "@end";
      continue;
    }
    if (line.rfind(timer, 0) == 0) {
      const char* const first = line.data() + timer.size();
      double seconds = 0.0;
      const auto r = std::from_chars(first, line.data() + line.size(), seconds);
      if (r.ec != std::errc{}) { throw std::runtime_error("unreadable timer line: " + line); }
      const std::size_t slot = section == "@load" ? 0U : section == "@query" ? 1U : section == "@export" ? 2U : 3U;
      if (slot == 3U) { throw std::runtime_error("timer line outside a timed section"); }
      real[slot].push_back(seconds * 1000.0);
    } else if (section == "@count" && !triples) {
      triples = d::number<std::uint64_t>(line);
    }
  }
  if (in.bad() || !ended || !triples || real[0].size() != 4U || real[1].size() != 1U || real[2].size() != 1U) {
    throw std::runtime_error("DuckDB log lacks the expected timer lines or counts");
  }
  return {std::accumulate(real[0].begin(), real[0].end(), 0.0), real[1][0], real[2][0], *triples};
}

// --resume: the number of runs already recorded.  Every row must carry the
// identity fields, be Completed, and follow the run order (repeat, position).
std::uint64_t completed_runs(const Args& a,
                             const std::vector<std::pair<std::string, std::string>>& identity) {
  std::ifstream in(a.out, std::ios::binary);
  if (!in) { throw std::invalid_argument("cannot read output to resume"); }
  const auto per_repeat = a.threads.size();
  std::mt19937_64 rng(a.shuffle.value_or(0U));
  std::vector<std::uint32_t> order;
  std::uint64_t runs = 0U;
  for (std::string line; std::getline(in, line);) {
    if (!line.empty() && line.back() == '\r') { line.pop_back(); }
    if (in.eof() || line.empty() || line.front() != '{' || line.back() != '}') {
      throw std::invalid_argument("incomplete JSONL row; refusing to resume");
    }
    if (runs % per_repeat == 0U) { order = d::repeat_order(a.threads, rng, a.shuffle.has_value()); }
    for (const auto& [key, value] : identity) {
      if (d::field(line, key) != value) { throw std::invalid_argument("row " + std::to_string(runs) + " differs in " + key); }
    }
    if (d::field(line, "status") != "Completed") {
      throw std::invalid_argument("row " + std::to_string(runs) + " did not complete; start a new campaign");
    }
    const auto path = d::field(line, "triples_path");
    if (!path || d::field(line, "triples_sha256") != d::sha256_file(*path)) {
      throw std::invalid_argument("invalid triples on resume");
    }
    if (d::field(line, "threads") != std::to_string(order[runs % per_repeat]) ||
        d::field(line, "repeat") != std::to_string(runs / per_repeat) ||
        d::field(line, "position") != std::to_string(runs % per_repeat)) {
      throw std::invalid_argument("row " + std::to_string(runs) + " out of run order");
    }
    ++runs;
  }
  if (in.bad()) { throw std::runtime_error("cannot read output to resume"); }
  if (runs >= per_repeat * a.repeats) { throw std::invalid_argument("all runs already complete"); }
  return runs;
}

int campaign(const Args& a) {
#if defined(_WIN32)
  const d::Manifest m = d::read_manifest(a.export_dir);
  const auto w_bits = d::number<std::uint32_t>(d::need(m, "W"));
  const auto h_bits = d::number<std::uint32_t>(d::need(m, "H"));
  if (w_bits < 19U || w_bits > 58U || h_bits > 5U) { throw std::invalid_argument("manifest W/H out of range"); }
  const auto cells = d::parse_ids(d::need(m, "cells"));
  if (cells.size() != d::number<std::uint32_t>(d::need(m, "sample_size"))) {
    throw std::invalid_argument("manifest cell count mismatch");
  }
  const std::array<std::uint64_t, 4> rows{cells.size(), d::number<std::uint64_t>(d::need(m, "q_rows")),
                                          d::number<std::uint64_t>(d::need(m, "x_rows")),
                                          d::number<std::uint64_t>(d::need(m, "y_rows"))};
  const std::string dataset = d::verify_export(a.export_dir, m);
  if (std::string_view(TER_PHASE2B_BUILD) != "Release" || host::ac_line_status() != 1) {
    std::cerr << "HostNotApplicable: Release build and AC power required\n";
    return 5;
  }
  const auto classes = ap::cpu_classes();
  std::map<std::uint32_t, std::uintptr_t> masks;
  for (const std::uint32_t n : a.threads) {
    std::vector<int> cpus;
    try {
      cpus = ter::phase2::pins(classes, n);
    } catch (const std::invalid_argument& e) {
      std::cerr << "HostNotApplicable: " << e.what() << '\n';
      return 5;
    }
    std::uintptr_t mask = 0U;
    for (const int cpu : cpus) {
      if (cpu < 0 || cpu >= 64) { throw std::runtime_error("CPU outside group 0"); }
      mask |= std::uintptr_t{1} << static_cast<unsigned>(cpu);
    }
    masks.emplace(n, mask);
  }
  const fs::path dir = fs::absolute(a.export_dir);
  fs::path work = fs::absolute(a.out + ".work");
  const fs::path duckdb = d::find_duckdb(a.duckdb);
  const std::size_t cap_bytes = std::size_t{a.memory_mib} << 20U;
  const auto duckdb_mib = static_cast<std::uint32_t>(std::uint64_t{a.memory_mib} * 4U / 5U);
  std::string thread_set;
  for (const auto n : a.threads) { thread_set += (thread_set.empty() ? "" : ",") + std::to_string(n); }
  const std::string exe_sha = d::executable_sha256();

  const std::string query = d::query_sql(w_bits, h_bits);
  const std::string sql_sha = d::sha256_bytes(query);
  Output out(a);
  if (a.resume) {
    // Exclusive creation avoids collisions with interrupted runs and failed resume attempts.
    for (std::uint64_t i = 1U;; ++i) {
      const auto attempt = work / ("resume_" + std::to_string(i));
      if (fs::create_directory(attempt)) {
        work = attempt;
        break;
      }
    }
  } else if (!fs::create_directories(work)) {
    throw std::invalid_argument("work directory already exists");
  }
  const fs::path version_log = work / "duckdb_version.txt";
  const d::Launch version_run = d::launch(duckdb, L" --version", {}, version_log, 0U, cap_bytes);
  std::string version;
  {
    std::ifstream v(version_log);
    std::getline(v, version);
    if (!version.empty() && version.back() == '\r') { version.pop_back(); }
  }
  if (version_run.exit_code != 0U || version.empty()) { throw std::runtime_error("duckdb --version failed"); }
  const std::uint64_t first = a.resume ? completed_runs(a, {
          {"sql_sha256", sql_sha}, {"run_id", a.run}, {"dataset_sha256", dataset}, {"executable_sha256", exe_sha},
          {"order", a.shuffle ? "shuffled" : "given"}, {"spill", "disabled"}, {"timing_scope", "join_only"},
          {"memory_limit_mib", std::to_string(a.memory_mib)},
          {"process_commit_cap_mib", std::to_string(a.memory_mib)}, {"duckdb_memory_limit_mib", std::to_string(duckdb_mib)},
          {"duckdb_path", duckdb.generic_string()}, {"duckdb_version", version},
          {"order_seed", a.shuffle ? std::to_string(*a.shuffle) : "-1"},
          {"thread_set", thread_set},
          {"repeats_planned", std::to_string(a.repeats)}}) : 0U;

  const std::string selection = "[" + d::need(m, "cells") + "]";
  d::Json base;
  base.str("run_id", a.run).str("root", d::need(m, "root")).str("root_seed", d::need(m, "root_seed"))
      .raw("n", d::need(m, "n")).raw("Q", d::need(m, "Q")).raw("F", d::need(m, "F"))
      .raw("W", d::need(m, "W")).raw("H", d::need(m, "H"))
      .str("snapshot_sha256", d::need(m, "snapshot_sha256")).str("sample_kind", d::need(m, "sample_kind"))
      .str("sample_seed", d::need(m, "sample_seed")).str("sample_rule", d::need(m, "sample_rule"))
      .raw("sample_size", d::need(m, "sample_size")).raw("sample_cells", selection)
      .str("sample_id", d::need(m, "snapshot_sha256") + "/" + d::need(m, "sample_seed") + "/" + selection)
      .flag("planted", d::planted(m)).str("dataset_sha256", dataset).str("export_format", d::kFormat)
      .raw("sample_mean_cost", d::need(m, "sample_mean_cost")).raw("whole_mean_cost", d::need(m, "whole_mean_cost"))
      .raw("logical_pairs", d::need(m, "logical_pairs")).str("export_dir", dir.generic_string())
      .str("export_git_commit", d::need(m, "export_git_commit"))
      .str("git_commit", TER_CONFIGURE_TIME_COMMIT).i64("git_dirty_at_configure", TER_CONFIGURE_TIME_DIRTY)
      .str("executable_sha256", exe_sha).str("compiler", d::compiler()).str("build", TER_PHASE2B_BUILD)
      .str("duckdb_path", duckdb.generic_string()).str("duckdb_version", version)
      .u64("p_processors", classes.performance.size()).u64("e_processors", classes.efficiency.size())
      .num("physical_ram_mib", d::physical_ram_mib(), 0).u64("memory_limit_mib", a.memory_mib)
      .u64("process_commit_cap_mib", a.memory_mib).u64("duckdb_memory_limit_mib", duckdb_mib)
      .str("spill", "disabled").str("order", a.shuffle ? "shuffled" : "given")
      .raw("order_seed", a.shuffle ? std::to_string(*a.shuffle) : "-1")
      .str("thread_set", thread_set).u64("repeats_planned", a.repeats).u64("session_first_run", first)
      .str("timing_scope", "join_only").str("sql_sha256", sql_sha);

  std::mt19937_64 rng(a.shuffle.value_or(0U));
  for (std::uint32_t rep = 0U; rep < a.repeats; ++rep) {
    const auto order = d::repeat_order(a.threads, rng, a.shuffle.has_value());
    for (std::size_t pos = 0U; pos < order.size(); ++pos) {
      if (std::uint64_t{rep} * order.size() + pos < first) { continue; }  // recorded by an earlier session
      const auto n = order[pos];
      const auto mask = masks.at(n);
      const std::string tag = "r" + std::to_string(rep) + "_t" + std::to_string(n);
      const fs::path sql = work / ("run_" + tag + ".sql");
      const fs::path log = work / ("run_" + tag + ".log");
      const fs::path triples = work / ("triples_" + tag + ".csv");
      {
        std::ofstream s(sql, std::ios::binary | std::ios::trunc);
        s << script(dir, triples, n, duckdb_mib, rows, query);
        s.close();
        if (!s) { throw std::runtime_error("cannot write " + sql.string()); }
      }
      if (d::verify_export(a.export_dir, m) != dataset) { throw std::runtime_error("export changed"); }
      if (host::ac_line_status() != 1) { throw std::runtime_error("AC lost"); }
      const d::Launch run = d::launch(duckdb, L"", sql, log, mask, cap_bytes);
      std::string cpu_list;
      for (unsigned cpu = 0U; cpu < 64U; ++cpu) {
        if (((mask >> cpu) & 1U) != 0U) { cpu_list += (cpu_list.empty() ? "" : ",") + std::to_string(cpu); }
      }
      auto row = base;
      row.u64("repeat", rep).u64("position", pos).str("utc", d::utc_now()).i64("ac_start", 1)
          .flag("ac_steady", run.ac_steady)
          .str("config", "duckdb:" + std::to_string(n) + (n == 24U ? ":all" : ":p")).str("backend", "duckdb")
          .str("mode", "triples").str("reference", "frozen_arwlf").u64("threads", n)
          .str("cpus", n == 24U ? "all" : "p").raw("process_affinity", "[" + cpu_list + "]")
          .str("priority", "high").str("script_path", sql.generic_string()).str("log_path", log.generic_string());
      if (run.exit_code != 0U || !run.ac_steady) {
        std::ifstream l(log, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(l)), std::istreambuf_iterator<char>());
        const std::string status = !run.ac_steady ? "Failed" :
            text.find("Out of Memory") != std::string::npos ? "ResourceLimit" : "Failed";
        row.str("status", status).raw("exact", "false").str("check", "not_applicable")
            .u64("exit_code", run.exit_code).num("process_ms", run.process_ms, 3)
            .num("process_peak_commit_mib", run.peak_commit_mib, 3);
        out.append(a.out, row.done());
        std::cerr << status << (run.ac_steady ? "" : " (AC lost)") << " (" << tag << "), see "
                  << log.generic_string() << '\n';
        return 4;
      }
      const Times t = parse_log(log);
      row.str("status", "Completed").raw("exact", "null").str("check", "pending")
          .num("wall_ms", t.query_ms, 3).num("load_ms", t.load_ms, 3).num("export_ms", t.export_ms, 3)
          .num("process_ms", run.process_ms, 3).num("process_cpu_ms", run.cpu_ms, 3)
          .num("process_cpu_utilization", run.process_ms > 0.0 ? run.cpu_ms / run.process_ms : 0.0, 3)
          .num("peak_ws_sampled_mib", run.peak_sampled_mib, 3).u64("ws_sample_ms", 10U)
          .num("process_peak_ws_mib", run.peak_mib, 3).num("process_peak_commit_mib", run.peak_commit_mib, 3)
          .u64("triples", t.triples).str("triples_path", triples.generic_string())
          .str("triples_sha256", d::sha256_file(triples.string()));
      out.append(a.out, row.done());
      std::cout << "duckdb T=" << n << " repeat " << rep << ": query " << t.query_ms << " ms, load " << t.load_ms
                << " ms, triples " << t.triples << ", CPU/wall " << (run.process_ms > 0.0 ? run.cpu_ms / run.process_ms : 0.0)
                << ", peak " << run.peak_mib << " MiB\n";
    }
  }
  std::cout << "unchecked until ter_duckdb_root_check passes on " << a.out << '\n';
  return 0;
#else
  static_cast<void>(a);
  throw std::runtime_error("Phase 2b requires Windows");
#endif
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
