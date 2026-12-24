// JPDC Phase 2b hardware bound (PHASE_PLANS.txt): this host's peak memory
// bandwidth and peak AVX2 64-bit integer throughput, at the Phase 3 thread
// counts and with the Phase 2/3 processor order (arwlf_parallel::cpu_classes:
// favored P-cores first, then E-cores).  Nothing here touches the root; the
// README turns these peaks into the one-pass and per-pair bounds.
//
// Every measurement is time-bounded: all T pinned workers start at one barrier
// and run until the main thread raises `stop` after --window-ms, checking it
// after every 64 KiB block (bandwidth) or 2^14 iterations (ALU).  Rate = work
// summed over the workers / (latest end - earliest start), so a slower core
// lowers the aggregate instead of being cut off.  One warm-up window per
// (kernel, threads) is discarded; the row keeps every timed repeat.
//
// Kernels (STREAM byte convention: bytes the kernel names, without the
// write-allocate read a cached store also causes):
//   read  s += b[i]          8 B per element
//   copy  a[i] = b[i]        16 B per element
//   add   a[i] = b[i] + c[i] 24 B per element
//   alu   12 independent ymm chains of vpaddq then vpxor with run-time
//         operands (not foldable); counts 64-bit lane operations.
// Three 512 MiB arrays (1.5 GiB, about 40x this host's 36 MiB L3) are split
// into equal per-thread block ranges; a worker wraps inside its own range.

#include "ter_arwlf_parallel.hpp"
#include "ter_bench_host.hpp"
#include "ter_duckdb_root.hpp"

#include <immintrin.h>

#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <fstream>
#include <iostream>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if !defined(__AVX2__)
#error "ter_hw_roofline needs AVX2 (configure with TER_NATIVE_OPT=ON)"
#endif
#ifndef TER_PHASE2B_BUILD
#define TER_PHASE2B_BUILD "unknown"
#endif

namespace {

namespace d = ter::duckdb_root;
namespace host = ter::bench_host;
namespace ap = ter::arwlf_parallel;
using Clock = std::chrono::steady_clock;

constexpr std::size_t kElems = std::size_t{1} << 26U;  // 512 MiB of uint64 per array
constexpr std::size_t kBlockElems = 8192U;             // 64 KiB of one array
constexpr std::size_t kBlocks = kElems / kBlockElems;
constexpr std::uint64_t kAluBatch = 1U << 14U;         // iterations between stop checks
constexpr std::uint64_t kAluLaneOpsPerIter = 12U * 2U * 4U;
constexpr int kExitNotApplicable = 5;

enum class Kernel { Read, Copy, Add, Alu };
constexpr Kernel kKernels[] = {Kernel::Read, Kernel::Copy, Kernel::Add, Kernel::Alu};

const char* name(const Kernel k) {
  switch (k) {
    case Kernel::Read: return "read";
    case Kernel::Copy: return "copy";
    case Kernel::Add: return "add";
    case Kernel::Alu: return "alu";
  }
  return "?";
}

// Bytes per element moved by a bandwidth kernel; 0 for the ALU kernel.
std::uint64_t bytes_per_elem(const Kernel k) {
  return k == Kernel::Read ? 8U : k == Kernel::Copy ? 16U : k == Kernel::Add ? 24U : 0U;
}

struct AlignedFree {
  void operator()(std::uint64_t* p) const noexcept { ::operator delete[](p, std::align_val_t{64}); }
};
using Array = std::unique_ptr<std::uint64_t[], AlignedFree>;

Array make_array() {
  return Array(static_cast<std::uint64_t*>(::operator new[](kElems * sizeof(std::uint64_t), std::align_val_t{64})));
}

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)  // the padding is the point: one line per worker
#endif
struct alignas(64) Result {
  Clock::time_point start, end;
  std::uint64_t work = 0;  // elements (bandwidth) or iterations (ALU)
  std::uint64_t sink = 0;  // keeps the read and ALU results observable
  int cpu_start = -1, cpu_end = -1;
};
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

struct Shared {
  explicit Shared(const std::ptrdiff_t parties) : sync(parties) {}
  std::barrier<> sync;
  std::atomic<bool> stop{false};
  Kernel kernel = Kernel::Read;  // written by main before the start barrier
  bool quit = false;
  std::uint64_t* a = nullptr;
  const std::uint64_t* b = nullptr;
  const std::uint64_t* c = nullptr;
  std::uint64_t alu_add = 0, alu_xor = 0;  // run-time operands
};

// One window of `k` over blocks [first, last) of the arrays, wrapping.
void run_window(Shared& s, const std::size_t first, const std::size_t last, Result& r) {
  std::uint64_t work = 0;
  std::uint64_t sink = 0;
  const auto stopped = [&s] { return s.stop.load(std::memory_order_relaxed); };
  r.cpu_start = host::current_cpu();
  r.start = Clock::now();
  if (s.kernel == Kernel::Alu) {
    // Twelve named chains plus two operands: 14 of the 16 ymm registers, so
    // nothing spills and each step is one register-to-register vpaddq + vpxor.
    const __m256i add = _mm256_set1_epi64x(static_cast<long long>(s.alu_add));
    const __m256i mix = _mm256_set1_epi64x(static_cast<long long>(s.alu_xor));
    __m256i v0 = _mm256_set1_epi64x(0), v1 = _mm256_set1_epi64x(1), v2 = _mm256_set1_epi64x(2);
    __m256i v3 = _mm256_set1_epi64x(3), v4 = _mm256_set1_epi64x(4), v5 = _mm256_set1_epi64x(5);
    __m256i v6 = _mm256_set1_epi64x(6), v7 = _mm256_set1_epi64x(7), v8 = _mm256_set1_epi64x(8);
    __m256i v9 = _mm256_set1_epi64x(9), v10 = _mm256_set1_epi64x(10), v11 = _mm256_set1_epi64x(11);
    do {
      for (std::uint64_t it = 0; it < kAluBatch; ++it) {
        v0 = _mm256_xor_si256(_mm256_add_epi64(v0, add), mix);
        v1 = _mm256_xor_si256(_mm256_add_epi64(v1, add), mix);
        v2 = _mm256_xor_si256(_mm256_add_epi64(v2, add), mix);
        v3 = _mm256_xor_si256(_mm256_add_epi64(v3, add), mix);
        v4 = _mm256_xor_si256(_mm256_add_epi64(v4, add), mix);
        v5 = _mm256_xor_si256(_mm256_add_epi64(v5, add), mix);
        v6 = _mm256_xor_si256(_mm256_add_epi64(v6, add), mix);
        v7 = _mm256_xor_si256(_mm256_add_epi64(v7, add), mix);
        v8 = _mm256_xor_si256(_mm256_add_epi64(v8, add), mix);
        v9 = _mm256_xor_si256(_mm256_add_epi64(v9, add), mix);
        v10 = _mm256_xor_si256(_mm256_add_epi64(v10, add), mix);
        v11 = _mm256_xor_si256(_mm256_add_epi64(v11, add), mix);
      }
      work += kAluBatch;
    } while (!stopped());
    const __m256i acc = _mm256_add_epi64(
        _mm256_add_epi64(_mm256_add_epi64(_mm256_add_epi64(v0, v1), _mm256_add_epi64(v2, v3)),
                         _mm256_add_epi64(_mm256_add_epi64(v4, v5), _mm256_add_epi64(v6, v7))),
        _mm256_add_epi64(_mm256_add_epi64(v8, v9), _mm256_add_epi64(v10, v11)));
    sink = static_cast<std::uint64_t>(_mm256_extract_epi64(acc, 0) ^ _mm256_extract_epi64(acc, 3));
  } else {
    std::size_t block = first;
    __m256i s0 = _mm256_setzero_si256(), s1 = s0, s2 = s0, s3 = s0;
    do {
      const std::size_t lo = block * kBlockElems;
      const std::size_t hi = lo + kBlockElems;
      switch (s.kernel) {
        case Kernel::Read:
          for (std::size_t i = lo; i < hi; i += 16U) {
            s0 = _mm256_add_epi64(s0, _mm256_load_si256(reinterpret_cast<const __m256i*>(s.b + i)));
            s1 = _mm256_add_epi64(s1, _mm256_load_si256(reinterpret_cast<const __m256i*>(s.b + i + 4U)));
            s2 = _mm256_add_epi64(s2, _mm256_load_si256(reinterpret_cast<const __m256i*>(s.b + i + 8U)));
            s3 = _mm256_add_epi64(s3, _mm256_load_si256(reinterpret_cast<const __m256i*>(s.b + i + 12U)));
          }
          break;
        case Kernel::Copy:
          for (std::size_t i = lo; i < hi; i += 4U) {
            _mm256_store_si256(reinterpret_cast<__m256i*>(s.a + i),
                               _mm256_load_si256(reinterpret_cast<const __m256i*>(s.b + i)));
          }
          break;
        case Kernel::Add:
          for (std::size_t i = lo; i < hi; i += 4U) {
            _mm256_store_si256(reinterpret_cast<__m256i*>(s.a + i),
                               _mm256_add_epi64(_mm256_load_si256(reinterpret_cast<const __m256i*>(s.b + i)),
                                                _mm256_load_si256(reinterpret_cast<const __m256i*>(s.c + i))));
          }
          break;
        case Kernel::Alu: break;
      }
      work += kBlockElems;
      if (++block == last) { block = first; }
    } while (!stopped());
    const __m256i acc = _mm256_add_epi64(_mm256_add_epi64(s0, s1), _mm256_add_epi64(s2, s3));
    sink = static_cast<std::uint64_t>(_mm256_extract_epi64(acc, 0) ^ _mm256_extract_epi64(acc, 3));
  }
  r.end = Clock::now();
  r.cpu_end = host::current_cpu();
  r.work = work;
  r.sink = sink;
}

struct Args {
  std::string out;
  std::uint32_t repeats = 7U;
  std::uint32_t window_ms = 1000U;
  std::vector<std::uint32_t> threads{1U, 2U, 4U, 8U, 12U, 16U, 20U, 24U};
};

Args parse(const int argc, char** const argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    const auto eq = arg.find('=');
    const std::string key = arg.substr(0, eq);
    const std::string val = eq == std::string::npos ? std::string{} : arg.substr(eq + 1U);
    if (key == "--out") { a.out = val; }
    else if (key == "--repeats") { a.repeats = d::number<std::uint32_t>(val); }
    else if (key == "--window-ms") { a.window_ms = d::number<std::uint32_t>(val); }
    else if (key == "--threads") {
      a.threads.clear();
      for (const std::uint32_t n : d::parse_ids(val)) { a.threads.push_back(n); }
    } else { throw std::invalid_argument("invalid option " + arg); }
  }
  if (a.out.empty() || a.repeats == 0U || a.window_ms < 100U || a.threads.empty() ||
      std::any_of(a.threads.begin(), a.threads.end(), [](const std::uint32_t n) { return n == 0U; })) {
    throw std::invalid_argument("usage: --out=FILE [--repeats=N] [--window-ms>=100] [--threads=1,2,...]");
  }
  if (std::ifstream(a.out).good()) { throw std::invalid_argument("--out exists"); }
  return a;
}

int run(const Args& a) {
  if (std::string(TER_PHASE2B_BUILD) != "Release") {
    std::cerr << "not applicable: build " << TER_PHASE2B_BUILD << ", Release required\n";
    return kExitNotApplicable;
  }
  if (host::ac_line_status() != 1) {
    std::cerr << "not applicable: not on AC power\n";
    return kExitNotApplicable;
  }
  const ap::CpuClasses classes = ap::cpu_classes();
  std::vector<int> order = classes.performance;
  order.insert(order.end(), classes.efficiency.begin(), classes.efficiency.end());
  const std::uint32_t max_threads = *std::max_element(a.threads.begin(), a.threads.end());
  if (order.size() < max_threads || max_threads > kBlocks) {
    std::cerr << "not applicable: " << order.size() << " classified processors, " << max_threads << " requested\n";
    return kExitNotApplicable;
  }

  const Array arr_a = make_array(), arr_b = make_array(), arr_c = make_array();
  for (std::size_t i = 0; i < kElems; ++i) {  // first touch: every page committed before timing
    arr_a[i] = 0U;
    arr_b[i] = i;
    arr_c[i] = ~i;
  }
  const std::string exe_sha = d::executable_sha256();
  std::ofstream out(a.out, std::ios::binary);
  if (!out) { throw std::runtime_error("cannot create " + a.out); }

  for (const std::uint32_t t : a.threads) {
    Shared s(static_cast<std::ptrdiff_t>(t) + 1);
    s.a = arr_a.get();
    s.b = arr_b.get();
    s.c = arr_c.get();
    volatile std::uint64_t add_op = 0x9E3779B97F4A7C15ULL, xor_op = 0xD1B54A32D192ED03ULL;
    s.alu_add = add_op;
    s.alu_xor = xor_op;
    std::vector<Result> results(t);
    std::vector<char> pinned(t, 0);
    std::vector<std::thread> workers;
    workers.reserve(t);
    for (std::uint32_t w = 0; w < t; ++w) {
      const int cpu = order[w];
      const std::size_t first = kBlocks * w / t, last = kBlocks * (w + 1U) / t;
      workers.emplace_back([&s, &results, &pinned, w, cpu, first, last] {
        pinned[w] = static_cast<char>(
            SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << static_cast<unsigned>(cpu)) != 0 ? 1 : 0);
        for (;;) {
          s.sync.arrive_and_wait();
          if (s.quit) { return; }
          if (pinned[w] != 0) { run_window(s, first, last, results[w]); }
          s.sync.arrive_and_wait();
        }
      });
    }
    // A row is written only when every window of it ran pinned, on AC.
    std::string failure;
    for (const Kernel k : kKernels) {
      std::vector<double> rates;
      for (std::uint32_t rep = 0; rep <= a.repeats && failure.empty(); ++rep) {  // rep 0: warm-up
        s.kernel = k;
        s.stop.store(false, std::memory_order_relaxed);
        const int ac_before = host::ac_line_status();
        s.sync.arrive_and_wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(a.window_ms));
        s.stop.store(true, std::memory_order_relaxed);
        s.sync.arrive_and_wait();
        if (ac_before != 1 || host::ac_line_status() != 1) { failure = "AC power lost"; }
        Clock::time_point first_start = results[0].start, last_end = results[0].end;
        std::uint64_t work = 0;
        for (std::uint32_t w = 0; w < t; ++w) {
          const Result& r = results[w];
          if (pinned[w] == 0 || r.cpu_start != order[w] || r.cpu_end != order[w]) {
            failure = "worker " + std::to_string(w) + " not on CPU " + std::to_string(order[w]);
          }
          first_start = std::min(first_start, r.start);
          last_end = std::max(last_end, r.end);
          work += r.work;
        }
        if (rep == 0U || !failure.empty()) { continue; }
        const double seconds = std::chrono::duration<double>(last_end - first_start).count();
        const double units = k == Kernel::Alu ? static_cast<double>(work * kAluLaneOpsPerIter)
                                              : static_cast<double>(work * bytes_per_elem(k));
        rates.push_back(units / seconds / 1e9);
      }
      if (!failure.empty()) { break; }
      std::vector<double> sorted = rates;
      std::sort(sorted.begin(), sorted.end());
      std::string reps = "[", cpus = "[";
      for (std::size_t i = 0; i < rates.size(); ++i) { reps += (i ? "," : "") + d::fixed(rates[i], 3); }
      for (std::uint32_t w = 0; w < t; ++w) { cpus += (w ? "," : "") + std::to_string(order[w]); }
      std::uint64_t sink = 0;
      for (const Result& r : results) { sink ^= r.sink; }
      d::Json j;
      j.str("utc", d::utc_now()).str("probe", "hw_roofline_v1").str("kernel", name(k)).u64("threads", t)
          .str("unit", k == Kernel::Alu ? "G 64-bit lane ops/s" : "GB/s (1e9 bytes)")
          .num("best", sorted.back(), 3).num("median", sorted[sorted.size() / 2U], 3).num("min", sorted.front(), 3)
          .raw("repeats", reps + "]").raw("cpus", cpus + "]").u64("window_ms", a.window_ms)
          .u64("array_mib", kElems * sizeof(std::uint64_t) >> 20U).u64("block_kib", kBlockElems * 8U >> 10U)
          .str("sink", d::hex(sink)).str("git_commit", TER_CONFIGURE_TIME_COMMIT)
          .i64("git_dirty_at_configure", TER_CONFIGURE_TIME_DIRTY).str("executable_sha256", exe_sha)
          .str("compiler", d::compiler()).str("build", TER_PHASE2B_BUILD)
          .num("physical_ram_mib", d::physical_ram_mib(), 0);
      out << j.done() << '\n' << std::flush;
      if (!out) { throw std::runtime_error("cannot write " + a.out); }
      std::cout << name(k) << " T=" << t << " best " << d::fixed(sorted.back(), 2) << " median "
                << d::fixed(sorted[sorted.size() / 2U], 2) << (k == Kernel::Alu ? " G lane-ops/s\n" : " GB/s\n");
    }
    s.quit = true;
    s.sync.arrive_and_wait();
    for (std::thread& w : workers) { w.join(); }
    if (!failure.empty()) {
      std::cerr << "failed (T=" << t << "): " << failure << "; no row for this kernel\n";
      return 6;
    }
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    return run(parse(argc, argv));
  } catch (const std::invalid_argument& e) {
    std::cerr << "input: " << e.what() << '\n';
    return 3;
  } catch (const std::exception& e) {
    std::cerr << "failed: " << e.what() << '\n';
    return 6;
  }
}
