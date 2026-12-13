#include "ter_ips2ra_compat.hpp"
#include "ter_parallel_baselines.hpp"
#include "ter_bench_host.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <latch>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>

namespace ter::phase2 {
namespace {

// Upstream ef34076 parallelGetLevels writes one std::vector<bool> bit
// per stripe, potentially racing on a shared word. The public thread-pool
// interface lets us order those writes without patching the donor. Only
// when the serial sample has a constant first or last byte (parallel.hpp:
// adjust_levels) is this scan executed. Hand off the mutex at its first
// barrier. All subsequent barriers and all partitions stay parallel.
struct Sampling {
  bool observing = false;
  std::uint64_t any = 0U;
  std::uint64_t all = ~std::uint64_t{0};
};

struct Key {
  Sampling* sample;
  std::uint64_t operator()(const SortEntry& v) const noexcept {
    if (sample != nullptr && sample->observing) {
      sample->any |= v.key;
      sample->all &= v.key;
    }
    return v.key;
  }
};

struct Pool {
  struct Sync {
    ips2ra::ThreadJoiningThreadPool::Sync& inner;
    std::mutex stripe;
    std::atomic<int> remaining{0};

    void barrier() {
      // The first barrier cannot complete before every worker has
      // released the stripe and remaining has reached zero.
      if (remaining.load(std::memory_order_relaxed) != 0) {
        remaining.fetch_sub(1, std::memory_order_relaxed);
        stripe.unlock();
      }
      inner.barrier();
    }
  };

  explicit Pool(ips2ra::ThreadJoiningThreadPool& pool) : team(pool), gate{pool.sync(), {}, 0} {}
  ips2ra::ThreadJoiningThreadPool& team;
  Sync gate;
  Sampling sample;
  int numThreads() const { return team.numThreads(); }
  Sync& sync() { return gate; }

  template <class F>
  void operator()(F&& init) {
    // Upstream creates each thread's local data here, before any
    // collective barrier. Rethrow failures only once all workers return.
    std::array<std::exception_ptr, ap::kMaxThreads> errors{};
    team([&](int id, int count) {
      try {
        init(id, count);
      } catch (...) {
        errors[static_cast<std::size_t>(id)] = std::current_exception();
      }
    });
    for (const auto& error : errors) {
      if (error) {
        std::rethrow_exception(error);
      }
    }
    sample.observing = true;
  }

  template <class F>
  void operator()(F&& sort, const int count) {
    sample.observing = false;
    const std::uint64_t changed = sample.any ^ sample.all;
    const bool adjust = (changed >> 56U) == 0U || (changed & 255U) == 0U;
    gate.remaining.store(adjust ? count : 0, std::memory_order_relaxed);
    team([&](int id, int n) {
      if (adjust) {
        gate.stripe.lock();
      }
      sort(id, n);
    }, count);
  }
};

void sort_family(std::vector<SortEntry>& out, ips2ra::ThreadJoiningThreadPool* team) {
  if (out.size() < 2U) {
    return;  // upstream insertionSort assumes a nonempty range
  }
  auto* const begin = out.data();
  auto* const end = begin + out.size();
  if (team == nullptr) {
    ips2ra::sort(begin, end, Key{nullptr});
  } else {
    Pool pool(*team);
    ips2ra::parallel::sort(begin, end, Key{&pool.sample}, pool);
  }
  // Stripe-local sortedness does not imply global order. Refuse a bad
  // return even if the join would coincidentally yield the same digest.
  if (!std::is_sorted(begin, end, [](const SortEntry& a, const SortEntry& b) { return a.key < b.key; })) {
    throw std::runtime_error("IPS2Ra returned unordered keys");
  }
}

}  // namespace

void prepare_sorted(const mr8::Dataset& data, const rg::RootIndex& index, const a64::FamilyKeys& keys,
                    const Options& options, Sorted& sorted, std::vector<ap::ThreadTelemetry>& workers) {
  const auto n = options.threads;
  if (n == 0U || n > ap::kMaxThreads || workers.size() < n || (!options.cpus.empty() && options.cpus.size() < n)) {
    throw std::invalid_argument("invalid IPS2Ra team");
  }
  std::array<bool, rg::kFamilies> use_x{}, use_y{};
  for (std::uint32_t s = 0; s < rg::kFamilies; ++s) {
    for (std::uint32_t t = 0; t < rg::kFamilies; ++t) {
      if (index.active(s, t)) {
        use_x[t] = true;
        use_y[(s + t) & 63U] = true;
      }
    }
  }
  std::size_t space = options.memory_limit_bytes;
  std::size_t largest = 0U;
  for (std::uint32_t f = 0; f < rg::kFamilies; ++f) {
    for (const auto count : {use_x[f] ? data.x_family[f].size() : 0U, use_y[f] ? data.y_family[f].size() : 0U}) {
      if (count > space / sizeof(SortEntry)) {
        throw std::length_error("IPS2Ra posting storage exceeds limit");
      }
      space -= count * sizeof(SortEntry);
      largest = std::max(largest, count);
    }
  }

  const auto posting_bytes = options.memory_limit_bytes - space;
  // Only one family has live IPS2Ra scratch at a time. Preflight the
  // guaranteed block and local-data allocations in addition to postings.
  // This is a lower bound: TBB queues and recursive subpools are dynamic.
  using Cfg = ips2ra::ExtendedConfig<SortEntry*, Key>;
  using Sorter = ips2ra::detail::Sorter<Cfg>;
  constexpr auto small = static_cast<std::size_t>(Cfg::kSmallestSortSize * Cfg::kSmallestSortMultiplier);
  constexpr auto min_parallel = static_cast<std::size_t>(Cfg::kBlockSizeInBytes * Cfg::kMinParallelBlocksPerThread);
  if (largest > small) {
    const auto parallel = n > 1U && largest * sizeof(SortEntry) >= n * min_parallel;
    const auto count = parallel ? n : 1U;
    constexpr auto per_thread = static_cast<std::size_t>(Sorter::BufferStorage::kPerThread)
                              + sizeof(Sorter::LocalData) + Cfg::kDataAlignment
                              + 4096U;  // donor PrivateQueue reserves at least one page
    const auto scratch = count * per_thread + Cfg::kDataAlignment
                       + (parallel ? sizeof(Sorter::SharedData) + Cfg::kDataAlignment : 0U);
    if (scratch > space) {
      throw std::length_error("IPS2Ra top-level scratch exceeds limit");
    }
  }

  // One team for all selected families. No nested OS threads: upstream
  // subpools enlist the same workers. Pin every worker before sorting.
  std::optional<ips2ra::ThreadJoiningThreadPool> team;
  std::exception_ptr error;
  std::atomic<bool> failed{false};
  std::latch ready(n);
  std::latch start(1);
  const auto worker = [&](const std::uint32_t id) {
    if (!options.cpus.empty() && (!pin(options.cpus[id]) || bench_host::current_cpu() != options.cpus[id])) {
      failed.store(true, std::memory_order_relaxed);
    }
    ready.count_down();
    start.wait();
    if (failed.load(std::memory_order_relaxed)) {
      return;
    }
    const auto begin = std::chrono::steady_clock::now();
    if (id != 0U) {
      team->join(static_cast<int>(id));
    } else {
      try {
        const auto fill = [&](std::vector<SortEntry>& out, const auto& postings, std::size_t list, std::uint32_t f) {
          out.resize(postings.size());
          for (std::size_t i = 0; i < postings.size(); ++i) {
            out[i] = {packed_key(keys, list, f, i), postings[i].id};
          }
          sort_family(out, team ? &*team : nullptr);
        };
        for (std::uint32_t f = 0; f < rg::kFamilies; ++f) {
          if (use_x[f]) {
            fill(sorted.x[f], data.x_family[f], 1U, f);
          }
          if (use_y[f]) {
            fill(sorted.y[f], data.y_family[f], 2U, f);
          }
        }
      } catch (...) {
        error = std::current_exception();
      }
      if (team) {
        team->release_threads();
      }
    }
    const auto elapsed = std::chrono::steady_clock::now() - begin;
    const auto ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
    workers[id].build_ns += ns;
    workers[id].wall_ns += ns;
    if (!options.cpus.empty() && bench_host::current_cpu() != options.cpus[id])
      failed.store(true, std::memory_order_relaxed);
  };
  std::vector<std::jthread> pool;
  pool.reserve(n);
  try {
    for (std::uint32_t i = 0U; i < n; ++i) {
      pool.emplace_back(worker, i);
    }
    ready.wait();
    if (failed.load(std::memory_order_relaxed)) {
      throw std::runtime_error("IPS2Ra worker pin failed");
    }
    if (n > 1U) {
      team.emplace(static_cast<int>(n));
    }
  } catch (...) {
    failed.store(true, std::memory_order_relaxed);
    start.count_down();
    throw;  // jthreads join before the latches are destroyed
  }
  start.count_down();
  pool.clear();
  if (failed.load(std::memory_order_relaxed)) throw std::runtime_error("IPS2Ra sort CPU mismatch");
  if (error) {
    std::rethrow_exception(error);
  }
  // The arrays are shared, so account for their payload exactly once.
  workers[0].index_bytes_sum += posting_bytes;
  workers[0].index_bytes_max = std::max<std::uint64_t>(workers[0].index_bytes_max, posting_bytes);
}

void merge_cell(const mr8::Dataset& data, const a64::FamilyKeys& keys, const Sorted& sorted,
                const std::uint32_t s, const std::uint32_t t, rg::RootSink& sink) {
  const auto& q = data.q_family[s];
  const auto& x = sorted.x[t];
  const auto& y = sorted.y[(s + t) & 63U];
  if (x.empty() || y.empty()) {
    return;
  }
  // The low-six-bit family sum contributes kappa. The remaining domain
  // has at most 63 bits, so even the largest unreduced sum fits uint64_t.
  const auto modulus = std::uint64_t{1} << (keys.full_bits - 6U);
  const auto mask = modulus - 1U;
  for (std::size_t qi = 0U; qi < q.size(); ++qi) {
    const auto shift = (packed_key(keys, 0U, s, qi) + ((s + t) >> 6U)) & mask;
    // Addition modulo M rotates X: the wrapped suffix comes first.
    const auto cut = std::lower_bound(x.begin(), x.end(), modulus - shift,
                                      [](const SortEntry& a, std::uint64_t b) { return a.key < b; });
    auto yi = y.begin();
    const auto scan = [&](auto xi, const auto end) {
      while (xi != end && yi != y.end()) {
        const auto key = (xi->key + shift) & mask;
        if (key < yi->key) {
          ++xi;
        } else if (yi->key < key) {
          ++yi;
        } else {
          const auto first = yi;
          do {
            ++yi;
          } while (yi != y.end() && yi->key == key);
          do {
            for (auto it = first; it != yi; ++it) {
              sink.emit_triple(q[qi].id, xi->id, it->id);
            }
            ++xi;
          } while (xi != end && ((xi->key + shift) & mask) == key);
        }
      }
    };
    scan(cut, x.end());
    scan(x.begin(), cut);
  }
}

}  // namespace ter::phase2
