#include "ter_parallel_baselines.hpp"
#include "ter_bench_host.hpp"
#include "ter_hash_join_root.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <exception>
#include <latch>
#include <stdexcept>
#include <thread>

namespace ter::phase2 {
using Clock = std::chrono::steady_clock;

const char* label(const Backend backend) noexcept {
  switch (backend) {
    case Backend::Arwlf: return "arwlf";
    case Backend::K2: return "k2";
    case Backend::Hash: return "hash";
    case Backend::Abseil: return "abseil";
    case Backend::Ips2ra: return "ips2ra";
  }
  return "unknown";
}

bool pin(const int cpu) noexcept {
#if defined(_WIN32)
  return cpu >= 0 && cpu < 64 &&
         SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << static_cast<unsigned>(cpu)) != 0;
#else
  (void)cpu;
  return false;
#endif
}

bool equal(const rg::OutputDigest& a, const rg::OutputDigest& b) noexcept {
  static_assert(sizeof(a) == 14 * sizeof(std::uint64_t));
  return std::memcmp(&a, &b, sizeof(a)) == 0;
}

namespace {
std::uint64_t elapsed(const Clock::time_point start) {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
}

void add(rg::OutputDigest& a, const rg::OutputDigest& b) {
  a.pair_hits += b.pair_hits;
  a.pair_sum += b.pair_sum;
  a.group_emissions += b.group_emissions;
  a.group_sum += b.group_sum;
  a.triples += b.triples;
  a.full_q += b.full_q;
  a.residue += b.residue;
  a.residue_sum += b.residue_sum;
  a.structural += b.structural;
  a.triple_sum += b.triple_sum;
  a.triple_xor ^= b.triple_xor;
  a.triple_sum2 += b.triple_sum2;
  a.residual_mismatches += b.residual_mismatches;
  a.directory_misses += b.directory_misses;
}

struct Slot {
  rg::RootIndex local;
  rg::OutputDigest digest;
  std::vector<ap::Witness> ids;
  std::exception_ptr error;
};

void check_inputs(const Backend backend, const mr8::Dataset& data, const rg::RootIndex& index,
                  const a64::FamilyKeys& keys, const rg::RootSink& proto, const Options& options) {
  if (std::find(backends.begin(), backends.end(), backend) == backends.end() ||
      options.threads == 0 || options.threads > ap::kMaxThreads || !data.ok || !keys.ok ||
      keys.full_bits < 25 || keys.full_bits > 69 || keys.fast_bits != std::min(64U, keys.full_bits) ||
      keys.residual_bits != keys.fast_bits - 6U || keys.hi_bits != keys.full_bits - keys.fast_bits ||
      proto.index != &index || proto.data != &data || proto.depth != rg::SinkDepth::Full ||
      (proto.authority && !proto.authority->ok) || (options.stats && options.stats->keys != &keys))
    throw std::invalid_argument("invalid workload or options");
  if (!options.cpus.empty()) {
    if (options.cpus.size() != options.threads) throw std::invalid_argument("incomplete pins");
    std::uint64_t mask = 0;
    for (const auto cpu : options.cpus) {
      if (cpu < 0 || cpu >= 64 || (mask & (1ULL << cpu))) throw std::invalid_argument("bad CPU");
      mask |= 1ULL << cpu;
    }
  }
  if (proto.authority) {
    const auto& a = *proto.authority;
    if (!a.n || a.n > 128U || a.residue_words != (a.n + 31U) / 32U || a.root_target.size() != a.residue_words)
      throw std::invalid_argument("authority shape");
    for (std::size_t l = 0; l < 3; ++l) {
      const auto n = a.list_sizes[l];
      if (n > std::numeric_limits<EntryId>::max() || a.quotient[l].size() != n ||
          a.residue[l].size() != n * a.residue_words || a.digits[l].size() != n * a.n)
        throw std::invalid_argument("authority layout");
    }
  }
  for (std::size_t f = 0; f < rg::kFamilies; ++f) {
    if (keys.key[0][f].size() != data.q_family[f].size() ||
        keys.key[1][f].size() != data.x_family[f].size() ||
        keys.key[2][f].size() != data.y_family[f].size()) throw std::invalid_argument("posting alignment");
    for (std::size_t l = 0; l < 3; ++l)
      if (keys.hi[l][f].size() != keys.key[l][f].size()) throw std::invalid_argument("key alignment");
  }
  std::uint64_t left = std::numeric_limits<std::uint64_t>::max();
  std::array<bool, rg::kFamilies> used_y{};
  std::size_t largest_y = 0;
  std::uint32_t cells = 0;
  for (std::uint32_t i = 0; i < index.selected.size(); ++i) {
    if (!index.selected[i]) continue;
    ++cells;
    const auto s = i / 64U, t = i % 64U, u = (s + t) & 63U;
    const auto q = data.q_family[s].size(), x = data.x_family[t].size();
    const auto y = std::max<std::size_t>(1, data.y_family[u].size());
    if (x && q > left / x / y) throw std::length_error("output counter bound");
    left -= q * x * y;
    used_y[u] = true;
    largest_y = std::max(largest_y, data.y_family[u].size());
    if (backend == Backend::K2 && (index.view != &data.view ||
        index.y_block_rank[u].size() != mr8::kExactWords / 16U ||
        (!data.y_family[u].empty() && index.y_groups[u].empty())))
      throw std::invalid_argument("K2 requires full directory");
  }
  if (cells != index.selected_count) throw std::invalid_argument("selection count mismatch");
  if (!cells) return;
  // Per-worker planning budget. A K2 worker may eventually claim every Y
  // directory. For ARWLF cover the fixed Y tables and initial survivor queue.
  // Dynamic donor scratch and total resident memory are measured separately.
  auto room = options.memory_limit_bytes / std::min(options.threads, cells);
  const auto charge = [&](std::size_t n, std::size_t bytes) {
    if (n > room / bytes) throw std::length_error("Phase 2 worker storage exceeds limit");
    room -= n * bytes;
  };
  charge(1, sizeof(Slot));
  if (backend == Backend::Arwlf) charge(4096, sizeof(arwlf::Survivor));
  for (std::size_t u = 0; u < used_y.size(); ++u) {
    if (!used_y[u]) continue;
    if (backend == Backend::K2) {
      charge(index.y_groups[u].size(), sizeof(translated_tag::ResidualGroup));
      charge(index.y_block_rank[u].size(), sizeof(std::uint32_t));
    }
    if (backend == Backend::Arwlf) charge(arwlf::kLeaves, sizeof(arwlf::LeafTables));
  }
  // The original hash join runs once per batch; check its O(postings) input
  // contract once here (plan time) and let each call skip it.
  if (backend == Backend::Hash && !hash_join_root::valid_posting_arrays(data, keys, proto.authority))
    throw std::invalid_argument("hash join posting arrays");
  if (backend == Backend::Abseil && largest_y) {
    // At most one live table per worker. Budget four slots per posting
    // for load factor and power-of-two rounding, plus links and controls.
    charge(largest_y, 4 * (sizeof(std::uint64_t) + sizeof(std::size_t) + 1) + sizeof(std::size_t));
  }
}
}  // namespace

Result run(const Backend backend, const mr8::Dataset& data, const rg::RootIndex& index,
           const a64::FamilyKeys& keys, const rg::RootSink& proto, const Options& options, const bool witness) {
  const auto start = Clock::now();
  check_inputs(backend, data, index, keys, proto, options);
  Result result;
  auto& tel = result.telemetry;
  if (backend == Backend::Arwlf) {
    ap::Options o;
    o.threads = options.threads;
    o.schedule = kArwlfSchedule;
    o.grain = kArwlfGrain;
    o.steal_batches = kArwlfStealBatches;
    o.cpus = options.cpus;
    o.stats = options.stats;
    auto sink = proto;
    sink.pair_keys = nullptr;
    sink.witnesses = witness ? &result.witnesses : nullptr;
    sink.reset();
    const auto setup = elapsed(start);
    const auto status = ap::run_arwlf_parallel(data, index, keys, {}, o, sink, &tel);
    if (status != ap::Status::Completed) throw std::runtime_error(ap::status_label(status));
    tel.plan_ns += setup;
    result.digest = sink.digest;
    return result;
  }

  std::vector<std::uint32_t> cells;
  for (std::uint32_t i = 0; i < index.selected.size(); ++i)
    if (index.selected[i]) cells.push_back(i);
  tel.cells = tel.units = index.selected_count;
  tel.launched = std::min(options.threads, tel.cells);
  tel.threads.resize(options.threads);
  if (!tel.launched) return result;
  const auto count = tel.launched;
  const auto budget = options.memory_limit_bytes / count;
  std::vector<Slot> slots(count);
  // Dynamic batches: about four claims per worker (one call for one thread).
  const auto batch = count == 1 ? tel.cells : (tel.cells + 4U * count - 1U) / (4U * count);
  Sorted sorted;
  std::atomic<std::uint32_t> next{0};
  std::atomic<bool> stop{false};
  std::latch ready(count);
  tel.plan_ns = elapsed(start);
  const auto run_start = Clock::now();
  if (backend == Backend::Ips2ra) {
    Options active = options;
    active.threads = count;
    active.memory_limit_bytes -= count * sizeof(Slot);
    if (!active.cpus.empty()) active.cpus.resize(count);
    prepare_sorted(data, index, keys, active, sorted, tel.threads);
  }

  const auto worker = [&](const std::uint32_t id) {
    auto& slot = slots[id];
    // Keep counters on the worker stack until join, including any sort costs.
    auto th = tel.threads[id];
    if (!options.cpus.empty()) {
      th.cpu_requested = options.cpus[id];
      if (!pin(th.cpu_requested)) stop.store(true);
    }
    ready.arrive_and_wait();
    if (stop.load()) return;
    th.cpu_start = bench_host::current_cpu();
    const auto begin = Clock::now();
    try {
      auto& part = slot.local;
      part.view = index.view;
      part.q_offset = index.q_offset;
      part.x_offset = index.x_offset;
      auto sink = proto;
      sink.index = &part;
      sink.pair_keys = nullptr;
      // K2 and the hash join run exactly the cells part.selected holds.
      std::uint32_t lo = 0, hi = 0;
      const auto select = [&](const std::uint32_t b, const std::uint32_t e) {
        for (auto i = lo; i < hi; ++i) part.selected[cells[i]] = 0;
        for (auto i = b; i < e; ++i) part.selected[cells[i]] = 1;
        part.selected_count = e - b;
        lo = b;
        hi = e;
      };
      // Runs cells [cb, ce) of `cells`, appending residue-exact witnesses to `ids` if set.
      const auto execute = [&](const std::uint32_t cb, const std::uint32_t ce, std::vector<ap::Witness>* ids) {
        sink.digest = {};
        sink.witnesses = ids;
        if (backend == Backend::K2 || backend == Backend::Hash) select(cb, ce);
        if (backend == Backend::K2) {
          rg::run_k2(data, sink);
        } else if (backend == Backend::Hash) {
          namespace hj = ter::hash_join_root;
          hj::Telemetry info;
          const auto status = hj::run_hash_join(data, part, keys, {budget - sizeof(Slot), true}, sink, &info);
          if (status == hj::Status::ResourceLimit) throw std::length_error("hash join resource limit");
          if (status != hj::Status::Completed) throw std::invalid_argument(hj::status_label(status));
          th.index_bytes_sum += info.auxiliary_bytes;
          th.index_bytes_max = std::max<std::uint64_t>(th.index_bytes_max, info.auxiliary_bytes);
          if (ids) th.witness_index_bytes_sum += info.auxiliary_bytes;
        } else {
          for (auto i = cb; i < ce; ++i) {
            const auto s = cells[i] / 64U, t = cells[i] % 64U;
            if (backend == Backend::Abseil) abseil_cell(data, keys, s, t, sink, th.build_ns);
            else merge_cell(data, keys, sorted, s, t, sink);
          }
        }
        return sink.digest;
      };
      while (!stop.load(std::memory_order_relaxed)) {
        const auto b = next.fetch_add(batch, std::memory_order_relaxed);
        if (b >= tel.cells) break;
        const auto e = std::min(tel.cells, b + batch);
        th.cells += e - b;
        th.units += e - b;
        ++th.calls;
        for (auto i = b; i < e; ++i) {
          const auto s = cells[i] / 64U, t = cells[i] % 64U, u = (s + t) & 63U;
          th.logical_pairs += data.q_family[s].size() * data.x_family[t].size();
          // K2's sink dereferences the worker index. Only its Y lookup and
          // global posting offsets are needed, never Q/X group vectors.
          if (backend == Backend::K2 && part.y_block_rank[u].empty()) {
            const auto build = Clock::now();
            part.y_groups[u] = index.y_groups[u];
            part.y_block_rank[u] = index.y_block_rank[u];
            th.build_ns += elapsed(build);
          }
        }
        const auto counted = execute(b, e, nullptr);
        add(slot.digest, counted);
        if (!witness || !counted.residue) continue;
        // Replay one cell at a time and stop once all r counted witnesses are
        // back, as the ARWLF driver stops after its last needed piece. The
        // replayed cells must reproduce r, the residue hash and the structural
        // count; if every cell ran, the whole digest.
        const auto replay = Clock::now();
        const auto old_build = th.build_ns;
        auto& ids = slot.ids;
        if (counted.residue > ids.max_size() - ids.size()) throw std::length_error("witness overflow");
        const auto required = ids.size() + static_cast<std::size_t>(counted.residue);
        if (required > ids.capacity()) {
          const auto growth = std::min(ids.capacity() / 2, ids.max_size() - ids.capacity());
          ids.reserve(std::max(required, ids.capacity() + growth));
          ++th.witness_buffer_growths;
          th.witness_reserve_ns += elapsed(replay);
        }
        const auto* storage = ids.data();
        rg::OutputDigest replayed;
        auto i = b;
        for (; i < e && ids.size() < required; ++i, ++th.witness_pieces) add(replayed, execute(i, i + 1, &ids));
        if (ids.size() != required || storage != ids.data() || replayed.residue != counted.residue ||
            replayed.residue_sum != counted.residue_sum || replayed.structural != counted.structural ||
            (i == e && !equal(replayed, counted)))
          throw std::runtime_error("witness replay mismatch");
        ++th.witness_calls;
        th.witness_ns += elapsed(replay);
        th.witness_build_ns += th.build_ns - old_build;
      }
      th.witnesses = slot.ids.size();
    } catch (...) {
      slot.error = std::current_exception();
      stop.store(true);
    }
    th.cpu_end = bench_host::current_cpu();
    th.wall_ns += elapsed(begin);
    tel.threads[id] = th;
  };
  std::vector<std::thread> threads;
  threads.reserve(count);
  try {
    for (std::uint32_t i = 0; i < count; ++i) threads.emplace_back(worker, i);
  } catch (...) {
    stop.store(true);
    ready.count_down(static_cast<std::ptrdiff_t>(count - threads.size()));
    for (auto& t : threads) t.join();
    throw;
  }
  for (auto& t : threads) t.join();
  tel.run_ns = elapsed(run_start);
  for (auto& slot : slots) if (slot.error) std::rethrow_exception(slot.error);
  if (stop.load()) throw std::runtime_error("PinFailed");
  const auto merge = Clock::now();
  for (const auto& slot : slots) add(result.digest, slot.digest);
  if (witness) {
    result.witnesses.reserve(static_cast<std::size_t>(result.digest.residue));
    for (const auto& slot : slots)
      result.witnesses.insert(result.witnesses.end(), slot.ids.begin(), slot.ids.end());
    std::sort(result.witnesses.begin(), result.witnesses.end());
  }
  tel.merge_ns = elapsed(merge);
  return result;
}
}  // namespace ter::phase2
