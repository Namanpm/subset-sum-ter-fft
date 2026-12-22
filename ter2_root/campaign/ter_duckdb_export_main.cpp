// Phase 2b exporter (untimed).  Writes the three family lists of the selected
// Phase 2 microproblems as exact-integer CSV for DuckDB, plus manifest.txt.
//   ter_duckdb_export --snapshot=PATH --out-dir=NEW_DIR [--cells=K | --smoke [--plant]]
// --cells=K (8, 16, 32 or 64; default 64): phase2::select_strata, the same
// declared selection as ter_arwlf_parallel_baselines_bench --cells=K, so both
// harnesses time identical inputs; every s-band and t-band is equally
// represented, and the manifest records its mean cost next to the whole-root
// mean.  --smoke: the n=72 anchor and the same 24 cells as the Phase 2 smoke.
// --plant (with --smoke only) plants one positive triple to prove the join
// finds a real triple; the manifest records plant=1.
// Each table is <name>.csv with one row per original posting (duplicates keep
// their own EntryId) and the packed key p of ter_duckdb_root.hpp.  The manifest
// records the SHA-256 of every table and the dataset id over them; it is
// written last, so a directory without it is an incomplete export.
#include "ter_duckdb_root.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string_view>

namespace {
namespace d = ter::duckdb_root;
namespace rg = ter::root_generalization;
namespace mr8 = ter::microreport8;
namespace ap = ter::arwlf_parallel;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

struct Args {
  std::string snapshot, out_dir;
  std::uint32_t cells = 64U;
  bool smoke = false, cells_given = false, plant = false;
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
    if (key == "--snapshot") { a.snapshot = val; }
    else if (key == "--out-dir") { a.out_dir = val; }
    else if (key == "--cells") { a.cells = d::number<std::uint32_t>(val); a.cells_given = true; }
    else if (arg == "--smoke") { a.smoke = true; }
    else if (arg == "--plant") { a.plant = true; }
    else { throw std::invalid_argument("invalid option " + arg); }
  }
  if (a.plant && !a.smoke) { throw std::invalid_argument("--plant needs --smoke"); }
  if (a.smoke) {
    if (a.cells_given) { throw std::invalid_argument("--smoke fixes the 24 smoke cells; drop --cells"); }
    a.cells = d::kSmokeCells;
  }
  if (a.snapshot.empty() || a.out_dir.empty()) { throw std::invalid_argument("expected --snapshot and --out-dir"); }
  if (fs::exists(a.out_dir)) { throw std::invalid_argument("--out-dir must not exist"); }
  return a;
}

// Buffered CSV of unsigned integers; every value is printed exactly (to_chars).
class Csv {
 public:
  Csv(const fs::path& path, const std::string_view header) : out_(path, std::ios::binary | std::ios::trunc) {
    if (!out_) { throw std::runtime_error("cannot create " + path.string()); }
    buf_.append(header);
    buf_.push_back('\n');
  }
  Csv& add(const std::uint64_t value) {
    std::array<char, 24> tmp{};
    const auto r = std::to_chars(tmp.data(), tmp.data() + tmp.size(), value);
    if (!line_empty_) { buf_.push_back(','); }
    buf_.append(tmp.data(), r.ptr);
    line_empty_ = false;
    return *this;
  }
  void end_row() {
    buf_.push_back('\n');
    line_empty_ = true;
    ++rows_;
    if (buf_.size() >= (std::size_t{1} << 20U)) { flush(); }
  }
  std::uint64_t close() {
    flush();
    out_.close();
    if (!out_) { throw std::runtime_error("CSV write failed"); }
    return rows_;
  }

 private:
  void flush() {
    out_.write(buf_.data(), static_cast<std::streamsize>(buf_.size()));
    if (!out_) { throw std::runtime_error("CSV write failed"); }
    buf_.clear();
  }
  std::ofstream out_;
  std::string buf_;
  std::uint64_t rows_ = 0U;
  bool line_empty_ = true;
};

using Families = std::array<std::vector<mr8::Posting>, rg::kFamilies>;

// One row per original posting: duplicates of a value keep their own EntryId.
std::uint64_t export_list(const fs::path& path, const Families& families, const ter::a64::FamilyKeys& keys,
                          const std::size_t list, const std::array<bool, rg::kFamilies>& wanted) {
  Csv csv(path, "fam,id,p");
  for (std::uint32_t f = 0U; f < rg::kFamilies; ++f) {
    if (!wanted[f]) { continue; }
    const auto& postings = families[f];
    for (std::size_t i = 0U; i < postings.size(); ++i) {
      csv.add(f).add(postings[i].id).add(d::packed(keys, list, f, i)).end_row();
    }
  }
  return csv.close();
}

int run(const Args& a) {
  const auto start = Clock::now();
  const auto w = d::load(a.snapshot, a.smoke, a.cells, a.plant);
  const auto loaded = Clock::now();
  const mr8::Dataset& data = *w->work->data;
  const auto& keys = w->keys;
  const fs::path out(a.out_dir);
  fs::create_directories(out);

  std::array<bool, rg::kFamilies> want_q{}, want_x{}, want_y{};
  std::uint64_t pairs = 0U;
  Csv cells(out / "cells.csv", "cell,s,t,u,kappa");
  for (const std::uint32_t id : w->cells) {
    const std::uint32_t s = id / rg::kFamilies, t = id % rg::kFamilies;
    const std::uint32_t u = (s + t) & (rg::kFamilies - 1U), kappa = (s + t) >> mr8::kSplitBits;
    want_q[s] = want_x[t] = want_y[u] = true;
    pairs += static_cast<std::uint64_t>(data.q_family[s].size()) * data.x_family[t].size();
    cells.add(id).add(s).add(t).add(u).add(kappa).end_row();
  }
  static_cast<void>(cells.close());
  const std::uint64_t q_rows = export_list(out / "q.csv", data.q_family, keys, 0U, want_q);
  const std::uint64_t x_rows = export_list(out / "x.csv", data.x_family, keys, 1U, want_x);
  const std::uint64_t y_rows = export_list(out / "y.csv", data.y_family, keys, 2U, want_y);

  // The Phase 2 cost proxy |Q_s| x nonempty Y_u leaves, sample against whole root.
  const auto stats = ap::family_stats(keys);
  double total = 0.0, selected = 0.0;
  for (std::uint32_t i = 0U; i < rg::kFamilies * rg::kFamilies; ++i) {
    const std::uint32_t s = i / rg::kFamilies, t = i % rg::kFamilies;
    const double cost = static_cast<double>(data.q_family[s].size()) * stats.y_leaves[(s + t) & (rg::kFamilies - 1U)];
    total += cost;
    if (w->index.active(s, t)) { selected += cost; }
  }
  const std::string kind = d::sample_kind(a.smoke, a.cells);
  std::array<std::string, 4> hashes;
  for (std::size_t i = 0U; i < d::kTables.size(); ++i) {
    hashes[i] = d::sha256_file((out / (std::string(d::kTables[i]) + ".csv")).string());
  }
  const fs::path tmp = out / "manifest.tmp";
  {
    std::ofstream m(tmp, std::ios::binary | std::ios::trunc);
    m << "format=" << d::kFormat << '\n'
      << "root=" << (a.smoke ? "n72_anchor" : "n108_s0x1001_a0") << '\n'
      << "snapshot=" << fs::absolute(a.snapshot).generic_string() << '\n'
      << "snapshot_sha256=" << w->sha256 << '\n'
      << "n=" << w->work->n << '\n'
      << "root_seed=" << d::hex(w->work->seed) << '\n'
      << "Q=" << keys.full_bits << '\n' << "F=" << keys.fast_bits << '\n'
      << "W=" << keys.residual_bits << '\n' << "H=" << keys.hi_bits << '\n'
      << "sample_kind=" << kind << '\n'
      << "sample_seed=" << d::hex(ter::phase2::sample_seed) << '\n'
      << "sample_rule=splitmix64_block8_v1\n"
      << "plant=" << (a.plant ? 1 : 0) << '\n'
      << "plant_cell=" << (a.plant ? w->plant_cell : 0U) << '\n'
      << "plant_seed=" << (a.plant ? d::hex(d::kPlantSeed) : std::string("0x0")) << '\n'
      << "cells_sha256=" << hashes[0] << '\n' << "q_sha256=" << hashes[1] << '\n'
      << "x_sha256=" << hashes[2] << '\n' << "y_sha256=" << hashes[3] << '\n'
      << "dataset_sha256=" << d::dataset_id(hashes, a.plant) << '\n'
      << "sample_size=" << a.cells << '\n'
      << "cells=" << d::join_ids(w->cells) << '\n'
      << "q_rows=" << q_rows << '\n' << "x_rows=" << x_rows << '\n' << "y_rows=" << y_rows << '\n'
      << "logical_pairs=" << pairs << '\n'
      << "sample_mean_cost=" << d::fixed(selected / a.cells, 6) << '\n'
      << "whole_mean_cost=" << d::fixed(total / 4096.0, 6) << '\n'
      << "export_git_commit=" << TER_CONFIGURE_TIME_COMMIT << '\n'
      << "export_git_dirty_at_configure=" << TER_CONFIGURE_TIME_DIRTY << '\n'
      << "export_build=" << TER_PHASE2B_BUILD << '\n'
      << "export_executable_sha256=" << d::executable_sha256() << '\n'
      << "exported_utc=" << d::utc_now() << '\n'
      << "snapshot_load_ms="
      << d::fixed(std::chrono::duration<double, std::milli>(loaded - start).count(), 3) << '\n';
    m.close();
    if (!m) { throw std::runtime_error("manifest write failed"); }
  }
  fs::rename(tmp, out / "manifest.txt");
  std::cout << "exported " << w->cells.size() << " cells (" << kind << "): q " << q_rows << ", x " << x_rows
            << ", y " << y_rows << " rows, " << pairs << " logical pairs -> " << out.generic_string() << '\n';
  return 0;
}
}  // namespace

int main(int argc, char** argv) try {
  return run(parse(argc, argv));
} catch (const std::invalid_argument& e) {
  std::cerr << "Refused: " << e.what() << '\n';
  return 2;
} catch (const std::exception& e) {
  std::cerr << "Failed: " << e.what() << '\n';
  return 6;
}
