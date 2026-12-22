#pragma once

// Host state for the single-threaded root benchmarks: AC power, process
// memory, the hybrid CPU's efficiency and scheduling classes, and P-core
// pinning.  Windows only; elsewhere every query reports "unavailable" (-1 or 0)
// and pinning fails, so a pinned label can never be attached to an unpinned run.

#include <algorithm>
#include <cstddef>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#endif

namespace ter::bench_host {

// 1 = on AC, 0 = on battery, -1 = unknown.
[[nodiscard]] inline int ac_line_status() noexcept {
#if defined(_WIN32)
  SYSTEM_POWER_STATUS status{};
  return GetSystemPowerStatus(&status) == 0 ? -1 : static_cast<int>(status.ACLineStatus);
#else
  return -1;
#endif
}

struct Memory {
  double working_set_mib = 0.0;
  double peak_working_set_mib = 0.0;
  double peak_commit_mib = 0.0;  // peak committed private memory (PeakPagefileUsage)
};

[[nodiscard]] inline Memory process_memory() noexcept {
  Memory memory;
#if defined(_WIN32)
  PROCESS_MEMORY_COUNTERS counters{};
  if (GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)) != 0) {
    memory.working_set_mib = static_cast<double>(counters.WorkingSetSize) / (1024.0 * 1024.0);
    memory.peak_working_set_mib = static_cast<double>(counters.PeakWorkingSetSize) / (1024.0 * 1024.0);
    memory.peak_commit_mib = static_cast<double>(counters.PeakPagefileUsage) / (1024.0 * 1024.0);
  }
#endif
  return memory;
}

#if defined(_WIN32)
// A job object that caps the committed private memory of each process in it:
// an allocation past the cap fails instead of paging.  With kill_on_close
// every process in it is terminated when the last job handle closes, which
// includes a crash of the process holding the handle.  Never set kill_on_close
// on a job holding the current process: closing the handle would kill it.
class MemoryJob {
 public:
  MemoryJob() = default;
  MemoryJob(const MemoryJob&) = delete;
  MemoryJob& operator=(const MemoryJob&) = delete;
  ~MemoryJob() {
    if (handle_ != nullptr) { CloseHandle(handle_); }
  }
  // False on any failure; the job is then unusable.
  [[nodiscard]] bool create(const std::size_t cap_bytes, const bool kill_on_close) noexcept {
    handle_ = CreateJobObjectW(nullptr, nullptr);
    if (handle_ == nullptr) { return false; }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_PROCESS_MEMORY | (kill_on_close ? JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE : 0U);
    limits.ProcessMemoryLimit = cap_bytes;
    return SetInformationJobObject(handle_, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) != 0;
  }
  [[nodiscard]] bool assign(HANDLE process) const noexcept {
    return handle_ != nullptr && AssignProcessToJobObject(handle_, process) != 0;
  }

 private:
  HANDLE handle_ = nullptr;
};
#endif

[[nodiscard]] inline double peak_working_set_mib() noexcept { return process_memory().peak_working_set_mib; }

// Efficiency class of every logical processor of group 0 (higher = faster
// core; on this hybrid CPU 1 = P-core, 0 = E-core).  Empty if unavailable.
[[nodiscard]] inline std::vector<int> efficiency_classes() {
  std::vector<int> classes;
#if defined(_WIN32)
  DWORD length = 0;
  GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &length);
  std::vector<unsigned char> buffer(length);
  auto* const first = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data());
  if (length == 0U || GetLogicalProcessorInformationEx(RelationProcessorCore, first, &length) == 0) {
    return classes;
  }
  classes.assign(64, -1);
  for (DWORD offset = 0; offset < length;) {
    const auto* const info =
        reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data() + offset);
    if (info->Relationship == RelationProcessorCore && info->Processor.GroupMask[0].Group == 0) {
      for (int bit = 0; bit < 64; ++bit) {
        if (((info->Processor.GroupMask[0].Mask >> bit) & 1U) != 0U) {
          classes[static_cast<std::size_t>(bit)] = info->Processor.EfficiencyClass;
        }
      }
    }
    offset += info->Size;
  }
#endif
  return classes;
}

[[nodiscard]] inline int class_of(const std::vector<int>& classes, const int cpu) noexcept {
  return cpu >= 0 && static_cast<std::size_t>(cpu) < classes.size() ? classes[static_cast<std::size_t>(cpu)] : -1;
}

// Scheduling class of every logical processor of group 0, from the Windows
// CPU-set information.  Within one efficiency class a higher scheduling class
// marks the cores the platform ranks faster (Intel's favored cores: on the
// reference Core Ultra 9 275HX, CPUs 12 and 13 report 2 and advertise 202 % of
// nominal against 197 % for the other P-cores).  Empty if unavailable.
[[nodiscard]] inline std::vector<int> scheduling_classes() {
  std::vector<int> classes;
#if defined(_WIN32)
  ULONG length = 0;
  GetSystemCpuSetInformation(nullptr, 0, &length, nullptr, 0);
  std::vector<unsigned char> buffer(length);
  auto* const first = reinterpret_cast<SYSTEM_CPU_SET_INFORMATION*>(buffer.data());
  if (length == 0U || GetSystemCpuSetInformation(first, length, &length, nullptr, 0) == 0) {
    return classes;
  }
  classes.assign(64, -1);
  for (ULONG offset = 0; offset < length;) {
    const auto* const info = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buffer.data() + offset);
    if (info->Size == 0U) {
      break;
    }
    if (info->Type == CpuSetInformation && info->CpuSet.Group == 0U && info->CpuSet.LogicalProcessorIndex < 64U) {
      classes[info->CpuSet.LogicalProcessorIndex] = info->CpuSet.SchedulingClass;
    }
    offset += info->Size;
  }
#endif
  return classes;
}

// Every processor with a known efficiency class, in preference order: the
// higher efficiency class first, within it the higher scheduling class (the
// favored cores), ties to the higher-numbered processor.  An unknown
// scheduling class (-1) ranks below every known one.  The rule uses only what
// Windows reports, never a measured clock: on the reference host the P-cores
// come out 13, 12, 23, 22, 11, 10, 1, 0.  pin_to_p_core pins to the first;
// arwlf_parallel::cpu_classes lists P- and E-cores in this order.
[[nodiscard]] inline std::vector<int> preference_order(const std::vector<int>& efficiency,
                                                       const std::vector<int>& scheduling) {
  std::vector<int> order;
  for (std::size_t cpu = 0U; cpu < efficiency.size(); ++cpu) {
    if (efficiency[cpu] >= 0) {
      order.push_back(static_cast<int>(cpu));
    }
  }
  std::sort(order.begin(), order.end(), [&](const int a, const int b) {
    const int ea = class_of(efficiency, a);
    const int eb = class_of(efficiency, b);
    if (ea != eb) {
      return ea > eb;
    }
    const int sa = class_of(scheduling, a);
    const int sb = class_of(scheduling, b);
    return sa != sb ? sa > sb : a > b;
  });
  return order;
}

[[nodiscard]] inline int current_cpu() noexcept {
#if defined(_WIN32)
  return static_cast<int>(GetCurrentProcessorNumber());
#else
  return -1;
#endif
}

// Opts the process out of Windows power throttling (EcoQoS) and hard-pins the
// calling thread to the first processor of preference_order: the highest
// scheduling class within the highest efficiency class (the favored cores),
// ties to the highest-numbered processor.  Without scheduling classes this is the
// highest-numbered processor of the class, the rule before 2026-12-10, which
// chose CPU 23 on the reference host; this rule chooses CPU 13 there (measured
// 2026-12-10, one core loaded: CPU 13 4.83 GHz, CPU 23 4.31 GHz).  Every
// harness records the processor it gets (pinned_cpu / main_thread_cpu).
// Returns that processor, or -1 on any failure.
[[nodiscard]] inline int pin_to_p_core(const std::vector<int>& classes) {
#if defined(_WIN32)
  PROCESS_POWER_THROTTLING_STATE state{};
  state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
  state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
  state.StateMask = 0;
  if (SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state)) == 0) {
    return -1;
  }
  const std::vector<int> order = preference_order(classes, scheduling_classes());
  const int chosen = order.empty() ? -1 : order.front();
  if (chosen < 0 ||
      SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << static_cast<unsigned>(chosen)) == 0) {
    return -1;
  }
  return chosen;
#else
  static_cast<void>(classes);
  return -1;
#endif
}

}  // namespace ter::bench_host
