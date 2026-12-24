// Phase 2b exactness checker.  Validates a complete DuckDB campaign of one
// runner JSONL against the frozen authorities on the same snapshot and cells:
//   ter_duckdb_root_check --snapshot=PATH --export-dir=DIR --runs=RUNNER.jsonl --out=NEW.jsonl
// Export: every table must match its manifest hash, and every row of q/x/y.csv
// and cells.csv is re-read and compared with the snapshot's postings, keys and
// selection (the unpacked k and h, independent of the exporter's packing).
// Campaign: every row must be one run of this export (dataset_sha256) and of
// one runner campaign, and the rows must cover {0..repeats-1} x thread set
// exactly once; a partial or padded campaign is refused.
// Reference: frozen serial ARWLF (all 14 digest fields, as for every Phase 2
// full-key method) and frozen K2 (same residue hash, structural count and
// sorted witness multiset), exactly as ter_arwlf_parallel_baselines_bench.
// Each DuckDB triple is streamed through a fresh frozen RootSink with the
// authority attached, so the triple count and the three multiset hashes catch
// any missing, extra or deduplicated triple, and the authority stages are the
// frozen ones.  A positive residue count also compares the sorted witness
// multiset (a second pass over the file).  authority_replay_ms is the serial
// time of those emit_triple calls alone, the authority work that native Phase
// 2 backends perform inside their timed calls.  Exit 4 (and MISMATCH on
// stderr) if any run is not exact.
#include "ter_duckdb_root.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>

namespace {
namespace d = ter::duckdb_root;
namespace rg = ter::root_generalization;
namespace mr8 = ter::microreport8;
namespace fs = std::filesystem;
using Witness = std::array<ter::EntryId, 3>;
using Clock = std::chrono::steady_clock;

struct Args {
  std::string snapshot, export_dir, runs, out;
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
    else if (key == "--export-dir") { a.export_dir = val; }
    else if (key == "--runs") { a.runs = val; }
    else if (key == "--out") { a.out = val; }
    else { throw std::invalid_argument("invalid option " + arg); }
  }
  if (a.snapshot.empty() || a.export_dir.empty() || a.runs.empty() || a.out.empty() || fs::exists(a.out)) {
    throw std::invalid_argument("expected --snapshot, --export-dir, --runs and a new --out");
  }
  return a;
}

struct Reference {
  rg::OutputDigest digest;
  std::vector<Witness> witnesses;  // sorted
};

// The Phase 2 harness's reference(): a digest pass, then (if positive) a
// witness pass that must reproduce the same digest.
template <class Pass>
Reference reference(const rg::RootSink& proto, const Pass& pass) {
  Reference ref;
  rg::RootSink sink = proto;
  sink.reset();
  pass(sink);
  ref.digest = sink.digest;
  if (ref.digest.residue != 0U) {
    ref.witnesses.reserve(static_cast<std::size_t>(ref.digest.residue));
    sink.witnesses = &ref.witnesses;
    sink.reset();
    pass(sink);
    std::sort(ref.witnesses.begin(), ref.witnesses.end());
  }
  if (ref.digest.directory_misses != 0U || ref.digest.residual_mismatches != 0U ||
      ref.digest.residue != ref.witnesses.size() || !d::digest_equal(ref.digest, sink.digest)) {
    throw std::runtime_error("reference failure");
  }
  return ref;
}

// Unsigned decimal fields of one CSV line, comma-separated, exactly `n` of them.
template <std::size_t N>
bool parse_row(const std::string& line, std::array<std::uint64_t, N>& out) {
  const char* p = line.data();
  const char* const end = line.data() + line.size();
  for (std::size_t i = 0U; i < N; ++i) {
    const auto r = std::from_chars(p, end, out[i]);
    if (r.ec != std::errc{} || (i + 1U < N ? r.ptr == end || *r.ptr != ',' : r.ptr != end)) { return false; }
    p = r.ptr + 1;
  }
  return true;
}

// Streams one CSV table (header line first, LF or CRLF) to `row`; returns the
// number of data rows.
template <std::size_t N, class Row>
std::uint64_t read_table(const fs::path& path, const std::string& header, const Row& row) {
  std::ifstream in(path, std::ios::binary);
  if (!in) { throw std::runtime_error("cannot open " + path.string()); }
  std::string line;
  std::uint64_t count = 0U;
  std::array<std::uint64_t, N> v{};
  for (bool first = true; std::getline(in, line); first = false) {
    if (!line.empty() && line.back() == '\r') { line.pop_back(); }
    if (first) {
      if (line != header) { throw std::invalid_argument(path.string() + ": unexpected header"); }
      continue;
    }
    if (!parse_row(line, v)) { throw std::invalid_argument(path.string() + ": malformed row " + std::to_string(count)); }
    row(v, count++);
  }
  if (in.bad()) { throw std::runtime_error("cannot read " + path.string()); }
  return count;
}

// The export must be exactly the snapshot's selected cells and the postings of
// the families they use, in the exporter's order (ascending family, posting
// order), each with its own EntryId and unpacked key.
void check_export(const fs::path& dir, const d::Workload& w) {
  const auto& data = *w.work->data;
  const auto& keys = w.keys;
  std::array<std::array<bool, rg::kFamilies>, 3> want{};
  const std::uint64_t cell_rows = read_table<5>(dir / "cells.csv", "cell,s,t,u,kappa", [&](const auto& v, const std::uint64_t i) {
    if (i >= w.cells.size()) { throw std::invalid_argument("cells.csv has extra rows"); }
    const std::uint64_t id = w.cells[i], s = id / rg::kFamilies, t = id % rg::kFamilies;
    if (v[0] != id || v[1] != s || v[2] != t || v[3] != ((s + t) & 63U) || v[4] != ((s + t) >> 6U)) {
      throw std::invalid_argument("cells.csv row " + std::to_string(i) + " differs from the selection");
    }
    want[0][s] = want[1][t] = want[2][(s + t) & 63U] = true;
  });
  if (cell_rows != w.cells.size()) { throw std::invalid_argument("cells.csv lacks rows"); }
  const std::uint64_t w_mask = (std::uint64_t{1} << keys.residual_bits) - 1U;
  const std::array<const std::array<std::vector<mr8::Posting>, rg::kFamilies>*, 3> families{
      &data.q_family, &data.x_family, &data.y_family};
  for (std::size_t l = 0U; l < 3U; ++l) {
    std::uint32_t f = 0U;
    std::size_t i = 0U;
    const auto advance = [&] {  // to the next wanted posting
      while (f < rg::kFamilies && (!want[l][f] || i >= (*families[l])[f].size())) {
        ++f;
        i = 0U;
      }
    };
    advance();
    static_cast<void>(read_table<3>(dir / (std::string(d::kTables[l + 1U]) + ".csv"), "fam,id,p",
                                    [&](const auto& v, const std::uint64_t r) {
      if (f >= rg::kFamilies || v[0] != f || v[1] != (*families[l])[f][i].id ||
          (v[2] & w_mask) != keys.key[l][f][i] || (v[2] >> keys.residual_bits) != keys.hi[l][f][i]) {
        throw std::invalid_argument(std::string(d::kTables[l + 1U]) + ".csv row " + std::to_string(r) +
                                    " differs from the snapshot");
      }
      ++i;
      advance();
    }));
    if (f < rg::kFamilies) { throw std::invalid_argument(std::string(d::kTables[l + 1U]) + ".csv lacks rows"); }
  }
}

// Streams a triples file ("a,b,c" per line, EntryIds bounded by the authority's
// list sizes, which the sink indexes with them) to `emit`, in chunks so that
// only the emit calls are timed.  Returns the triple count and adds the emit
// time to `emit_ns`.
template <class Emit>
std::uint64_t stream_triples(const std::string& path, const ter::translated_tag::AuthorityTables& authority,
                             const Emit& emit, std::uint64_t& emit_ns) {
  std::ifstream in(path, std::ios::binary);
  if (!in) { throw std::runtime_error("cannot open triples " + path); }
  constexpr std::size_t kChunk = std::size_t{1} << 16U;
  std::vector<Witness> chunk;
  chunk.reserve(kChunk);
  std::uint64_t count = 0U;
  const auto drain = [&] {
    const auto start = Clock::now();
    for (const auto& t : chunk) { emit(t); }
    emit_ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
    count += chunk.size();
    chunk.clear();
  };
  std::array<std::uint64_t, 3> v{};
  for (std::string line; std::getline(in, line);) {
    if (!line.empty() && line.back() == '\r') { line.pop_back(); }
    if (!parse_row(line, v) || v[0] >= authority.list_sizes[0] || v[1] >= authority.list_sizes[1] ||
        v[2] >= authority.list_sizes[2]) {
      throw std::runtime_error("malformed triple '" + line + "' in " + path);
    }
    chunk.push_back({static_cast<ter::EntryId>(v[0]), static_cast<ter::EntryId>(v[1]), static_cast<ter::EntryId>(v[2])});
    if (chunk.size() == kChunk) { drain(); }
  }
  if (in.bad()) { throw std::runtime_error("cannot read triples " + path); }
  drain();
  return count;
}

int check(const Args& a) {
  const d::Manifest m = d::read_manifest(a.export_dir);
  const bool smoke = d::need(m, "sample_kind") == "smoke";
  const bool plant = d::planted(m);
  const std::string dataset = d::verify_export(a.export_dir, m);
  const auto w = d::load(a.snapshot, smoke, d::number<std::uint32_t>(d::need(m, "sample_size")), plant);
  if (plant && (std::to_string(w->plant_cell) != d::need(m, "plant_cell") ||
                d::hex(d::kPlantSeed) != d::need(m, "plant_seed"))) {
    throw std::invalid_argument("export does not match this snapshot's planted cell");
  }
  if (w->sha256 != d::need(m, "snapshot_sha256") || d::join_ids(w->cells) != d::need(m, "cells") ||
      std::to_string(w->keys.full_bits) != d::need(m, "Q") || std::to_string(w->keys.fast_bits) != d::need(m, "F") ||
      std::to_string(w->keys.residual_bits) != d::need(m, "W") || std::to_string(w->keys.hi_bits) != d::need(m, "H")) {
    throw std::invalid_argument("export does not match this snapshot and selection");
  }
  check_export(a.export_dir, *w);

  // The campaign: one runner campaign over this export, complete.
  std::ifstream runs(a.runs, std::ios::binary);
  if (!runs) { throw std::invalid_argument("cannot open --runs"); }
  std::vector<std::string> lines;
  for (std::string line; std::getline(runs, line);) {
    if (!line.empty() && line.back() == '\r') { line.pop_back(); }
    if (runs.eof() || line.empty() || line.front() != '{' || line.back() != '}') {
      throw std::invalid_argument("incomplete JSONL row");
    }
    lines.push_back(line);
  }
  if (runs.bad()) { throw std::runtime_error("cannot read --runs"); }
  if (lines.empty()) { throw std::invalid_argument("--runs holds no rows"); }
  const auto get = [](const std::string& line, const char* key) {
    const auto v = d::field(line, key);
    if (!v) { throw std::invalid_argument(std::string("runner row lacks ") + key); }
    return *v;
  };
  const auto threads = d::parse_ids(get(lines.front(), "thread_set"));
  const auto repeats = d::number<std::uint32_t>(get(lines.front(), "repeats_planned"));
  const auto seed = get(lines.front(), "order_seed");
  const bool shuffle = seed != "-1";
  std::mt19937_64 rng(shuffle ? d::number<std::uint64_t>(seed) : 0U);
  const auto sql_sha = d::sha256_bytes(d::query_sql(w->keys.residual_bits, w->keys.hi_bits));
  std::set<fs::path> paths;
  std::vector<d::RunKey> keys;
  for (const auto& line : lines) {
    for (const char* key : {"run_id", "thread_set", "repeats_planned", "executable_sha256", "duckdb_version",
                            "duckdb_path", "memory_limit_mib", "process_commit_cap_mib", "duckdb_memory_limit_mib",
                            "order_seed", "spill", "timing_scope"}) {
      if (get(line, key) != get(lines.front(), key)) { throw std::invalid_argument(std::string("rows differ in ") + key); }
    }
    if (get(line, "dataset_sha256") != dataset) { throw std::invalid_argument("a row ran another export"); }
    if (get(line, "sql_sha256") != sql_sha) { throw std::invalid_argument("unexpected SQL identity"); }
    if (get(line, "order") != (shuffle ? "shuffled" : "given")) { throw std::invalid_argument("bad order seed"); }
    if (get(line, "status") == "Completed") {
      const auto path = get(line, "triples_path");
      if (!paths.insert(fs::canonical(path)).second) { throw std::invalid_argument("reused triples path"); }
      if (get(line, "triples_sha256") != d::sha256_file(path)) { throw std::invalid_argument("triples hash mismatch"); }
    }
    keys.push_back({d::number<std::uint32_t>(get(line, "repeat")), d::number<std::uint32_t>(get(line, "threads"))});
  }
  d::require_complete(keys, threads, repeats);
  std::size_t i = 0;
  for (std::uint32_t rep = 0; rep < repeats; ++rep) {
    const auto order = d::repeat_order(threads, rng, shuffle);
    for (std::size_t pos = 0; pos < order.size(); ++pos, ++i) {
      if (keys[i].repeat != rep || keys[i].threads != order[pos] || get(lines[i], "position") != std::to_string(pos)) {
        throw std::invalid_argument("unexpected campaign order");
      }
    }
  }

  const auto& data = *w->work->data;
  rg::RootSink proto;
  proto.data = &data;
  proto.index = &w->index;
  proto.authority = &w->work->authority;
  const Reference arwlf = reference(proto, [&](rg::RootSink& sink) {
    if (ter::arwlf::run_arwlf(data, w->index, w->keys, {}, sink, nullptr) != ter::arwlf::Status::Completed) {
      throw std::runtime_error("ARWLF reference unavailable");
    }
  });
  const Reference k2 = reference(proto, [&](rg::RootSink& sink) { rg::run_k2(data, sink); });
  if (k2.witnesses != arwlf.witnesses || k2.digest.residue_sum != arwlf.digest.residue_sum ||
      k2.digest.structural != arwlf.digest.structural) {
    throw std::runtime_error("frozen ARWLF and K2 references disagree");
  }
  // The planted triple must be in the frozen reference exactly once, or the
  // planted check below would prove nothing.
  const Witness planted = plant && !w->plant->expected().empty() ? w->plant->expected().front() : Witness{};
  if (plant && (w->plant->expected().size() != 1U ||
                std::count(arwlf.witnesses.begin(), arwlf.witnesses.end(), planted) != 1)) {
    throw std::runtime_error("frozen reference does not contain the planted triple exactly once");
  }

  std::string rows;
  std::size_t failed = 0U;
  for (const auto& line : lines) {
    d::Json row;
    row.str("run_id", get(line, "run_id")).raw("repeat", get(line, "repeat")).raw("threads", get(line, "threads"))
        .str("snapshot_sha256", w->sha256).str("dataset_sha256", dataset).str("reference", "frozen_arwlf")
        .str("sql_sha256", sql_sha).flag("k2_crosscheck", true).flag("planted", plant)
        .str("checker_git_commit", TER_CONFIGURE_TIME_COMMIT)
        .str("checker_executable_sha256", d::executable_sha256()).str("utc", d::utc_now());
    const std::string tag = "run " + get(line, "run_id") + " repeat " + get(line, "repeat") + " T=" + get(line, "threads");
    std::vector<std::string> problems;
    if (get(line, "status") != "Completed") {
      problems.emplace_back("status_" + get(line, "status"));
    } else {
      const std::string path = get(line, "triples_path");
      rg::RootSink sink = proto;
      sink.reset();
      std::uint64_t emit_ns = 0U, planted_seen = 0U;
      const std::uint64_t count = stream_triples(path, w->work->authority, [&](const Witness& t) {
        sink.emit_triple(t[0], t[1], t[2]);
        planted_seen += plant && t == planted ? 1U : 0U;
      }, emit_ns);
      if (std::to_string(count) != get(line, "triples")) { problems.emplace_back("runner_triple_count"); }
      if (plant && planted_seen != 1U) { problems.emplace_back("planted_triple"); }
      for (auto& f : d::digest_diff(sink.digest, arwlf.digest)) { problems.push_back(std::move(f)); }
      std::size_t witnesses_checked = 0U;
      if (problems.empty() && arwlf.digest.residue != 0U) {
        std::vector<Witness> got;
        got.reserve(arwlf.witnesses.size());  // equal residue count: emit_triple never reallocates
        rg::RootSink again = proto;
        again.witnesses = &got;
        again.reset();
        std::uint64_t unused = 0U;
        static_cast<void>(stream_triples(path, w->work->authority,
                                         [&](const Witness& t) { again.emit_triple(t[0], t[1], t[2]); }, unused));
        std::sort(got.begin(), got.end());
        if (got != arwlf.witnesses) { problems.emplace_back("witness_multiset"); }
        witnesses_checked = got.size();
      }
      const double join_ms = d::number<double>(get(line, "wall_ms"));
      const double replay_ms = static_cast<double>(emit_ns) / 1e6;
      row.str("triples_path", path).str("triples_sha256", get(line, "triples_sha256")).u64("triples", count)
          .u64("witnesses_checked", witnesses_checked).num("join_ms", join_ms, 3)
          .num("authority_replay_ms", replay_ms, 3).num("join_plus_serial_authority_ms", join_ms + replay_ms, 3)
          .raw("digest", d::digest_json(sink.digest));
    }
    std::string list;
    for (const auto& p : problems) { list += (list.empty() ? "\"" : ",\"") + p + "\""; }
    row.flag("exact", problems.empty()).raw("mismatches", "[" + list + "]")
        .raw("reference_digest", d::digest_json(arwlf.digest));
    rows += row.done() + "\n";
    if (!problems.empty()) {
      ++failed;
      std::cerr << "MISMATCH " << tag << ": " << list << '\n';
    } else {
      std::cout << "exact " << tag << '\n';
    }
  }
  std::ofstream out(a.out, std::ios::binary | std::ios::trunc);
  out << rows;
  out.close();
  if (!out) { throw std::runtime_error("cannot write --out"); }
  std::cout << lines.size() - failed << " of " << lines.size() << " runs exact (complete campaign); reference triples "
            << arwlf.digest.triples << ", residue " << arwlf.digest.residue << '\n';
  return failed == 0U ? 0 : 4;
}
}  // namespace

int main(int argc, char** argv) try {
  return check(parse(argc, argv));
} catch (const std::invalid_argument& e) {
  std::cerr << "Refused: " << e.what() << '\n';
  return 2;
} catch (const std::exception& e) {
  std::cerr << "Failed: " << e.what() << '\n';
  return 6;
}
