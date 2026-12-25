# Phase 4a (PHASE_PLANS.txt): the 32 preregistered n=108 attempts of seed 0x8001
# (results/arwlf/full-solve-n108-s0x8001, October 2026, frozen DISPATCH, which
# ran ARWLF every time) again, with the parallel ARWLF root.  For attempt k:
#   1. capture the solver's three L1 lists of attempt k (ter_root_snapshot_capture);
#   2. require the capture to equal October's (r1, r2, record bytes, level-1 and
#      level-2 sizes, file bytes) and record the snapshot's SHA-256;
#   3. run the root stage with --backend=arwlf_parallel --threads=$Threads,
#      workers pinned in the P-then-E order, then witness verification
#      (ter_arwlf_solve_attempt);
#   4. for k in $SerialAttempts (declared before the run: 0 and 31), also run
#      frozen serial ARWLF on the same snapshot, the same-session denominator;
#   5. require every root output (status, residue-exact and accepted triples,
#      verified parents) to equal October's, and the parallel and serial
#      digests to be identical; then delete the snapshot.
# Any disagreement stops the run and keeps the snapshot.  Rerunning resumes:
# attempts whose records are complete are skipped.  Attempt exhaustion is
# AttemptLimitReached, never UNSAT.
#
# Run it under bench_guard.ps1 (as Administrator); unless -NoGuard it refuses
# to run while no live guard holds bench.lock.  It also refuses a shell whose
# processor affinity is restricted.  Disk: one snapshot (about 1 GB) at a time.
#
#   pwsh -NoProfile -File ter2_root/scripts/arwlf_parallel_solve_plan.ps1

param(
    [int]$N = 108,
    [string]$Seed = "0x8001",
    [ValidateRange(1, 2147483647)][int]$MaxAttempts = 32,
    [ValidateRange(1, 64)][int]$Threads = 24,
    [int[]]$SerialAttempts = @(0, 31),
    [string]$BuildDir = "build-phase2b-msvc",
    [string]$Reference = "results/arwlf/full-solve-n108-s0x8001",
    [string]$Out = "results/arwlf-parallel/phase4a",
    [switch]$NoGuard
)

$ErrorActionPreference = "Stop"
Set-StrictMode -Version 3.0
Set-Location (Split-Path -Parent (Split-Path -Parent $PSScriptRoot))  # repository root
$capture = Join-Path $BuildDir "ter_root_snapshot_capture.exe"
$solve = Join-Path $BuildDir "ter_arwlf_solve_attempt.exe"
foreach ($exe in @($capture, $solve)) {
    if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) { throw "Missing $exe (build $BuildDir in Release first)." }
}
$launcher = Get-Process -Id $PID
$launchMask = $launcher.ProcessorAffinity
# Children inherit this shell's processor affinity, and the pinned main thread
# and workers need their processors in it.  A shell left restricted (by a guard
# closed while a benchmark ran) would fail every pin, each after a capture.
$logical = [Math]::Min(64, [int]$env:NUMBER_OF_PROCESSORS)
$fullMask = [int64]0
for ($i = 0; $i -lt $logical; $i++) { $fullMask = $fullMask -bor ([int64]1 -shl $i) }
if ($logical -lt 1 -or [int64]$launchMask -ne $fullMask) {
    throw ("This shell's processor affinity 0x{0:X} does not cover all {1} processors; start the plan from a new shell." -f
           [int64]$launchMask, $logical)
}
$lockPath = Join-Path $PWD.ProviderPath "bench.lock"
function Assert-RunConditions {
    # A child inherits this shell's affinity, which the guard narrows while a
    # benchmark runs and restores only on a later interval (its rows can be
    # minutes apart).  No benchmark runs between children: restore it now.
    $launcher.Refresh()
    if ($launcher.ProcessorAffinity -ne $launchMask) { $launcher.ProcessorAffinity = $launchMask }
    if (-not $NoGuard) {
        # A live bench_guard holds bench.lock open for writing, shared read-only,
        # until it exits (the OS closes the handle even if the guard is killed),
        # so a second writer gets a sharing violation.  The owner's PID proves
        # nothing: PIDs are reused, and an elevated guard's start time reads as
        # empty from an unelevated shell.
        $noOwner = "No live bench.lock owner. Start bench_guard.ps1 first (or pass -NoGuard)."
        $probe = $null
        try { $probe = [IO.File]::Open($lockPath, 'Open', 'Write', 'ReadWrite') }
        catch [IO.IOException] { if ($_.Exception.HResult -ne -2147024864) { throw $noOwner } }  # 0x80070020
        if ($probe) { $probe.Dispose(); throw $noOwner }
    }
    if ((Get-OnAc) -eq $false) { throw "Refusing to continue: the machine is on battery." }
}
foreach ($k in $SerialAttempts) {
    if ($k -lt 0 -or $k -ge $MaxAttempts) { throw "Serial attempt $k is outside 0..$($MaxAttempts - 1)." }
}
$referenceRecords = Join-Path $Reference "attempts.jsonl"
$october = @{}
foreach ($line in [IO.File]::ReadAllLines((Get-Item -LiteralPath $referenceRecords).FullName)) {
    if (-not $line.Trim()) { continue }
    $r = ConvertFrom-Json -NoEnumerate -InputObject $line
    $k = [int]$r.attempt
    if ($r -is [array] -or $r.attempt -isnot [long] -or $october.ContainsKey($k)) { throw "Invalid or duplicate reference attempt $k." }
    $october[$k] = $r
}
for ($k = 0; $k -lt $MaxAttempts; $k++) {
    $r = $october[$k]
    if (-not $r -or $r.n -isnot [long] -or $r.n -ne $N -or $r.seed -ne [uint64]$Seed -or
        $r.status -isnot [string] -or $r.status -cnotin @("Found", "NoWitnessThisAttempt")) {
        throw "Missing or incompatible reference attempt $k."
    }
    if (-not (Test-Path -LiteralPath (Join-Path $Reference "attempt_$k.capture.json"))) { throw "October has no capture record of attempt $k." }
}

if (-not ('TerPlan.Power' -as [type])) {
    Add-Type -Namespace TerPlan -Name Power -MemberDefinition @'
[System.Runtime.InteropServices.StructLayout(System.Runtime.InteropServices.LayoutKind.Sequential)]
public struct Status { public byte ACLineStatus, BatteryFlag, BatteryLifePercent, SystemStatusFlag; public int LifeTime, FullLifeTime; }
[System.Runtime.InteropServices.DllImport("kernel32.dll")] public static extern bool GetSystemPowerStatus(out Status status);
'@
}
function Get-OnAc {  # $null when unknown; no WMI (it wakes wmiprvse)
    $status = New-Object TerPlan.Power+Status
    if (-not [TerPlan.Power]::GetSystemPowerStatus([ref]$status) -or $status.ACLineStatus -eq 255) { return $null }
    return $status.ACLineStatus -eq 1
}
# Hash and hold files through a 1 MiB buffer.  With the default 4 KiB buffer one
# 1 GiB SHA-256 took 1.08 s; with 1 MiB, 0.45 s (median of 5, 2026-12-25).
function Open-Read([string]$path) { return [IO.FileStream]::new((Get-Item -LiteralPath $path).FullName, 'Open', 'Read', 'Read', 1MB) }
function Get-Sha256([string]$path) {
    $stream = Open-Read $path
    try { return (Get-FileHash -Algorithm SHA256 -InputStream $stream).Hash.ToLowerInvariant() } finally { $stream.Dispose() }
}
# Index each log once. Missing fields must not silently convert to zero.
function Read-Attempts([string]$path) {
    $index = @{}
    if (Test-Path -LiteralPath $path) {
        $text = [IO.File]::ReadAllText((Get-Item -LiteralPath $path).FullName)
        if ($text.Length -and -not $text.EndsWith("`n")) { throw "Unterminated record in $path." }
        foreach ($line in $text.Split([char]10)) {
            if (-not $line.Trim()) { continue }
            $r = ConvertFrom-Json -NoEnumerate -InputObject $line
            $k = [int]$r.attempt
            if ($r -is [array] -or $r.attempt -isnot [long] -or $k -lt 0 -or $k -ge $MaxAttempts -or $index.ContainsKey($k)) {
                throw "Invalid or duplicate attempt $k in $path."
            }
            $index[$k] = $r
        }
    }
    return $index
}
# Compare JSON scalars and arrays by type and value. PowerShell's -eq
# can otherwise turn a nonempty status string into Boolean true.
$equal = [Collections.StructuralComparisons]::StructuralEqualityComparer

# Validate persisted and newly received records through the same checks.
$digestFields = @("pair_hits","group_emissions","triples","full_q","residue","structural","residue_sum",
                  "pair_sum","group_sum","triple_sum","triple_xor","triple_sum2","residual_mismatches","directory_misses")
function Test-Duration($value) {
    return ($value -is [double] -or $value -is [long]) -and [double]::IsFinite($value) -and $value -ge 0
}
function Assert-Checkpoint($state, [int]$attempt) {
    if ($state -is [array] -or -not [object]::Equals($state.attempt, [long]$attempt) -or $state.started -isnot [datetime] -or
        $state.captured -isnot [datetime] -or -not (Test-Duration $state.capture_s) -or
        $state.snapshot_sha256 -isnot [string] -or $state.snapshot_sha256 -notmatch '^[0-9a-f]{64}$') {
        throw "Invalid capture provenance for attempt $attempt."
    }
}
function Assert-Record($r, [string]$backend, [int]$attempt) {
    $what = "attempt $attempt ($backend)"
    if ($r -is [array]) { throw "$what : expected one JSON object." }
    $o = $october[$attempt]
    $expected = @{
        backend = $backend; attempt = [long]$attempt; n = [long]$N; seed = $o.seed
        build = "Release"; git_dirty_at_configure = 0L; git_commit = $commit; pin = "p-core"
        status = $o.status; attempt_seed = $o.attempt_seed; residue_exact = $o.residue_exact
        structural_triples = $o.structural_triples; unique_parents = $o.unique_parents; planted_found = $o.planted_found
    }
    if ($backend -eq "arwlf_parallel") {
        $expected += @{ parallel_status = "Completed"; threads = [long]$Threads; launched = [long]$Threads
                        schedule = "steal"; grain = 1L; steal_batches = 8L; steal_claim_rule = 2L; placed = $true }
    }
    foreach ($field in $expected.Keys) {
        if (-not $equal.Equals($r.$field, $expected[$field])) { throw "$what : $field differs from the reference or design." }
    }
    $expectedPath = Join-Path $Out "attempt_$attempt.snap"
    if ($r.snapshot -isnot [string] -or
        [IO.Path]::GetFullPath($r.snapshot, $PWD.Path) -ne [IO.Path]::GetFullPath($expectedPath, $PWD.Path)) {
        throw "$what : wrong snapshot path."
    }
    if (-not (Test-Duration $r.root_ms) -or $r.pinned_cpu -isnot [long] -or $r.pinned_cpu -lt 0 -or $r.pinned_cpu -ge 64 -or
        -not [object]::Equals($r.cpu_start, $r.pinned_cpu) -or -not [object]::Equals($r.cpu_end, $r.pinned_cpu)) {
        throw "$what : invalid timing or pin."
    }
    if ($r.planted_found -isnot [bool] -or $r.parents -isnot [array] -or $r.parents.Count -ne $r.unique_parents -or
        -not $equal.Equals($r.parents, $o.parents)) { throw "$what : invalid parents." }
    if ($r.digest.PSObject.Properties.Name.Count -ne $digestFields.Count) { throw "$what : incomplete digest." }
    foreach ($field in $digestFields) {
        $value = $r.digest.$field
        if ($field -match '(_sum2?|_xor)$') {
            if ($value -isnot [string] -or $value -cnotmatch '^0x[0-9a-f]{1,16}$') { throw "$what : invalid digest hash $field." }
        } elseif ($value -isnot [long] -or $value -lt 0) { throw "$what : invalid digest count $field." }
    }
    if ($r.digest.residue -ne $r.residue_exact -or $r.digest.residual_mismatches -ne 0 -or $r.digest.directory_misses -ne 0) {
        throw "$what : inconsistent digest or sink misses."
    }
    if ($backend -eq "arwlf_parallel") {
        if ($r.cpus -isnot [array] -or $r.cpus.Count -ne $Threads -or $r.cpus[0] -ne $r.pinned_cpu -or
            @($r.cpus | Sort-Object -Unique).Count -ne $Threads -or
            -not $equal.Equals($r.cpus, $r.thread_cpu_start) -or -not $equal.Equals($r.cpus, $r.thread_cpu_end)) {
            throw "$what : wrong schedule, status or worker placement."
        }
        foreach ($cpu in $r.cpus) {
            if ($cpu -isnot [long] -or $cpu -lt 0 -or $cpu -ge 64) { throw "$what : invalid processor." }
        }
    }
}

function Assert-Pair($parallel, $serial) {
    foreach ($field in $digestFields) {
        if ($parallel.digest.$field -cne $serial.digest.$field) { throw "Attempt $($parallel.attempt): digests differ in $field." }
    }
}

function Assert-Capture([int]$attempt, [string]$captureJson) {
    $mine = Get-Content -LiteralPath $captureJson -Raw | ConvertFrom-Json -NoEnumerate
    $theirs = Get-Content -LiteralPath (Join-Path $Reference "attempt_$attempt.capture.json") -Raw | ConvertFrom-Json
    if ($mine -is [array] -or -not $equal.Equals($mine.commit, $commit)) { throw "Attempt $attempt : capture built from another commit." }
    foreach ($field in @("n","seed","attempt","attempt_seed","r1","r2","record_bytes","level1_sizes","level2_sizes","file_bytes")) {
        if (-not $equal.Equals($mine.$field, $theirs.$field)) {
            throw "Attempt $attempt capture differs from October in $field."
        }
    }
    return $mine.file_bytes
}

Assert-RunConditions
$dirty = git status --porcelain --untracked-files=normal -- CMakeLists.txt src include bench tests ter2_root third_party
if ($LASTEXITCODE -ne 0) { throw "git status failed." }
if ($dirty) { throw "Refusing to start: the source tree has uncommitted changes:`n$dirty" }
$commit = git rev-parse HEAD
if ($LASTEXITCODE -ne 0) { throw "Cannot determine HEAD." }
$captureHash = Get-Sha256 $capture
$solveHash = Get-Sha256 $solve
New-Item -ItemType Directory -Force -Path $Out | Out-Null
if (Test-Path -LiteralPath (Join-Path $Out "attempts.jsonl")) {
    throw "Refusing to overwrite reference data in $Out."
}
$parallelRecords = Join-Path $Out "attempts_parallel.jsonl"
$serialRecords = Join-Path $Out "attempts_serial.jsonl"
$provenance = Join-Path $Out "provenance.jsonl"

# Only one writer may capture, append or remove snapshots in this directory.
$writer = [IO.FileStream]::new((Join-Path (Get-Item -LiteralPath $Out).FullName "plan.lock"), [IO.FileMode]::CreateNew, [IO.FileAccess]::Write,
    [IO.FileShare]::None, 1, [IO.FileOptions]::DeleteOnClose)
try {
    $freezePath = Join-Path $Out "build_freeze.json"
    $design = [ordered]@{
        n = [long]$N; seed = $Seed; max_attempts = [long]$MaxAttempts; threads = [long]$Threads
        serial_attempts = [long[]]@($SerialAttempts); reference = $Reference
        capture_sha256 = $captureHash; solve_sha256 = $solveHash; git_commit = $commit
    }
    if (-not (Test-Path -LiteralPath $freezePath)) {
        foreach ($log in @($parallelRecords, $serialRecords, $provenance)) {
            if (Test-Path -LiteralPath $log) { throw "Missing build freeze for existing results in $Out." }
        }
        $design.frozen_at = (Get-Date).ToString("o")
        $design.build_dir = $BuildDir
        $design.cpu = Get-ItemPropertyValue "HKLM:\HARDWARE\DESCRIPTION\System\CentralProcessor\0" -Name ProcessorNameString
        $design | ConvertTo-Json | Set-Content -Encoding utf8 -LiteralPath $freezePath
    } else {
        $frozen = Get-Content -LiteralPath $freezePath -Raw | ConvertFrom-Json -NoEnumerate
        if ($frozen -is [array]) { throw "Invalid build freeze." }
        foreach ($field in $design.Keys) {
            if (-not $equal.Equals($frozen.$field, $design[$field])) {
                throw "Refusing to resume: $field differs from the build freeze."
            }
        }
    }

    $par = Read-Attempts $parallelRecords
    $ser = Read-Attempts $serialRecords
    $done = Read-Attempts $provenance
    foreach ($k in $par.Keys) { Assert-Record $par[$k] "arwlf_parallel" $k }
    foreach ($k in $ser.Keys) {
        if ($SerialAttempts -notcontains $k -or -not $par.ContainsKey($k)) { throw "Unexpected serial attempt $k." }
        Assert-Record $ser[$k] "arwlf" $k
        Assert-Pair $par[$k] $ser[$k]
    }
    foreach ($k in $done.Keys) {
        $row = $done[$k]
        Assert-Checkpoint $row $k
        if (-not $par.ContainsKey($k) -or $row.finished -isnot [datetime] -or
            -not [object]::Equals($row.solve_exits.arwlf_parallel, 0L) -or
            ($SerialAttempts -contains $k -and (-not $ser.ContainsKey($k) -or -not [object]::Equals($row.solve_exits.arwlf, 0L)))) {
            throw "Incomplete provenance for attempt $k."
        }
        $null = Assert-Capture $k (Join-Path $Out "attempt_$k.capture.json")
    }

    for ($attempt = 0; $attempt -lt $MaxAttempts; $attempt++) {
        $pending = Join-Path $Out "attempt_$attempt.pending.json"
        if ($done.ContainsKey($attempt)) {
            # A stop after the provenance append may have left a snapshot behind.
            $leftover = Join-Path $Out "attempt_$attempt.snap"
            if (Test-Path -LiteralPath $leftover) {
                if ((Get-Sha256 $leftover) -ne $done[$attempt].snapshot_sha256) { throw "Unexpected snapshot $leftover." }
                Remove-Item -LiteralPath $leftover
            }
            if (Test-Path -LiteralPath $pending) { Remove-Item -LiteralPath $pending }
            continue
        }
        Assert-RunConditions
        $snap = Join-Path $Out "attempt_$attempt.snap"
        $captureJson = Join-Path $Out "attempt_$attempt.capture.json"
        $resuming = Test-Path -LiteralPath $pending
        if (-not $resuming) {
            if ($par.ContainsKey($attempt) -or (Test-Path -LiteralPath $snap) -or (Test-Path -LiteralPath $captureJson)) {
                throw "Attempt $attempt has no resumable checkpoint. Inspect $Out before retrying."
            }
            $started = Get-Date
            Write-Host "== attempt $attempt : capture (n=$N seed=$Seed) =="
            & $capture --n=$N --seed=$Seed --attempt=$attempt "--out=$snap" 2>&1 |
                Tee-Object -LiteralPath (Join-Path $Out "attempt_$attempt.capture.log")
            if ($LASTEXITCODE -ne 0) { throw "Capture of attempt $attempt exited $LASTEXITCODE; stopped." }
            $captured = Get-Date
            Move-Item -LiteralPath "$snap.json" -Destination $captureJson
        }
        $expectedBytes = Assert-Capture $attempt $captureJson
        # Deny replacement and writes between hashing, parallel work and serial replay.
        $inputFile = Open-Read $snap
        try {
            if ($inputFile.Length -ne $expectedBytes) { throw "Attempt $attempt : snapshot changed size." }
            $sha = (Get-FileHash -Algorithm SHA256 -InputStream $inputFile).Hash.ToLowerInvariant()
            if ($resuming) {
                $state = Get-Content -LiteralPath $pending -Raw | ConvertFrom-Json -NoEnumerate
                Assert-Checkpoint $state $attempt
                if ($sha -ne $state.snapshot_sha256) {
                    throw "Attempt $attempt : interrupted snapshot changed."
                }
            } else {
                $state = [ordered]@{ attempt = $attempt; started = $started.ToString("o"); captured = $captured.ToString("o")
                                     capture_s = ($captured - $started).TotalSeconds; snapshot_sha256 = $sha }
                $state | ConvertTo-Json -Compress | Set-Content -LiteralPath $pending -Encoding utf8
            }
            $exits = [ordered]@{}
            $runs = @(@{ backend = "arwlf_parallel"; records = $parallelRecords; index = $par; args = @("--threads=$Threads") })
            if ($SerialAttempts -contains $attempt) {
                $runs += @{ backend = "arwlf"; records = $serialRecords; index = $ser; args = @() }
            }
            foreach ($run in $runs) {
                $backend = $run.backend
                if (-not $run.index.ContainsKey($attempt)) {
                    Assert-RunConditions
                    Write-Host "== attempt $attempt : root stage ($backend) + verification =="
                    # Publish only after exit and validation. A failed load can report
                    # attempt zero, which must never contaminate the attempt log.
                    $result = Join-Path $Out "attempt_$attempt.$backend.result.jsonl"
                    if (Test-Path -LiteralPath $result) {
                        # The CLI opens its destination before the timed work.
                        # An interrupted attempt can leave an empty file.
                        if ((Get-Item -LiteralPath $result).Length -ne 0) { throw "Inspect uncommitted result $result before retrying." }
                        Remove-Item -LiteralPath $result
                    }
                    $extra = $run.args
                    & $solve "--snapshot=$snap" "--out=$result" "--backend=$backend" @extra --pin=p-core 2>&1 |
                        Tee-Object -LiteralPath (Join-Path $Out "attempt_$attempt.$backend.log")
                    if ($LASTEXITCODE -ne 0) { throw "Root stage ($backend) of attempt $attempt exited $LASTEXITCODE; snapshot kept." }
                    $line = [IO.File]::ReadAllText((Get-Item -LiteralPath $result).FullName).TrimEnd()
                    if ($line.Contains("`n")) { throw "Expected one record in $result." }
                    $r = ConvertFrom-Json -NoEnumerate -InputObject $line
                    Assert-Record $r $backend $attempt
                    if ($backend -eq "arwlf") { Assert-Pair $par[$attempt] $r }
                    Add-Content -LiteralPath $run.records -Encoding utf8 -Value $line
                    $run.index[$attempt] = $r
                    Remove-Item -LiteralPath $result
                }
                $exits[$backend] = 0
            }
            ([ordered]@{ attempt = $attempt; started = $state.started; captured = $state.captured
                         finished = (Get-Date).ToString("o"); capture_s = $state.capture_s
                         snapshot_sha256 = $state.snapshot_sha256; solve_exits = $exits; on_ac_after = (Get-OnAc) } | ConvertTo-Json -Compress) |
                Add-Content -Encoding utf8 -LiteralPath $provenance
        } finally {
            $inputFile.Dispose()
        }
        Remove-Item -LiteralPath $snap, $pending
    }

    $p = $par.Values
    $s = $ser.Values
    $hours = ($p | Measure-Object -Property root_ms -Sum).Sum / 3.6e6
    Write-Host ("Phase 4a done: {0} parallel attempts ({1:N2} h of root time), {2} serial reruns; every attempt equals October." -f $p.Count, $hours, $s.Count)
    if (@($p | Where-Object { $_.status -eq "Found" }).Count -eq 0) {
        Write-Host "No witness in $($p.Count) attempts: AttemptLimitReached, which is NOT a proof of UNSAT."
    }
} finally {
    $writer.Dispose()
}
