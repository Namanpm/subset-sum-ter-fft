// Phase 2b library tests.  No snapshot needed.
//   1. require_complete: the checker's campaign-completeness rule.
//   2. verify_export / dataset_id: a changed table or planting state is caught.
//   3. join_sql run by the installed DuckDB on synthetic tables, against a
//      brute-force oracle written in the unpacked (k, h) form of the frozen join
//      contract: n=108 geometry (W=58, H=5) and n=72 geometry (W=41, H=0), with
//      the low carry, the high wrap, the 2^63 wrap of the packed sum, kappa,
//      duplicate keys with distinct ids, and near misses in either part.
// Exit 77 (skip) only when DuckDB is not installed; parts 1 and 2 still ran.
#include "ter_duckdb_root.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
namespace d = ter::duckdb_root;
namespace fs = std::filesystem;
using Triple = std::array<std::uint32_t, 3>;

int checks = 0;
void check(const bool ok, const std::string& what) {
  ++checks;
  if (!ok) { throw std::runtime_error("FAILED: " + what); }
}

template <class F>
void refuses(const F& f, const std::string& what) {
  bool refused = false;
  try {
    f();
  } catch (const std::invalid_argument&) {
    refused = true;
  }
  check(refused, what);
}

void test_complete() {
  const std::vector<std::uint32_t> threads{1U, 8U, 24U};
  std::vector<d::RunKey> rows;
  for (std::uint32_t r = 0U; r < 2U; ++r) {
    for (const auto n : {24U, 1U, 8U}) { rows.push_back({r, n}); }
  }
  d::require_complete(rows, threads, 2U);
  check(true, "complete matrix accepted in any order");
  auto missing = rows;
  missing.pop_back();
  refuses([&] { d::require_complete(missing, threads, 2U); }, "missing run refused");
  auto repeated = rows;
  repeated.back() = repeated.front();
  refuses([&] { d::require_complete(repeated, threads, 2U); }, "repeated run refused");
  auto extra = rows;
  extra.push_back({2U, 1U});
  refuses([&] { d::require_complete(extra, threads, 2U); }, "extra repeat refused");
  refuses([&] { d::require_complete(rows, {1U, 8U}, 2U); }, "foreign thread count refused");
  refuses([&] { d::require_complete(rows, {1U, 1U}, 2U); }, "repeated thread set refused");
}

void write(const fs::path& path, const std::string& text) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << text;
  out.close();
  if (!out) { throw std::runtime_error("cannot write " + path.string()); }
}

void test_verify(const fs::path& dir) {
  fs::create_directories(dir);
  const std::array<std::string, 4> text{"cell,s,t,u,kappa\n65,1,1,2,0\n", "fam,id,p\n1,0,5\n", "fam,id,p\n1,3,7\n",
                                        "fam,id,p\n2,9,12\n"};
  std::array<std::string, 4> hashes;
  d::Manifest m;
  for (std::size_t i = 0U; i < d::kTables.size(); ++i) {
    write(dir / (std::string(d::kTables[i]) + ".csv"), text[i]);
    hashes[i] = d::sha256_bytes(text[i]);
    m[std::string(d::kTables[i]) + "_sha256"] = hashes[i];
  }
  m["plant"] = "0";
  m["dataset_sha256"] = d::dataset_id(hashes, false);
  check(d::verify_export(dir.string(), m) == m["dataset_sha256"], "intact export verifies");
  check(d::dataset_id(hashes, true) != d::dataset_id(hashes, false), "planting state is part of the dataset id");
  write(dir / "y.csv", "fam,id,p\n2,9,13\n");
  refuses([&] { static_cast<void>(d::verify_export(dir.string(), m)); }, "changed table refused");
  write(dir / "y.csv", text[3]);
  m["plant"] = "1";
  refuses([&] { static_cast<void>(d::verify_export(dir.string(), m)); }, "changed planting state refused");
}

struct Entry {
  std::uint32_t fam, id;
  std::uint64_t k, h;
};

// Synthetic lists for one geometry, with deliberate boundary keys.
struct Tables {
  std::uint32_t w, h;
  std::vector<std::array<std::uint32_t, 2>> cells;  // (s, t)
  std::vector<Entry> q, x, y;
};

std::uint64_t next(std::uint64_t& state) {
  state += 0x9E3779B97F4A7C15ULL;
  std::uint64_t z = state;
  z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31U);
}

Tables make(const std::uint32_t w, const std::uint32_t h, std::uint64_t seed) {
  Tables t{w, h, {{1U, 2U}, {40U, 30U}, {63U, 63U}, {5U, 59U}}, {}, {}, {}};  // kappa 0, 1, 1, 1
  const std::uint64_t wmax = (std::uint64_t{1} << w) - 1U, hmax = (std::uint64_t{1} << h) - 1U;
  const std::array<std::uint64_t, 5> edge_k{0U, 1U, wmax, wmax - 1U, wmax / 2U + 1U};
  std::uint32_t id = 0U;
  for (const auto& [s, x] : t.cells) {
    for (int i = 0; i < 12; ++i) {
      const std::uint64_t kq = i < 5 ? edge_k[static_cast<std::size_t>(i)] : next(seed) & wmax;
      const std::uint64_t hq = i % 3 == 0 ? hmax : next(seed) & hmax;
      t.q.push_back({s, id++, kq, hq});
      const std::uint64_t kx = i < 5 ? edge_k[static_cast<std::size_t>(4 - i)] : next(seed) & wmax;
      const std::uint64_t hx = i % 2 == 0 ? hmax : next(seed) & hmax;
      t.x.push_back({x, id++, kx, hx});
    }
  }
  // Y: exact targets for some (q, x) pairs of each cell (twice, with distinct
  // ids, for duplicates), near misses in k and in h, and random entries.
  for (const auto& [s, x] : t.cells) {
    const std::uint32_t u = (s + x) & 63U;
    const std::uint64_t kappa = (s + x) >> 6U;
    for (const Entry& a : t.q) {
      if (a.fam != s) { continue; }
      for (const Entry& b : t.x) {
        if (b.fam != x || next(seed) % 4U != 0U) { continue; }
        const std::uint64_t sum = a.k + b.k + kappa;
        const std::uint64_t k = sum & wmax, hh = (a.h + b.h + (sum >> w)) & hmax;
        t.y.push_back({u, id++, k, hh});
        if (next(seed) % 3U == 0U) { t.y.push_back({u, id++, k, hh}); }
        t.y.push_back({u, id++, (k + 1U) & wmax, hh});
        if (h != 0U) { t.y.push_back({u, id++, k, (hh + 1U) & hmax}); }
      }
    }
    for (int i = 0; i < 8; ++i) { t.y.push_back({u, id++, next(seed) & wmax, next(seed) & hmax}); }
  }
  return t;
}

std::vector<Triple> oracle(const Tables& t) {
  const std::uint64_t wmax = (std::uint64_t{1} << t.w) - 1U, hmax = (std::uint64_t{1} << t.h) - 1U;
  std::vector<Triple> out;
  for (const auto& [s, x] : t.cells) {
    const std::uint32_t u = (s + x) & 63U;
    const std::uint64_t kappa = (s + x) >> 6U;
    for (const Entry& a : t.q) {
      for (const Entry& b : t.x) {
        for (const Entry& c : t.y) {
          if (a.fam != s || b.fam != x || c.fam != u) { continue; }
          const std::uint64_t sum = a.k + b.k + kappa;  // < 2^60
          if ((sum & wmax) == c.k && ((a.h + b.h + (sum >> t.w)) & hmax) == c.h) { out.push_back({a.id, b.id, c.id}); }
        }
      }
    }
  }
  std::sort(out.begin(), out.end());
  return out;
}

void write_tables(const fs::path& dir, const Tables& t) {
  fs::create_directories(dir);
  std::string cells = "cell,s,t,u,kappa\n";
  for (const auto& [s, x] : t.cells) {
    cells += std::to_string(s * 64U + x) + "," + std::to_string(s) + "," + std::to_string(x) + "," +
             std::to_string((s + x) & 63U) + "," + std::to_string((s + x) >> 6U) + "\n";
  }
  write(dir / "cells.csv", cells);
  const auto list = [&](const std::vector<Entry>& entries) {
    std::string text = "fam,id,p\n";
    for (const Entry& e : entries) {
      text += std::to_string(e.fam) + "," + std::to_string(e.id) + "," + std::to_string(e.k | (e.h << t.w)) + "\n";
    }
    return text;
  };
  write(dir / "q.csv", list(t.q));
  write(dir / "x.csv", list(t.x));
  write(dir / "y.csv", list(t.y));
}

#if defined(_WIN32)
std::vector<Triple> run_duckdb(const fs::path& duckdb, const fs::path& dir, const Tables& t) {
  const fs::path out = dir / "triples.csv";
  write(dir / "join.sql", ".bail on\n" + d::load_sql(dir) + "COPY (" + d::join_sql(t.w, t.h) + ") TO " +
                              d::sql_path(out) + " (FORMAT csv, HEADER false);\n");
  const d::Launch run = d::launch(duckdb, L"", dir / "join.sql", dir / "duckdb.log", 0U, std::size_t{4} << 30U);
  check(run.exit_code == 0U, "DuckDB ran the join (see " + (dir / "duckdb.log").string() + ")");
  std::ifstream in(out, std::ios::binary);
  std::vector<Triple> got;
  for (std::string line; std::getline(in, line);) {
    if (!line.empty() && line.back() == '\r') { line.pop_back(); }
    Triple tr{};
    std::size_t begin = 0U;
    for (std::size_t i = 0U; i < 3U; ++i) {
      const auto comma = i < 2U ? line.find(',', begin) : line.size();
      tr[i] = d::number<std::uint32_t>(line.substr(begin, comma - begin));
      begin = comma + 1U;
    }
    got.push_back(tr);
  }
  std::sort(got.begin(), got.end());
  return got;
}
#endif

bool test_sql(const fs::path& root) {
#if defined(_WIN32)
  fs::path duckdb;
  try {
    duckdb = d::find_duckdb("");
  } catch (const std::invalid_argument&) {
    std::cout << "DuckDB not found: SQL differential skipped\n";
    return false;
  }
  for (const auto& [w, h] : {std::array<std::uint32_t, 2>{58U, 5U}, std::array<std::uint32_t, 2>{41U, 0U}}) {
    const Tables t = make(w, h, 0x5EED0000ULL + w);
    const std::vector<Triple> expected = oracle(t);
    const std::string tag = "W=" + std::to_string(w) + " H=" + std::to_string(h);
    check(expected.size() >= 40U, tag + " oracle finds the planted targets");
    // The 2^63 wrap of the packed sum must occur, or the reduction is untested.
    bool wraps = false;
    for (const Entry& a : t.q) {
      for (const Entry& b : t.x) {
        wraps = wraps || (a.k | (a.h << w)) + (b.k | (b.h << w)) >= (std::uint64_t{1} << (w + h));
      }
    }
    check(wraps, tag + " packed sums cross 2^(W+H)");
    const fs::path dir = root / ("sql_w" + std::to_string(w));
    write_tables(dir, t);
    check(run_duckdb(duckdb, dir, t) == expected, tag + " DuckDB multiset == brute-force oracle");
  }
  refuses([] { static_cast<void>(d::join_sql(59U, 5U)); }, "W + H > 63 refused");
  return true;
#else
  static_cast<void>(root);
  return false;
#endif
}
}  // namespace

int main() {
  const fs::path root = fs::temp_directory_path() / "ter_duckdb_root_tests";
  try {
    fs::remove_all(root);
    test_complete();
    test_verify(root / "verify");
    const bool sql = test_sql(root);
    fs::remove_all(root);
    std::cout << "Phase 2b library: " << checks << " checks passed" << (sql ? "" : " (SQL part skipped)") << '\n';
    return sql ? 0 : 77;
  } catch (const std::exception& e) {
    std::cerr << e.what() << " (files kept in " << root.string() << ")\n";
    return 1;
  }
}
