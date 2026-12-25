#include "ter_arwlf_solve.hpp"

#include "ter_root_capture_adapter.hpp"
#include "ter_root_generalization_workload.hpp"
#include "ter_root_snapshot.hpp"
#include "ter_translated_tag_dataset.hpp"

#include "ter/full_ter.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace ter::arwlf_solve {

namespace {

namespace a64 = ter::a64;
namespace ap = ter::arwlf_parallel;
namespace aw = ter::arwlf;
namespace rg = ter::root_generalization;
namespace rs = ter::root_snapshot;
namespace tt = ter::translated_tag;
namespace wr = ter::arwlf_whole_root;

using Clock = std::chrono::steady_clock;

[[nodiscard]] double ms_since(const Clock::time_point start) noexcept {
  return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

AttemptOutcome fail(AttemptOutcome outcome, const Status status, std::string message) {
  outcome.status = status;
  outcome.message = std::move(message);
  std::vector<ReferenceTernaryVector>().swap(outcome.parents);
  outcome.planted_found = false;
  return outcome;
}

// Step 1's products.  The radix tables are allocated only for the serial
// DISPATCH path; they live here so that they are released with the workload.
struct Root {
  std::unique_ptr<rg::Workload> workload;
  a64::FamilyKeys keys;
  rg::RootIndex index;
  rg::RadixTables tables;
  std::uint64_t header_checksum = 0;
};

// Step 1: loads the snapshot, builds the family keys and the index and selects
// all 4096 microproblems.  Sets n, seed, load_ms and keys_ms (keys + index).
// Returns null, with `out` failed, if the root cannot be run.
std::unique_ptr<Root> prepare(const std::string& snapshot_path, AttemptOutcome& out) {
  auto root = std::make_unique<Root>();
  auto start = Clock::now();
  // The frozen loader allocates from the header before checking the file
  // length, and its Workload does not retain the attempt or list checksums.
  // Bound those allocations and keep the identity for the independent reload.
  rs::Header header{};
  {
    std::ifstream file(snapshot_path, std::ios::binary | std::ios::ate);
    const std::streamoff bytes = file.tellg();
    if (bytes < static_cast<std::streamoff>(sizeof(header)) ||
        !file.seekg(0).read(reinterpret_cast<char*>(&header), sizeof(header)) ||
        header.n == 0U || header.n > 32U * rs::kMaxWords32 || header.record_bytes == 0U ||
        header.attempt_seed != header.seed + header.attempt) {
      out = fail(std::move(out), Status::InvalidConfiguration, "unreadable or inconsistent snapshot header");
      return nullptr;
    }
    std::uint64_t remaining = static_cast<std::uint64_t>(bytes) - sizeof(header);
    for (const auto count : header.entries) {
      if (!root_partition_bench::capture_list_size_fits_entry_id(count) || count > remaining / header.record_bytes) {
        out = fail(std::move(out), Status::InvalidConfiguration, "snapshot list exceeds file or entry limit");
        return nullptr;
      }
      remaining -= count * header.record_bytes;
    }
  }
  root->workload = rg::load_snapshot_workload(snapshot_path, /*with_authority=*/true);
  out.load_ms = ms_since(start);
  const rg::Workload& workload = *root->workload;
  out.n = workload.n;
  out.seed = workload.seed;
  // The loader publishes n only after the snapshot passes validation.
  // Preserve the attempt even when the backend does not apply.
  if (workload.n != 0U) {
    out.attempt = header.attempt;
    out.attempt_seed = header.attempt_seed;
  }
  switch (workload.status) {
    case rg::WorkloadStatus::Completed:
      break;
    case rg::WorkloadStatus::NotApplicable:
      out = fail(std::move(out), Status::NotApplicable, workload.status_detail);
      return nullptr;
    case rg::WorkloadStatus::ResourceLimit:
      out = fail(std::move(out), Status::ResourceLimit, workload.status_detail);
      return nullptr;
    case rg::WorkloadStatus::Failed:
      out = fail(std::move(out), Status::InvalidConfiguration, workload.status_detail);
      return nullptr;
  }
  root->header_checksum = header.header_checksum;
  if (!workload.authority.ok) {
    out = fail(std::move(out), Status::InvalidConfiguration, "authority tables unavailable: " + workload.authority.message);
    return nullptr;
  }
  start = Clock::now();
  root->keys = a64::build_family_keys(workload);
  if (!root->keys.ok) {
    out = fail(std::move(out), Status::NotApplicable, "full root keys unavailable for this snapshot");
    return nullptr;
  }
  // FamilyKeys owns its reordered copies. Drop the entry-order keys before
  // allocating the index, which already selects every microproblem.
  root->workload->key_lo = {};
  root->workload->key_hi = {};
  rg::build_root_index(*workload.data, root->index);
  out.keys_ms = ms_since(start);
  return root;
}

// Steps 3-5 after a completed root pass whose digest is already in out.digest.
// `root` is released after step 3, before the raw snapshot is reloaded.
AttemptOutcome finish(const std::string& snapshot_path, AttemptOutcome out, std::unique_ptr<Root> root,
                      std::vector<wr::Witness> witnesses) {
  if (out.digest.directory_misses != 0U || out.digest.residual_mismatches != 0U ||
      witnesses.size() != out.digest.residue) {
    return fail(std::move(out), Status::InvariantViolation, "root sink reports directory misses or an inconsistent count");
  }
  // --- 3: the root's structural rule ------------------------------------------
  // The root's structural rule is solve_full_ter's (DigitCounts{0, n/2, n/2}):
  // the digit sum of the three entries is binary with weight n/2.  The sink's
  // structural count is not used: tt::structural_parent_valid tests the
  // FiniteSanity shape's level-1 distribution, which no binary root parent has.
  // Compact in place. The write position never passes the current witness.
  std::size_t accepted = 0U;
  {
    const tt::AuthorityTables& authority = root->workload->authority;
    const std::uint32_t n = authority.n;
    for (const wr::Witness& w : witnesses) {
      for (std::size_t list = 0U; list < w.size(); ++list) {
        if (w[list] >= authority.list_sizes[list]) {
          return fail(std::move(out), Status::InvariantViolation, "witness refers past the end of a list");
        }
      }
      const std::int8_t* const a = authority.digits[0].data() + static_cast<std::size_t>(w[0]) * n;
      const std::int8_t* const b = authority.digits[1].data() + static_cast<std::size_t>(w[1]) * n;
      const std::int8_t* const c = authority.digits[2].data() + static_cast<std::size_t>(w[2]) * n;
      std::uint32_t weight = 0U;
      bool binary = true;
      for (std::uint32_t i = 0U; i < n && binary; ++i) {
        const int digit = a[i] + b[i] + c[i];
        binary = digit == 0 || digit == 1;
        weight += digit == 1 ? 1U : 0U;
      }
      if (binary && weight == n / 2U) {
        witnesses[accepted++] = w;
      }
    }
    witnesses.resize(accepted);
    out.structural_triples = accepted;
  }
  if (witnesses.empty()) {
    // No parent to rebuild.  The raw reload (about 1 GB at n = 108) would only
    // repeat the loader's checksum and mask validation; rebuild_ms stays 0.
    out.status = Status::NoWitnessThisAttempt;
    return out;
  }
  const auto header_checksum = root->header_checksum;
  root.reset();  // the workload, keys, index and tables are released here

  // --- 4: parents from the raw, checksummed records ------------------------------
  auto start = Clock::now();
  rs::Snapshot snapshot;
  std::string error;
  if (!rs::load(snapshot_path, snapshot, error)) {
    return fail(std::move(out), Status::InvalidConfiguration, "snapshot reload failed: " + error);
  }
  const rs::Header& header = snapshot.header;
  if (header.header_checksum != header_checksum || header.n != out.n || header.seed != out.seed) {
    return fail(std::move(out), Status::InvariantViolation, "snapshot reload disagrees with the loaded workload");
  }
  out.parents.reserve(witnesses.size());
  for (const wr::Witness& w : witnesses) {
    for (std::size_t list = 0U; list < 3U; ++list) {
      if (w[list] >= header.entries[list]) {
        return fail(std::move(out), Status::InvariantViolation, "accepted triple refers past the end of a list");
      }
    }
    ReferenceTernaryVector parent(header.n);
    for (std::uint32_t i = 0U; i < header.n; ++i) {
      const int digit = snapshot.digit(0U, w[0], i) + snapshot.digit(1U, w[1], i) + snapshot.digit(2U, w[2], i);
      if (digit < -1 || digit > 1) {
        return fail(std::move(out), Status::InvariantViolation, "an accepted triple's parent digit leaves {-1, 0, +1}");
      }
      parent[i] = static_cast<std::int8_t>(digit);
    }
    out.parents.push_back(std::move(parent));
  }
  std::sort(out.parents.begin(), out.parents.end());
  out.parents.erase(std::unique(out.parents.begin(), out.parents.end()), out.parents.end());
  out.rebuild_ms = ms_since(start);

  // --- 5: every parent against the original instance ---------------------------
  start = Clock::now();
  const Instance instance = rg::authentic_instance(header.n, header.seed);
  if (instance.n != header.n || instance.planted_root.size() != header.n) {
    return fail(std::move(out), Status::InvalidConfiguration, "the attempt's instance could not be rebuilt");
  }
  for (const ReferenceTernaryVector& parent : out.parents) {
    const OperationResult verified = verify_full_ter_witness(instance, parent);
    if (verified.status == Status::ResourceLimit) {
      return fail(std::move(out), Status::ResourceLimit, verified.message);
    }
    if (verified.status != Status::Completed) {
      return fail(std::move(out), Status::InvariantViolation, "a root parent failed witness verification: " + verified.message);
    }
    out.planted_found = out.planted_found || std::equal(parent.begin(), parent.end(), instance.planted_root.begin());
  }
  out.verify_ms = ms_since(start);
  out.status = Status::Found;
  return out;
}

}  // namespace

AttemptOutcome solve_attempt(const std::string& snapshot_path, const wr::Backend backend) {
  AttemptOutcome out;
  out.backend = wr::label(backend);
  // The underlying selection switch has no default. Reject unknown enum
  // values before an empty pass can be mistaken for an exhaustive attempt.
  if (wr::parse_backend(out.backend) != backend) {
    return fail(std::move(out), Status::InvalidConfiguration, "unknown root backend");
  }
  std::unique_ptr<Root> root = prepare(snapshot_path, out);
  if (!root) {
    return out;
  }
  if (backend == wr::Backend::Dispatch) {
    const auto start = Clock::now();
    root->tables.allocate();
    out.keys_ms += ms_since(start);
  }

  // --- 2: the backend pass --------------------------------------------------------
  wr::Pass pass = wr::run_selection(backend, *root->workload->data, root->index, root->keys, root->tables,
                                    root->workload->authority);
  out.root_ms = pass.ms;
  out.digest = pass.digest;
  if (backend == wr::Backend::Dispatch) {
    out.dispatch_ran = aw::backend_label(pass.dispatch.ran);
  }
  if (backend == wr::Backend::Arwlf && pass.arwlf_status == aw::Status::NotApplicable) {
    return fail(std::move(out), Status::NotApplicable, "ARWLF is not applicable to this root (too few residual bits)");
  }
  if (backend == wr::Backend::Arwlf && pass.arwlf_status != aw::Status::Completed) {
    return fail(std::move(out), Status::InvariantViolation, "ARWLF did not complete the root");
  }
  return finish(snapshot_path, std::move(out), std::move(root), std::move(pass.witnesses));
}

AttemptOutcome solve_attempt_parallel(const std::string& snapshot_path, ap::Options options, ParallelRecord& record) {
  record = {};
  AttemptOutcome out;
  out.backend = "arwlf_parallel";
  std::unique_ptr<Root> root = prepare(snapshot_path, out);
  if (!root) {
    return out;
  }
  auto start = Clock::now();
  const ap::FamilyStats stats = ap::family_stats(root->keys);
  options.stats = &stats;
  out.keys_ms += ms_since(start);

  // --- 2: the parallel pass; the sink is set up as run_selection sets it up -------
  std::vector<wr::Witness> witnesses;
  rg::RootSink sink;
  sink.data = root->workload->data.get();
  sink.index = &root->index;
  sink.authority = &root->workload->authority;
  sink.witnesses = &witnesses;
  start = Clock::now();
  record.status =
      ap::run_arwlf_parallel(*root->workload->data, root->index, root->keys, aw::Config{}, options, sink, &record.telemetry);
  out.root_ms = ms_since(start);
  out.digest = sink.digest;  // unchanged (zero) unless Completed
  switch (record.status) {
    case ap::Status::Completed:
      break;  // the driver appends the witnesses sorted
    case ap::Status::NotApplicable:
      return fail(std::move(out), Status::NotApplicable, "ARWLF is not applicable to this root (too few residual bits)");
    case ap::Status::InvalidConfiguration:
      return fail(std::move(out), Status::InvalidConfiguration, "the parallel driver rejected its options");
    case ap::Status::PinFailed:
      return fail(std::move(out), Status::InvalidConfiguration, "a requested worker pin failed; no work ran");
    case ap::Status::InvariantViolation:
      return fail(std::move(out), Status::InvariantViolation, "the parallel driver did not complete the root");
  }
  return finish(snapshot_path, std::move(out), std::move(root), std::move(witnesses));
}

}  // namespace ter::arwlf_solve
