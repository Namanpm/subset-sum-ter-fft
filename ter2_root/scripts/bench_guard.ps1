# Benchmark guard: protects and audits a running TER root benchmark
# (including ter_arwlf_solve_attempt).  Start it in a second PowerShell
# window (as Administrator for full effect) next to the benchmark; stop it with
# Ctrl+C after the benchmark is done.  It changes nothing about the benchmark's
# computation.
#
#   pwsh -NoProfile -File ter2_root/scripts/bench_guard.ps1                 # protect + log
#   pwsh -NoProfile -File ter2_root/scripts/bench_guard.ps1 -SuspendHeavy   # + pause compilers/tests
#   pwsh -NoProfile -File ter2_root/scripts/bench_guard.ps1 -Observe        # log only, change nothing
#
# Every interval, while a benchmark process is running:
#   - raises it to High priority (never Realtime) and locks its working set in
#     RAM (hard minimum = its private bytes) so Windows cannot trim or compress it;
#   - moves every other process it may touch off the reserved core (the
#     benchmark's pinned P-core, -ReservedCpu; default: chosen by the rule of
#     ter_bench_host.hpp pin_to_p_core - highest efficiency class, then highest
#     scheduling class, then highest number - CPU 13 on the reference host since
#     2026-12-10, CPU 23 before; every run records its pinned_cpu);
#   - with -SuspendHeavy, suspends compilers / build tools / test runners / other
#     ter_* programs until no benchmark is running.
# Always: holds bench.lock at the repository root (heavy work must not start
# while it exists), keeps the machine awake, and appends one row per interval
# to results/arwlf/bench_guard.csv (UTC time, foreign CPU in cores (per process,
# plus whole-machine busy cores, which also covers protected processes), the top
# foreign processes, heavy processes present, the benchmark's working set and
# page faults, CPU performance %, free memory, AC state, actions taken), and
# one row per interval to the per-core sidecar results/arwlf/bench_guard_cores.csv
# (same utc; % Processor Performance of every logical processor, i.e. its
# effective clock as a percentage of its nominal frequency: worker-core clocks).
# The guard runs at AboveNormal priority.  It still sits below benchmarks at
# High, so with every core busy its rows can be minutes apart (interval_s
# records the gap).
# On exit (Ctrl+C included) it restores every affinity it changed, resumes what
# it suspended, releases the working-set lock and removes bench.lock.
# It never changes the power plan or Defender settings (that would change the
# conditions the earlier results were measured under); it logs the power plan.

param(
    [ValidateRange(1, 2147483)][int]$IntervalSeconds = 5,
    [int]$ReservedCpu = -1,  # -1 = the processor pin_to_p_core chooses (see above)
    [switch]$SuspendHeavy,
    [switch]$Observe,
    [int]$MaxIntervals = 0,  # 0 = until Ctrl+C (testing only)
    [string]$LogPath = ""    # default results/arwlf/bench_guard.csv; the per-core sidecar is <name>_cores.csv
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$lock = Join-Path $root "bench.lock"
$log = if ($LogPath) { $LogPath } else { Join-Path $root "results/arwlf/bench_guard.csv" }
$coreLog = Join-Path (Split-Path $log) ([IO.Path]::GetFileNameWithoutExtension($log) + "_cores.csv")
# duckdb: the child of ter_duckdb_root_bench (Phase 2b).  As a foreign process it
# would lose CPU 13 from its 8- and 24-processor affinity.  ter_hw_roofline: the
# Phase 2b hardware bound, which pins workers to every processor including 13.
# ter_arwlf_solve_attempt: the Phase 4a root stage (24 workers, CPU 13 first).
$benchPattern = '^ter_arwlf_(campaign|whole_root|solve_attempt)$|^ter_.*_bench$|^ter_hw_roofline$|^duckdb$'
$heavyPattern = '^(cl|link|lld-link|clang|clang-cl|clang\+\+|MSBuild|cmake|ctest|ninja|devenv|vctip|mspdbsrv)$|^ter_'

Add-Type -Namespace TerGuard -Name Native -MemberDefinition @'
[DllImport("kernel32.dll", SetLastError = true)]
public static extern bool GetSystemCpuSetInformation(IntPtr information, uint length, out uint returned, IntPtr process, uint flags);
// The processor ter_bench_host.hpp pin_to_p_core pins to: group 0, highest
// EfficiencyClass, then highest SchedulingClass, then highest index; -1 if the
// CPU-set information is unavailable.  Offsets: SYSTEM_CPU_SET_INFORMATION
// (winnt.h): Size 0, Type 4, Group 12, LogicalProcessorIndex 14,
// EfficiencyClass 18, SchedulingClass 20.
public static int PreferredCpu() {
  uint length;
  GetSystemCpuSetInformation(IntPtr.Zero, 0, out length, IntPtr.Zero, 0);
  if (length == 0) { return -1; }
  IntPtr buffer = Marshal.AllocHGlobal((int)length);
  try {
    if (!GetSystemCpuSetInformation(buffer, length, out length, IntPtr.Zero, 0)) { return -1; }
    int chosen = -1, bestClass = -1, bestScheduling = -1;
    for (int offset = 0; offset < (int)length; ) {
      IntPtr p = IntPtr.Add(buffer, offset);
      int size = Marshal.ReadInt32(p, 0);
      if (size <= 0) { break; }
      if (Marshal.ReadInt32(p, 4) == 0 && Marshal.ReadInt16(p, 12) == 0) {  // CpuSetInformation, group 0
        int cpu = Marshal.ReadByte(p, 14), c = Marshal.ReadByte(p, 18), s = Marshal.ReadByte(p, 20);
        bool better = c > bestClass || (c == bestClass && (s > bestScheduling || (s == bestScheduling && cpu > chosen)));
        if (cpu < 64 && better) { chosen = cpu; bestClass = c; bestScheduling = s; }
      }
      offset += size;
    }
    return chosen;
  } finally { Marshal.FreeHGlobal(buffer); }
}
[DllImport("ntdll.dll")] public static extern int NtSuspendProcess(IntPtr handle);
[DllImport("ntdll.dll")] public static extern int NtResumeProcess(IntPtr handle);
[DllImport("kernel32.dll")] public static extern uint SetThreadExecutionState(uint flags);
[StructLayout(LayoutKind.Sequential)] public struct PowerStatus {
  public byte ACLineStatus, BatteryFlag, BatteryLifePercent, SystemStatusFlag; public int BatteryLifeTime, BatteryFullLifeTime;
}
[DllImport("kernel32.dll")] public static extern bool GetSystemPowerStatus(out PowerStatus status);
[DllImport("kernel32.dll", SetLastError = true)]
public static extern bool SetProcessWorkingSetSizeEx(IntPtr process, UIntPtr minimum, UIntPtr maximum, uint flags);
'@
$ES_CONTINUOUS = [uint32]"0x80000000"; $ES_SYSTEM_REQUIRED = [uint32]1
$QUOTA_LIMITS_HARDWS_MIN_ENABLE = [uint32]1; $QUOTA_LIMITS_HARDWS_MIN_DISABLE = [uint32]2
$QUOTA_LIMITS_HARDWS_MAX_DISABLE = [uint32]8

# Reserved core and per-core sidecar layout, settled before bench.lock is taken.
$cores = [Math]::Min(64, [Environment]::ProcessorCount)  # group 0
if ($ReservedCpu -lt 0) { $ReservedCpu = [TerGuard.Native]::PreferredCpu() }
if ($ReservedCpu -lt 0 -or $ReservedCpu -ge $cores) {
    throw "No reserved CPU: CPU-set information unavailable or -ReservedCpu $ReservedCpu outside 0..$($cores - 1)."
}
$reservedBit = [int64]1 -shl $ReservedCpu
$coreHeader = "utc," + ((0..($cores - 1) | ForEach-Object { "cpu$_" }) -join ",")
if ((Test-Path $coreLog) -and (Get-Content $coreLog -TotalCount 1) -ne $coreHeader) {
    throw "$coreLog has another column layout; pass -LogPath to start a new pair of logs."
}

$admin =([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
$mode = if ($Observe) { "observe" } else { "protect" }

$me = Get-Process -Id $PID
$originalPriority = $me.PriorityClass
$priorities = @{}
$changedAffinity = @{}   # "pid|startTicks" -> @{ process; original }
$suspended = @{}         # same key -> process
$wsLocked = @{}          # same key -> process
$lastCpu = @{}           # same key -> total processor seconds
$header = "utc,mode,admin,interval_s,benchmarks,bench_cpu_cores,bench_ws_gib,bench_private_gib,bench_page_faults_per_s," +
          "foreign_cpu_cores,machine_busy_cores,guard_cpu_cores,top_foreign,heavy,suspended,reserved_cpu_perf_pct,total_perf_pct," +
          "free_mem_gib,on_ac,affinity_moved,affinity_failed,ws_locked,power_plan"
function Get-Key($p) { try { "$($p.Id)|$($p.StartTime.Ticks)" } catch { $null } }

function Restore-All {
    foreach ($entry in $priorities.Values) {
        try { if (-not $entry.process.HasExited) { $entry.process.PriorityClass = $entry.original } } catch {}
    }
    $priorities.Clear()
    foreach ($entry in $changedAffinity.Values) {
        try { if (-not $entry.process.HasExited) { $entry.process.ProcessorAffinity = $entry.original } } catch {}
    }
    foreach ($p in $suspended.Values) {
        try { if (-not $p.HasExited) { [void][TerGuard.Native]::NtResumeProcess($p.Handle) } } catch {}
    }
    foreach ($p in $wsLocked.Values) {
        try {
            if (-not $p.HasExited) {
                # Back to Windows' default soft limits.  Never pass (-1, -1): that empties the working set.
                [void][TerGuard.Native]::SetProcessWorkingSetSizeEx($p.Handle, [UIntPtr]::new([uint64]204800),
                    [UIntPtr]::new([uint64]1413120), $QUOTA_LIMITS_HARDWS_MIN_DISABLE -bor $QUOTA_LIMITS_HARDWS_MAX_DISABLE)
            }
        } catch {}
    }
    $changedAffinity.Clear(); $suspended.Clear(); $wsLocked.Clear()
}

# --- bench.lock --------------------------------------------------------------
# Keep the writer open throughout setup and monitoring: while it is open no
# other process can open bench.lock for writing, and the OS closes it even if
# this guard is killed.  That sharing violation is the liveness test, here and
# in arwlf_parallel_solve_plan.ps1; a lock left behind by a dead guard is
# reused.  The owner's PID is not a test: PIDs are reused.
try {
    $lockFile = [IO.File]::Open($lock, [IO.FileMode]::OpenOrCreate, [IO.FileAccess]::Write, [IO.FileShare]::Read)
} catch [IO.IOException] {
    if ($_.Exception.HResult -ne -2147024864) { throw }  # 0x80070020: sharing violation
    throw "Another bench_guard (pid $(Get-Content -LiteralPath $lock -TotalCount 1 -ErrorAction SilentlyContinue)) already holds $lock."
}
try {
    $ownerBytes = [Text.Encoding]::UTF8.GetBytes("$PID`n$((Get-Date).ToUniversalTime().ToString('o'))`n")
    $lockFile.SetLength(0)
    $lockFile.Write($ownerBytes, 0, $ownerBytes.Length)
    $lockFile.Flush()
    $me.PriorityClass = "AboveNormal"
    if (-not (Test-Path $log)) { New-Item -ItemType Directory -Force -Path (Split-Path $log) | Out-Null; $header | Set-Content -Encoding utf8 $log }
    if (-not (Test-Path $coreLog)) { $coreHeader | Set-Content -Encoding utf8 $coreLog }
    $plan = ((powercfg /getactivescheme) -join " ") -replace '.*\(([^)]*)\).*', '$1'

    Write-Host "bench_guard: mode=$mode admin=$admin reserved cpu=$ReservedCpu suspend-heavy=$([bool]$SuspendHeavy) log=$log"
    if (-not $admin -and -not $Observe) {
        Write-Host "  (not elevated: system processes cannot be moved; run as Administrator for full effect)"
    }
    [void][TerGuard.Native]::SetThreadExecutionState($ES_CONTINUOUS -bor $ES_SYSTEM_REQUIRED)
    foreach ($p in Get-Process) {
        $key = Get-Key $p
        if ($key) { try { $lastCpu[$key] = $p.TotalProcessorTime.TotalSeconds } catch {} }
    }
    $lastTime = Get-Date
    $intervals = 0
    while ($MaxIntervals -eq 0 -or $intervals -lt $MaxIntervals) {
        Start-Sleep -Seconds $IntervalSeconds
        $intervals++
        $now = Get-Date
        $elapsed = ($now - $lastTime).TotalSeconds
        $lastTime = $now
        $all = Get-Process
        $bench = @($all | Where-Object { $_.ProcessName -match $benchPattern })
        $benchIds = @($bench | ForEach-Object { $_.Id })
        $benchCpu = 0.0; $foreignCpu = 0.0; $guardCpu = 0.0
        $foreign = [Collections.Generic.List[object]]::new()
        $seen = @{}
        foreach ($p in $all) {
            if ($p.Id -eq 0 -or $p.Id -eq 4) { continue }
            $key = Get-Key $p
            if (-not $key) { continue }
            $seen[$key] = $true
            $cpu = $null
            try { $cpu = $p.TotalProcessorTime.TotalSeconds } catch {}
            if ($null -ne $cpu) {
                $delta = if ($lastCpu.ContainsKey($key)) { [math]::Max(0.0, $cpu - $lastCpu[$key]) / $elapsed } else { 0.0 }
                $lastCpu[$key] = $cpu
                if ($benchIds -contains $p.Id) { $benchCpu += $delta }
                elseif ($p.Id -eq $PID) { $guardCpu += $delta }
                else { $foreignCpu += $delta; if ($delta -gt 0.02) { $foreign.Add([pscustomobject]@{ n = $p.ProcessName; c = $delta }) } }
            }
        }
        foreach ($k in @($lastCpu.Keys)) { if (-not $seen.ContainsKey($k)) { $lastCpu.Remove($k) } }
        # Long runs can span many short-lived processes. Keep only live handles.
        foreach ($map in @($priorities, $changedAffinity, $suspended, $wsLocked)) {
            foreach ($k in @($map.Keys)) {
                if (-not $seen.ContainsKey($k)) {
                    $tracked = if ($map -eq $priorities -or $map -eq $changedAffinity) { $map[$k].process } else { $map[$k] }
                    try { if ($tracked.HasExited) { $map.Remove($k) } } catch {}
                }
            }
        }
        $heavy = @($all | Where-Object { $_.ProcessName -match $heavyPattern -and $benchIds -notcontains $_.Id })

        $moved = 0; $failed = 0
        if (-not $Observe -and $bench.Count -gt 0) {
            foreach ($b in $bench) {
                $key = Get-Key $b
                if (-not $key) { $failed++; continue }
                try {
                    $priority = $b.PriorityClass
                    if ($priority -ne "High") {
                        if (-not $priorities.ContainsKey($key)) { $priorities[$key] = @{ process = $b; original = $priority } }
                        $b.PriorityClass = "High"
                    }
                    if (-not $wsLocked.ContainsKey($key)) {
                        $min = [uint64]$b.PrivateMemorySize64 + 256MB
                        if ([TerGuard.Native]::SetProcessWorkingSetSizeEx($b.Handle, [UIntPtr]::new($min), [UIntPtr]::new($min * 2),
                                $QUOTA_LIMITS_HARDWS_MIN_ENABLE -bor $QUOTA_LIMITS_HARDWS_MAX_DISABLE)) {
                            $wsLocked[$key] = $b
                        } else { $failed++ }
                    }
                } catch { $failed++ }  # benchmark may have exited since Get-Process
            }
            foreach ($p in $all) {
                if ($benchIds -contains $p.Id -or $p.Id -eq 0 -or $p.Id -eq 4) { continue }
                try {
                    $mask = [int64]$p.ProcessorAffinity
                    if (($mask -band $reservedBit) -ne 0 -and ($mask -band -bnot $reservedBit) -ne 0) {
                        $key = Get-Key $p
                        if (-not $key) { $failed++; continue }
                        if (-not $changedAffinity.ContainsKey($key)) { $changedAffinity[$key] = @{ process = $p; original = [IntPtr]$mask } }
                        $p.ProcessorAffinity = [IntPtr]($mask -band -bnot $reservedBit)
                        $moved++
                    }
                } catch { $failed++ }
            }
            if ($SuspendHeavy) {
                foreach ($h in $heavy) {
                    $key = Get-Key $h
                    if ($key -and -not $suspended.ContainsKey($key)) {
                        try {
                            if ([TerGuard.Native]::NtSuspendProcess($h.Handle) -eq 0) { $suspended[$key] = $h }
                            else { $failed++ }
                        } catch { $failed++ }
                    }
                }
            }
        }
        if ($bench.Count -eq 0 -and ($priorities.Count -gt 0 -or $suspended.Count -gt 0 -or $changedAffinity.Count -gt 0 -or $wsLocked.Count -gt 0)) {
            Restore-All   # benchmark finished: give everything back
        }

        $benchWs = 0.0; $benchPrivate = 0.0; $faults = ""
        foreach ($b in $bench) {
            try { $b.Refresh(); $benchWs += $b.WorkingSet64 / 1GB; $benchPrivate += $b.PrivateMemorySize64 / 1GB }
            catch { continue }  # process exited
        }
        $reservedPerf = ""; $totalPerf = ""; $machineBusy = ""; $free = ""
        $corePerf = @{}  # logical processor -> % Processor Performance
        try {
            $paths = @("\Processor Information(0,*)\% Processor Performance",
                       "\Processor Information(_Total)\% Processor Performance",
                       "\Processor(_Total)\% Processor Time",
                       "\Memory\Available MBytes")
            if ($bench.Count -gt 0) { $paths += "\Process($($bench[0].ProcessName))\Page Faults/sec" }
            # One query per interval; samples are matched by path (the wildcard
            # expands to one sample per processor plus a group total, ignored).
            foreach ($sample in (Get-Counter -Counter $paths -MaxSamples 1 -ErrorAction Stop).CounterSamples) {
                $value = $sample.CookedValue
                if ($sample.Path -match '\\processor information\(0,(\d+)\)\\% processor performance$') { $corePerf[[int]$Matches[1]] = [math]::Round($value, 1) }
                elseif ($sample.Path -match '\\processor information\(_total\)\\') { $totalPerf = [math]::Round($value, 1) }
                elseif ($sample.Path -match '\\processor\(_total\)\\') { $machineBusy = [math]::Round($value / 100.0 * [Environment]::ProcessorCount, 3) }
                elseif ($sample.Path -match '\\memory\\') { $free = [math]::Round($value / 1024.0, 2) }
                elseif ($sample.Path -match '\\page faults/sec$') { $faults = [math]::Round($value, 0) }
            }
            if ($corePerf.ContainsKey($ReservedCpu)) { $reservedPerf = $corePerf[$ReservedCpu] }
        } catch {}
        # No WMI/CIM in the loop: WMI queries wake wmiprvse, itself a CPU load.
        $power = New-Object TerGuard.Native+PowerStatus
        $onAc = if ([TerGuard.Native]::GetSystemPowerStatus([ref]$power)) { if ($power.ACLineStatus -eq 255) { "" } else { [int]$power.ACLineStatus } } else { "" }
        $top = ($foreign | Sort-Object c -Descending | Select-Object -First 3 | ForEach-Object { "{0}:{1:N2}" -f $_.n, $_.c }) -join " "
        $utc = $now.ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ssZ")
        $row = @(
            $utc, $mode, [int]$admin, [math]::Round($elapsed, 2),
            (($bench | ForEach-Object { "$($_.ProcessName):$($_.Id)" }) -join " "), [math]::Round($benchCpu, 3),
            [math]::Round($benchWs, 2), [math]::Round($benchPrivate, 2), $faults, [math]::Round($foreignCpu, 3),
            $machineBusy, [math]::Round($guardCpu, 3), "`"$top`"", "`"$((($heavy | ForEach-Object { $_.ProcessName }) | Sort-Object -Unique) -join ' ')`"",
            $suspended.Count, $reservedPerf, $totalPerf, $free, $onAc, $moved, $failed, $wsLocked.Count, "`"$plan`"")
        Add-Content -Encoding utf8 $log ($row -join ",")
        $perCore = 0..($cores - 1) | ForEach-Object { if ($corePerf.ContainsKey($_)) { $corePerf[$_] } else { "" } }
        Add-Content -Encoding utf8 $coreLog ($utc + "," + ($perCore -join ","))
        Write-Host ("{0}  bench={1} cpu {2:N2}  foreign {3:N2} cores  heavy=[{4}]  ws {5:N2}/{6:N2} GiB  free {7} GiB" -f
            $now.ToString("HH:mm:ss"), $bench.Count, $benchCpu, $foreignCpu,
            ((($heavy | ForEach-Object { $_.ProcessName }) | Sort-Object -Unique) -join ' '), $benchWs, $benchPrivate, $free)
    }
} finally {
    Restore-All
    [void][TerGuard.Native]::SetThreadExecutionState($ES_CONTINUOUS)
    try { $me.PriorityClass = $originalPriority } catch {}
    $lockFile.Dispose()
    Remove-Item -LiteralPath $lock -Force -ErrorAction SilentlyContinue
    Write-Host "bench_guard: restored affinities, resumed suspended processes, released bench.lock"
}
